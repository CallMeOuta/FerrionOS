use crate::{
    context::{
        self,
        context::{AccessStop, FdTbl, HardBlockedReason, LockedFdTbl, SignalState},
        file::{ConsumedFile, FdTblLease, FileDescLease, InternalFlags, KernelSchemeRef},
        memory::{handle_notify_files, AddrSpace, AddrSpaceWrapper, Grant, PageSpan, UnmapVec},
        unblock_context, wakeup_context, Context, ContextLock, Status,
    },
    cpu_set::LogicalCpuId,
    event,
    memory::{Page, VirtualAddress, PAGE_SIZE},
    numa, ptrace,
    scheme::{
        memory::{MemoryScheme, MemoryType},
        FileHandle, KernelScheme,
    },
    sync::{CleanLockToken, LockToken, RwLock, L1, L4},
    syscall::{
        data::{GrantDesc, Map, SetSighandlerData, Stat},
        error::*,
        flag::*,
        usercopy::{UserSliceRo, UserSliceRw, UserSliceWo},
        EnvRegisters, FloatRegisters, IntRegisters,
    },
};

use super::{CallerCtx, KernelSchemes, OpenResult, SchemeExt};
use ::syscall::{ProcSchemeAttrs, SigProcControl, Sigcontrol};
use alloc::{
    boxed::Box,
    string::String,
    sync::{Arc, Weak},
    vec::Vec,
};
use core::{
    mem::size_of,
    num::NonZeroUsize,
    slice, str,
    sync::atomic::{AtomicUsize, Ordering},
};
use syscall::{data::GlobalSchemes, CpuSet, Error, NumaMemoryPolicy};

fn read_from(dst: UserSliceWo, src: &[u8], offset: u64) -> Result<usize> {
    let avail_src = usize::try_from(offset)
        .ok()
        .and_then(|o| src.get(o..))
        .unwrap_or(&[]);
    dst.copy_common_bytes_from_slice(avail_src)
}

const MAX_ACCESS_STOP_HOLDERS: usize = 64;
const MAX_ACCESS_STOP_WAIT_ITERS: usize = 65_536;

fn release_access_stop(context: &mut Context) -> (bool, Option<LogicalCpuId>) {
    assert!(matches!(context.access_stop, AccessStop::Stopped { .. }));
    let is_last = match &mut context.access_stop {
        AccessStop::Stopped { holders, .. } => {
            let count = holders.get();
            assert!(count > 0);
            if let Some(next) = NonZeroUsize::new(count - 1) {
                *holders = next;
                false
            } else {
                true
            }
        }
        AccessStop::None => unreachable!(),
    };
    if !is_last {
        return (false, None);
    }
    let AccessStop::Stopped { saved, holders } =
        core::mem::replace(&mut context.access_stop, AccessStop::None)
    else {
        unreachable!();
    };
    assert!(holders.get() == 1);
    if matches!(
        context.status,
        Status::HardBlocked {
            reason: HardBlockedReason::StoppedForAccess,
        }
    ) && !context.being_sigkilled
    {
        context.status = saved;
    }
    let wake = context.status.is_runnable();
    assert!(!(wake && context.status.is_dead()));
    (wake, context.cpu_id)
}

fn try_stop_context<T>(
    context_ref: Arc<ContextLock>,
    token: &mut CleanLockToken,
    callback: impl FnOnce(&mut Context, LockToken<'_, L4>) -> Result<T>,
) -> Result<T> {
    if context::is_current(&context_ref) {
        let context = &mut context_ref.write(token.token());
        let (context, token) = context.token_split();
        return callback(context, token);
    }

    {
        let mut guard = context_ref.write(token.token());
        if guard.being_sigkilled || guard.status.is_dead() {
            return Err(Error::new(ESRCH));
        }
        match &mut guard.access_stop {
            AccessStop::None => {
                let saved = core::mem::replace(
                    &mut guard.status,
                    Status::HardBlocked {
                        reason: HardBlockedReason::StoppedForAccess,
                    },
                );
                guard.access_stop = AccessStop::Stopped {
                    saved,
                    holders: NonZeroUsize::MIN,
                };
            }
            AccessStop::Stopped { holders, .. } => {
                let count = holders.get();
                assert!(count > 0);
                if count >= MAX_ACCESS_STOP_HOLDERS {
                    return Err(Error::new(EAGAIN));
                }
                *holders = NonZeroUsize::new(count + 1).ok_or(Error::new(EAGAIN))?;
            }
        }
        if !guard.running {
            let (context, l4_token) = guard.token_split();
            let ret = callback(context, l4_token);
            let (wake, cpu_id) = release_access_stop(context);
            drop(guard);
            if wake {
                wakeup_context(&context_ref, cpu_id, &mut token.downgrade());
            }
            return ret;
        }
    }

    for _ in 0..MAX_ACCESS_STOP_WAIT_ITERS {
        context::switch(token);
        let mut guard = context_ref.write(token.token());
        if guard.being_sigkilled || guard.status.is_dead() {
            let (wake, cpu_id) = release_access_stop(&mut guard);
            drop(guard);
            if wake {
                wakeup_context(&context_ref, cpu_id, &mut token.downgrade());
            }
            return Err(Error::new(ESRCH));
        }
        if !guard.running {
            let (context, l4_token) = guard.token_split();
            let ret = callback(context, l4_token);
            let (wake, cpu_id) = release_access_stop(context);
            drop(guard);
            if wake {
                wakeup_context(&context_ref, cpu_id, &mut token.downgrade());
            }
            return ret;
        }
    }

    let mut guard = context_ref.write(token.token());
    let (wake, cpu_id) = release_access_stop(&mut guard);
    drop(guard);
    if wake {
        wakeup_context(&context_ref, cpu_id, &mut token.downgrade());
    }
    Err(Error::new(EAGAIN))
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum RegsKind {
    Float,
    Int,
    Env,
}
const ATTR_CALL_SET_RUID: u64 = 0x4645_0002;

enum ContextHandle {
    // Opened by the process manager, after which it is locked. This capability is used to open
    // Attr handles, to set ens/euid/egid/pid.
    Authority,
    Attr,

    Status {
        privileged: bool,
    }, // can write ContextVerb

    Regs(RegsKind),
    Sighandler,
    /// The thread's foreign-call registration; only the thread itself may change it.
    ForeignCall,
    Start,
    NewFiletable {
        filetable: handle_store::OwnedFdTbl,
        binary_format: bool,
        data: Box<[u8]>,
    },
    Filetable {
        filetable: Weak<LockedFdTbl>,
        binary_format: bool,
        data: Box<[u8]>,
    },
    AddrSpace {
        addrspace: Arc<AddrSpaceWrapper>,
    },
    CurrentAddrSpace,

    AwaitingAddrSpaceChange {
        new: Arc<AddrSpaceWrapper>,
        new_sp: usize,
        new_ip: usize,
        arg1: Option<usize>,
    },

    CurrentFiletable,

    AwaitingFiletableChange {
        new_ft: handle_store::OwnedFdTbl,
    },

    // TODO: Remove this once openat is implemented, or allow openat-via-dup via e.g. the top-level
    // directory.
    OpenViaDup,
    SchedAffinity,

    MmapMinAddr(Arc<AddrSpaceWrapper>),
}
impl ContextHandle {
    fn owns_filetable(&self) -> bool {
        matches!(
            self,
            Self::NewFiletable { .. } | Self::AwaitingFiletableChange { .. }
        )
    }

    fn to_transient(&self) -> Result<TransientContextHandle> {
        Ok(match self {
            Self::Authority => TransientContextHandle::Authority,
            Self::Attr => TransientContextHandle::Attr,
            Self::Status { privileged } => TransientContextHandle::Status {
                privileged: *privileged,
            },
            Self::Regs(kind) => TransientContextHandle::Regs(*kind),
            Self::Sighandler => TransientContextHandle::Sighandler,
            Self::ForeignCall => TransientContextHandle::ForeignCall,
            Self::Start => TransientContextHandle::Start,
            Self::NewFiletable { .. } | Self::AwaitingFiletableChange { .. } => {
                TransientContextHandle::OwnedFiletable
            }
            Self::Filetable {
                filetable,
                binary_format,
                data,
            } => TransientContextHandle::Filetable {
                filetable: Weak::clone(filetable),
                binary_format: *binary_format,
                data: try_clone_boxed_slice(data)?,
            },
            Self::AddrSpace { addrspace } => TransientContextHandle::AddrSpace {
                addrspace: Arc::clone(addrspace),
            },
            Self::CurrentAddrSpace => TransientContextHandle::CurrentAddrSpace,
            Self::AwaitingAddrSpaceChange { .. } => TransientContextHandle::AwaitingAddrSpaceChange,
            Self::CurrentFiletable => TransientContextHandle::CurrentFiletable,
            Self::OpenViaDup => TransientContextHandle::OpenViaDup,
            Self::SchedAffinity => TransientContextHandle::SchedAffinity,
            Self::MmapMinAddr(addrspace) => {
                TransientContextHandle::MmapMinAddr(Arc::clone(addrspace))
            }
        })
    }
}

enum TransientContextHandle {
    Authority,
    Attr,
    Status {
        privileged: bool,
    },
    Regs(RegsKind),
    Sighandler,
    ForeignCall,
    Start,
    OwnedFiletable,
    Filetable {
        filetable: Weak<LockedFdTbl>,
        binary_format: bool,
        data: Box<[u8]>,
    },
    AddrSpace {
        addrspace: Arc<AddrSpaceWrapper>,
    },
    CurrentAddrSpace,
    AwaitingAddrSpaceChange,
    CurrentFiletable,
    OpenViaDup,
    SchedAffinity,
    MmapMinAddr(Arc<AddrSpaceWrapper>),
}

struct Handle {
    context: Arc<ContextLock>,
    kind: ContextHandle,
}

struct TransientHandle {
    context: Arc<ContextLock>,
    kind: TransientContextHandle,
}

const MAX_PROC_HANDLES_PER_PROCESS: usize = 4096;
const MAX_PROC_HANDLES_TOTAL: usize = 65_536;

struct ProcHandleSlot(Option<Arc<AtomicUsize>>);

impl ProcHandleSlot {
    fn acquire_for(context: &Arc<ContextLock>, token: &mut CleanLockToken) -> Result<Self> {
        let counter = {
            let guard = context.read(token.token());
            let addrsp = guard.addr_space().map_err(|_| Error::new(ESRCH))?;
            Arc::clone(&addrsp.proc_handle_count)
        };
        counter
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |n| {
                (n < MAX_PROC_HANDLES_PER_PROCESS).then_some(n + 1)
            })
            .map_err(|_| Error::new(EMFILE))?;
        Ok(Self(Some(counter)))
    }

    const fn untracked() -> Self {
        Self(None)
    }
}

impl Drop for ProcHandleSlot {
    fn drop(&mut self) {
        if let Some(ref counter) = self.0 {
            let prev = counter.fetch_sub(1, Ordering::Release);
            assert!(prev > 0);
        }
    }
}

mod handle_store {
    use super::{
        try_clone_boxed_slice, ContextHandle, FdTbl, FdTblLease, Handle, LockedFdTbl,
        ProcHandleSlot, TransientHandle, MAX_PROC_HANDLES_TOTAL,
    };
    use crate::{context::ContextLock, sync::CleanLockToken, syscall::error::*};
    use alloc::{
        boxed::Box,
        sync::{Arc, Weak},
    };
    use hashbrown::{hash_map::DefaultHashBuilder, HashMap};

    pub(super) struct OwnedFdTbl(Arc<LockedFdTbl>);

    impl OwnedFdTbl {
        pub(super) fn try_clone_from(
            src: &LockedFdTbl,
            data: &[u8],
            token: &mut CleanLockToken,
        ) -> Result<(Self, Box<[u8]>)> {
            let mut ft_slot = crate::percpu::user_charged(|| Arc::<LockedFdTbl>::try_new_uninit())
                .map_err(|_| Error::new(ENOMEM))?;
            let cloned_data = try_clone_boxed_slice(data)?;
            let cloned_ft = FdTbl::try_clone_with_reservations(src, token)?;
            Arc::get_mut(&mut ft_slot)
                .expect("fresh Arc::try_new_uninit is unique")
                .write(LockedFdTbl::new(cloned_ft));
            Ok((Self(unsafe { ft_slot.assume_init() }), cloned_data))
        }

        fn try_from_shared(table: Arc<LockedFdTbl>) -> core::result::Result<Self, FdTblLease> {
            if table.try_add_owner() {
                Ok(Self(table))
            } else {
                Err(FdTblLease::from_arc(table))
            }
        }

        fn downgrade(&self) -> Weak<LockedFdTbl> {
            Arc::downgrade(&self.0)
        }

        pub(super) fn with_read<R>(
            &self,
            token: &mut CleanLockToken,
            f: impl FnOnce(&FdTbl) -> R,
        ) -> R {
            f(&self.0.read(token.token()))
        }

        pub(super) fn link_context_addrspace(
            &self,
            context: &Arc<ContextLock>,
            token: &mut CleanLockToken,
        ) {
            let target_space = context.read(token.token()).addr_space.clone();
            if let Some(space) = target_space {
                crate::context::file::link_addrspace_to_filetable(&space, &self.0, token);
                if let Some(space) = Arc::into_inner(space) {
                    space.into_drop(token);
                }
            }
        }

        pub(super) fn release_owner(self, token: &mut CleanLockToken) -> Option<FdTbl> {
            self.0.release_owner(token)
        }

        pub(super) fn swap_into_context(
            self,
            context: &Arc<ContextLock>,
            current_pid: usize,
            token: &mut CleanLockToken,
        ) -> Option<(FdTbl, bool)> {
            let (table_to_close, target_space, detach) = {
                let mut guard = context.write(token.token());
                if guard.files_closed {
                    (self.0, None, false)
                } else {
                    let same_proc = guard.pid == current_pid;
                    let target_space = guard.addr_space.clone();
                    (
                        core::mem::replace(&mut guard.files, self.0),
                        target_space,
                        same_proc,
                    )
                }
            };
            if let Some(space) = target_space {
                crate::context::file::link_addrspace_to_filetable(&space, &table_to_close, token);
                if let Some(space) = Arc::into_inner(space) {
                    space.into_drop(token);
                }
            }
            table_to_close.release_owner(token).map(|ft| (ft, detach))
        }
    }

    struct TableEntry {
        handle: Handle,
        _slot: ProcHandleSlot,
        user_counted: bool,
    }

    pub(super) struct HandleTable {
        map: HashMap<usize, TableEntry>,
        owned_filetables: usize,
        user_handles: usize,
    }

    impl HandleTable {
        pub(super) const fn new() -> Self {
            Self {
                map: HashMap::with_hasher(DefaultHashBuilder::new()),
                owned_filetables: 0,
                user_handles: 0,
            }
        }

        pub(super) fn get(&self, id: &usize) -> Option<&Handle> {
            self.map.get(id).map(|entry| &entry.handle)
        }

        pub(super) fn get_transient(&self, id: &usize) -> Result<Option<TransientHandle>> {
            let Some(entry) = self.map.get(id) else {
                return Ok(None);
            };
            Ok(Some(TransientHandle {
                context: Arc::clone(&entry.handle.context),
                kind: entry.handle.kind.to_transient()?,
            }))
        }

        #[cfg(feature = "debugger")]
        pub(super) fn iter(&self) -> impl Iterator<Item = (&usize, &Handle)> {
            self.map.iter().map(|(id, entry)| (id, &entry.handle))
        }

        pub(super) fn try_reserve_one(&mut self) -> Result<()> {
            crate::percpu::user_charged(|| self.map.try_reserve(1)).map_err(|_| Error::new(ENOMEM))
        }

        fn insert_entry(&mut self, id: usize, entry: TableEntry) -> Option<Handle> {
            if entry.handle.kind.owns_filetable() {
                self.owned_filetables = self
                    .owned_filetables
                    .checked_add(1)
                    .expect("owned filetable count overflow");
            }
            if entry.user_counted {
                self.user_handles = self
                    .user_handles
                    .checked_add(1)
                    .expect("user handle count overflow");
                assert!(self.user_handles <= MAX_PROC_HANDLES_TOTAL);
            }
            let prev = self.map.insert(id, entry);
            if let Some(old) = prev {
                if old.handle.kind.owns_filetable() {
                    assert!(self.owned_filetables > 0);
                    self.owned_filetables -= 1;
                }
                if old.user_counted {
                    assert!(self.user_handles > 0);
                    self.user_handles -= 1;
                }
                return Some(old.handle);
            }
            None
        }

        pub(super) fn try_insert_user(
            &mut self,
            id: usize,
            handle: Handle,
            slot: ProcHandleSlot,
        ) -> core::result::Result<Option<Handle>, (Error, Handle)> {
            if self.user_handles >= MAX_PROC_HANDLES_TOTAL {
                return Err((Error::new(ENFILE), handle));
            }
            if let Err(err) = self.try_reserve_one() {
                return Err((err, handle));
            }
            Ok(self.insert_entry(
                id,
                TableEntry {
                    handle,
                    _slot: slot,
                    user_counted: true,
                },
            ))
        }

        pub(super) fn try_insert_authority(
            &mut self,
            id: usize,
            handle: Handle,
        ) -> core::result::Result<Option<Handle>, (Error, Handle)> {
            if let Err(err) = self.try_reserve_one() {
                return Err((err, handle));
            }
            Ok(self.insert_entry(
                id,
                TableEntry {
                    handle,
                    _slot: ProcHandleSlot::untracked(),
                    user_counted: false,
                },
            ))
        }

        pub(super) fn remove(&mut self, id: &usize) -> Option<Handle> {
            let prev = self.map.remove(id);
            if let Some(old) = prev {
                if old.handle.kind.owns_filetable() {
                    assert!(self.owned_filetables > 0);
                    self.owned_filetables -= 1;
                }
                if old.user_counted {
                    assert!(self.user_handles > 0);
                    self.user_handles -= 1;
                }
                return Some(old.handle);
            }
            None
        }

        pub(super) fn replace(&mut self, id: usize, handle: Handle) -> Option<Handle> {
            let entry = self.map.get_mut(&id)?;
            let old_owned = entry.handle.kind.owns_filetable();
            let new_owned = handle.kind.owns_filetable();
            let old = core::mem::replace(&mut entry.handle, handle);
            match (old_owned, new_owned) {
                (false, true) => {
                    self.owned_filetables = self
                        .owned_filetables
                        .checked_add(1)
                        .expect("owned filetable count overflow");
                }
                (true, false) => {
                    assert!(self.owned_filetables > 0);
                    self.owned_filetables -= 1;
                }
                _ => {}
            }
            Some(old)
        }

        pub(super) fn install_filetable_switch(
            &mut self,
            id: usize,
            number: usize,
            context: Arc<ContextLock>,
        ) -> core::result::Result<(), (Error, Option<FdTblLease>)> {
            if !matches!(
                self.map
                    .get(&id)
                    .ok_or((Error::new(EBADF), None))?
                    .handle
                    .kind,
                ContextHandle::CurrentFiletable
            ) {
                return Err((Error::new(EBADF), None));
            }
            let is_new_ft = match &self
                .map
                .get(&number)
                .ok_or((Error::new(EBADF), None))?
                .handle
            {
                Handle {
                    kind: ContextHandle::Filetable { .. },
                    ..
                } => false,
                Handle {
                    kind: ContextHandle::NewFiletable { .. },
                    ..
                } => true,
                _ => return Err((Error::new(EBADF), None)),
            };
            let owned_before = self.owned_filetables;
            let new_ft = if is_new_ft {
                let entry = self.map.get_mut(&number).unwrap();
                let prev = core::mem::replace(
                    &mut entry.handle,
                    Handle {
                        kind: ContextHandle::CurrentFiletable,
                        context: Arc::clone(&context),
                    },
                );
                let Handle {
                    kind:
                        ContextHandle::NewFiletable {
                            filetable,
                            binary_format,
                            data,
                        },
                    ..
                } = prev
                else {
                    unreachable!()
                };
                let weak = filetable.downgrade();
                entry.handle = Handle {
                    kind: ContextHandle::Filetable {
                        filetable: weak,
                        binary_format,
                        data,
                    },
                    context: Arc::clone(&context),
                };
                assert!(self.owned_filetables > 0);
                self.owned_filetables -= 1;
                filetable
            } else {
                let Handle {
                    kind: ContextHandle::Filetable { filetable, .. },
                    ..
                } = &self.map.get(&number).unwrap().handle
                else {
                    unreachable!()
                };
                let upgraded = filetable.upgrade().ok_or((Error::new(EOWNERDEAD), None))?;
                OwnedFdTbl::try_from_shared(upgraded)
                    .map_err(|lease| (Error::new(EOWNERDEAD), Some(lease)))?
            };
            let prev = self.replace(
                id,
                Handle {
                    kind: ContextHandle::AwaitingFiletableChange { new_ft },
                    context,
                },
            );
            assert!(prev.is_some());
            if is_new_ft {
                assert!(self.owned_filetables == owned_before);
            } else {
                assert!(self.owned_filetables == owned_before + 1);
            }
            Ok(())
        }

        pub(super) fn set_filetable_data(&mut self, id: usize, new_data: Box<[u8]>) -> Option<()> {
            let entry = self.map.get_mut(&id)?;
            if let ContextHandle::Filetable { ref mut data, .. } = entry.handle.kind {
                *data = new_data;
            }
            Some(())
        }
    }
}

use handle_store::{HandleTable, OwnedFdTbl};

pub struct ProcScheme;

static NEXT_ID: AtomicUsize = AtomicUsize::new(1);
static HANDLES: RwLock<L1, HandleTable> = RwLock::new(HandleTable::new());

#[cfg(feature = "debugger")]
#[allow(dead_code)]
pub fn foreach_addrsp(
    token: &mut CleanLockToken,
    mut f: impl FnMut(&Arc<AddrSpaceWrapper>, LockToken<L1>),
) {
    let mut handles_guard = HANDLES.read(token.token());
    let (handles, mut token) = handles_guard.token_split();
    for (_, handle) in handles.iter() {
        let Handle {
            kind:
                ContextHandle::AddrSpace { addrspace, .. }
                | ContextHandle::AwaitingAddrSpaceChange { new: addrspace, .. }
                | ContextHandle::MmapMinAddr(addrspace),
            ..
        } = handle
        else {
            continue;
        };
        f(addrspace, token.token());
    }
}

fn decimal_len(mut n: usize) -> usize {
    let mut len = 1;
    while n >= 10 {
        n /= 10;
        len += 1;
    }
    len
}

fn build_filetable_data_from_fdtbl(ft: &FdTbl, binary_format: bool) -> Result<Box<[u8]>> {
    if binary_format {
        let count = ft.enumerate_fds().count();
        let total_bytes = count
            .checked_mul(size_of::<u64>())
            .ok_or(Error::new(ENOMEM))?;
        let mut data = Vec::new();
        crate::percpu::user_charged(|| data.try_reserve_exact(total_bytes))
            .map_err(|_| Error::new(ENOMEM))?;
        for (index, _) in ft.enumerate_fds() {
            data.extend_from_slice(&(index as u64).to_le_bytes());
        }
        assert_eq!(data.len(), total_bytes);
        assert_eq!(data.capacity(), total_bytes);
        Ok(data.into_boxed_slice())
    } else {
        use core::fmt::Write;
        let mut total_bytes: usize = 0;
        for (index, _) in ft.enumerate_fds() {
            total_bytes = total_bytes
                .checked_add(decimal_len(index) + 1)
                .ok_or(Error::new(ENOMEM))?;
        }
        let mut data = String::new();
        crate::percpu::user_charged(|| data.try_reserve_exact(total_bytes))
            .map_err(|_| Error::new(ENOMEM))?;
        for (index, _) in ft.enumerate_fds() {
            writeln!(data, "{}", index).unwrap();
        }
        assert_eq!(data.len(), total_bytes);
        assert_eq!(data.capacity(), total_bytes);
        Ok(data.into_bytes().into_boxed_slice())
    }
}

fn build_filetable_data(
    filetable: &LockedFdTbl,
    binary_format: bool,
    token: &mut CleanLockToken,
) -> Result<Box<[u8]>> {
    let ft = filetable.read(token.token());
    build_filetable_data_from_fdtbl(&ft, binary_format)
}

fn try_clone_boxed_slice(src: &[u8]) -> Result<Box<[u8]>> {
    let mut buf = Vec::new();
    crate::percpu::user_charged(|| buf.try_reserve_exact(src.len()))
        .map_err(|_| Error::new(ENOMEM))?;
    buf.extend_from_slice(src);
    assert_eq!(buf.len(), src.len());
    assert_eq!(buf.capacity(), src.len());
    Ok(buf.into_boxed_slice())
}

fn cleanup_uninserted_handle(handle: Handle, token: &mut CleanLockToken) {
    match handle.kind {
        ContextHandle::AddrSpace { addrspace } | ContextHandle::MmapMinAddr(addrspace) => {
            if let Some(addrspace) = Arc::into_inner(addrspace) {
                addrspace.into_drop(token);
            }
        }
        ContextHandle::NewFiletable { filetable, .. } => {
            filetable.link_context_addrspace(&handle.context, token);
            if let Some(table) = filetable.release_owner(token) {
                let _ = crate::context::file::close_item(
                    crate::context::file::CloseItem::Filetable {
                        table,
                        detach: false,
                    },
                    token,
                );
            }
        }
        _ => (),
    }
}

fn new_handle(
    (handle, fl): (Handle, InternalFlags),
    is_authority: bool,
    token: &mut CleanLockToken,
) -> Result<(usize, InternalFlags)> {
    let slot = if is_authority {
        ProcHandleSlot::untracked()
    } else {
        match ProcHandleSlot::acquire_for(&handle.context, token) {
            Ok(slot) => slot,
            Err(err) => {
                cleanup_uninserted_handle(handle, token);
                return Err(err);
            }
        }
    };
    let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
    let insert_res = {
        let mut handles = HANDLES.write(token.token());
        if is_authority {
            handles.try_insert_authority(id, handle)
        } else {
            handles.try_insert_user(id, handle, slot)
        }
    };
    match insert_res {
        Ok(_) => Ok((id, fl)),
        Err((err, handle)) => {
            cleanup_uninserted_handle(handle, token);
            Err(err)
        }
    }
}

enum OpenTy {
    Ctxt(Arc<ContextLock>),
    Auth,
}

impl ProcScheme {
    fn openat_context(
        &self,
        path: &str,
        context: &Arc<ContextLock>,
        token: &mut CleanLockToken,
    ) -> Result<Option<(ContextHandle, bool)>> {
        Ok(Some(match path {
            "addrspace" => (
                ContextHandle::AddrSpace {
                    addrspace: Arc::clone(
                        context
                            .read(token.token())
                            .addr_space()
                            .map_err(|_| Error::new(ENOENT))?,
                    ),
                },
                true,
            ),
            "filetable" => (
                ContextHandle::Filetable {
                    filetable: Arc::downgrade(&context.read(token.token()).files),
                    binary_format: false,
                    data: Box::new([]),
                },
                true,
            ),
            "filetable-binary" => (
                ContextHandle::Filetable {
                    filetable: Arc::downgrade(&context.read(token.token()).files),
                    binary_format: true,
                    data: Box::new([]),
                },
                true,
            ),
            "current-addrspace" => (ContextHandle::CurrentAddrSpace, false),
            "current-filetable" => (ContextHandle::CurrentFiletable, false),
            "regs/float" => (ContextHandle::Regs(RegsKind::Float), false),
            "regs/int" => (ContextHandle::Regs(RegsKind::Int), false),
            "regs/env" => (ContextHandle::Regs(RegsKind::Env), false),
            "sighandler" => (ContextHandle::Sighandler, false),
            "foreign-call" => (ContextHandle::ForeignCall, false),
            "start" => (ContextHandle::Start, false),
            "open_via_dup" => (ContextHandle::OpenViaDup, false),
            "mmap-min-addr" => (
                ContextHandle::MmapMinAddr(Arc::clone(
                    context
                        .read(token.token())
                        .addr_space()
                        .map_err(|_| Error::new(ENOENT))?,
                )),
                false,
            ),
            "sched-affinity" => (ContextHandle::SchedAffinity, true),
            "status" => (ContextHandle::Status { privileged: false }, false),
            _ if path.starts_with("auth-") => {
                let nonprefix = &path["auth-".len()..];
                let next_dash = nonprefix.find('-').ok_or(Error::new(ENOENT))?;
                let auth_fd = nonprefix[..next_dash]
                    .parse::<usize>()
                    .map_err(|_| Error::new(ENOENT))?;
                let actual_name = &nonprefix[next_dash + 1..];

                let handle = match actual_name {
                    "attrs" => ContextHandle::Attr,
                    "status" => ContextHandle::Status { privileged: true },
                    _ => return Err(Error::new(ENOENT)),
                };

                with_scheme_number(auth_fd, token, |hopefully_this_scheme, number, token| {
                    verify_scheme(hopefully_this_scheme)?;
                    if !matches!(
                        HANDLES
                            .read(token.token())
                            .get(&number)
                            .ok_or(Error::new(ENOENT))?
                            .kind,
                        ContextHandle::Authority
                    ) {
                        return Err(Error::new(ENOENT));
                    }
                    Ok(())
                })?;

                (handle, false)
            }
            _ => return Ok(None),
        }))
    }
    fn open_inner(
        &self,
        ty: OpenTy,
        operation_str: Option<&str>,
        _flags: usize,
        token: &mut CleanLockToken,
    ) -> Result<(usize, InternalFlags)> {
        let operation_name = operation_str.ok_or(Error::new(EINVAL))?;
        let is_authority = matches!(ty, OpenTy::Auth) || operation_name.starts_with("auth-");
        let (mut handle, positioned) = match ty {
            OpenTy::Ctxt(context) => match self.openat_context(operation_name, &context, token)? {
                Some((kind, positioned)) => (Handle { context, kind }, positioned),
                _ => {
                    return Err(Error::new(EINVAL));
                }
            },
            OpenTy::Auth => {
                extern "C" fn ret() {
                    let mut token = unsafe { CleanLockToken::new() };
                    let killed = context::current().read(token.token()).being_sigkilled;
                    if killed {
                        crate::syscall::exit_this_context(None, &mut token);
                    }
                }
                let context = match operation_str.ok_or(Error::new(ENOENT))? {
                    "new-context" => {
                        HANDLES.write(token.token()).try_reserve_one()?;
                        let id = NonZeroUsize::new(NEXT_ID.fetch_add(1, Ordering::Relaxed))
                            .ok_or(Error::new(EMFILE))?;
                        let context = context::spawn(true, Some(id), ret, token)?;
                        let insert_res = HANDLES.write(token.token()).try_insert_authority(
                            id.get(),
                            Handle {
                                context: Arc::clone(&context),
                                kind: ContextHandle::OpenViaDup,
                            },
                        );
                        if let Err((err, _)) = insert_res {
                            let _ = context::contexts_mut(token.downgrade())
                                .remove(&context::ContextRef(Arc::clone(&context)));
                            let addrsp = {
                                let mut guard = context.write(token.token());
                                let (ctx, ctoken) = guard.token_split();
                                ctx.set_addr_space(None, ctoken)
                            };
                            if let Some(addrsp) = addrsp
                                && let Some(addrsp) = Arc::into_inner(addrsp)
                            {
                                addrsp.into_drop(token);
                            }
                            return Err(err);
                        }
                        return Ok((id.get(), InternalFlags::empty()));
                    }
                    "cur-context" => Arc::clone(&*context::current()),
                    _ => return Err(Error::new(ENOENT)),
                };

                (
                    Handle {
                        context,
                        kind: ContextHandle::OpenViaDup,
                    },
                    false,
                )
            }
        };

        match handle {
            Handle {
                kind:
                    ContextHandle::Filetable {
                        ref filetable,
                        binary_format,
                        ref mut data,
                    },
                ..
            } => {
                *data = FdTblLease::with_weak(filetable, token, |filetable, token| {
                    build_filetable_data(filetable, binary_format, token)
                })?;
            }
            Handle {
                kind:
                    ContextHandle::NewFiletable {
                        ref filetable,
                        binary_format,
                        ref mut data,
                    },
                ..
            } => {
                *data = filetable.with_read(token, |fdtbl| {
                    build_filetable_data_from_fdtbl(fdtbl, binary_format)
                })?;
            }
            _ => {}
        }

        let (id, int_fl) = new_handle(
            (
                handle,
                if positioned {
                    InternalFlags::POSITIONED
                } else {
                    InternalFlags::empty()
                },
            ),
            is_authority,
            token,
        )?;

        Ok((id, int_fl))
    }
}

impl ProcScheme {
    pub fn kcall_consumed(
        fds: &[usize],
        payload: UserSliceRw,
        flags: CallFlags,
        metadata: &[u64],
        consumed: ConsumedFile,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        Self::kcall_inner(fds, payload, flags, metadata, Some(consumed), token)
    }

    fn kcall_inner(
        fds: &[usize],
        payload: UserSliceRw,
        flags: CallFlags,
        metadata: &[u64],
        consumed: Option<ConsumedFile>,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        if fds.len() != 1 {
            if let Some(consumed) = consumed {
                consumed.finish(token);
            }
            return Err(Error::new(EINVAL));
        }
        let id = fds[0];
        let handle = {
            let handles = HANDLES.read(token.token());
            match handles.get_transient(&id) {
                Ok(Some(handle)) => handle,
                Ok(None) => {
                    drop(handles);
                    if let Some(consumed) = consumed {
                        consumed.finish(token);
                    }
                    return Err(Error::new(EBADF));
                }
                Err(err) => {
                    drop(handles);
                    if let Some(consumed) = consumed {
                        consumed.finish(token);
                    }
                    return Err(err);
                }
            }
        };

        let TransientHandle { context, kind } = handle;
        kind.kcall(id, payload, flags, metadata, context, consumed, token)
    }

    fn close_nonrecursive(id: usize, token: &mut CleanLockToken) -> Result<Option<(FdTbl, bool)>> {
        let handle = {
            let mut handles = HANDLES.write(token.token());
            handles.remove(&id).ok_or(Error::new(EBADF))?
        };

        match handle {
            Handle {
                context,
                kind:
                    ContextHandle::AwaitingAddrSpaceChange {
                        new,
                        new_sp,
                        new_ip,
                        arg1,
                    },
            } => {
                {
                    let (space, files) = {
                        let guard = context.read(token.token());
                        (guard.addr_space.clone(), Arc::clone(&guard.files))
                    };
                    if let Some(space) = space {
                        crate::context::file::link_addrspace_to_filetable(&space, &files, token);
                        if let Some(space) = Arc::into_inner(space) {
                            space.into_drop(token);
                        }
                    }
                }
                let mut new = Some(new);
                let old_ctx = try_stop_context(context, token, |context, token| {
                    let regs = context.regs_mut().ok_or(Error::new(EBADFD))?;
                    regs.set_instr_pointer(new_ip);
                    regs.set_stack_pointer(new_sp);
                    #[cfg(any(
                        target_arch = "x86_64",
                        target_arch = "aarch64",
                        target_arch = "riscv64"
                    ))]
                    regs.set_arg1(arg1);

                    let files = Arc::clone(&context.files);
                    Ok((context.set_addr_space(new.take(), token), files))
                });
                if let Some(unused_new) = new
                    && let Some(addrspace) = Arc::into_inner(unused_new)
                {
                    addrspace.into_drop(token);
                }
                let (old_ctx, files) = old_ctx?;
                if let Some(old_ctx) = old_ctx {
                    crate::context::file::link_addrspace_to_filetable(&old_ctx, &files, token);
                    if let Some(addrspace) = Arc::into_inner(old_ctx) {
                        addrspace.into_drop(token);
                    }
                }
                let _ = ptrace::send_event(
                    crate::syscall::ptrace_event!(PTRACE_EVENT_ADDRSPACE_SWITCH, 0),
                    token,
                );
            }
            Handle {
                kind: ContextHandle::AddrSpace { addrspace } | ContextHandle::MmapMinAddr(addrspace),
                ..
            } => {
                if let Some(addrspace) = Arc::into_inner(addrspace) {
                    addrspace.into_drop(token);
                }
            }
            Handle {
                kind: ContextHandle::NewFiletable { filetable, .. },
                context,
            } => {
                filetable.link_context_addrspace(&context, token);
                if let Some(ft) = filetable.release_owner(token) {
                    return Ok(Some((ft, false)));
                }
            }
            Handle {
                kind: ContextHandle::AwaitingFiletableChange { new_ft },
                context,
            } => {
                let current_pid = context::current().read(token.token()).pid;
                if let Some((ft, detach)) = new_ft.swap_into_context(&context, current_pid, token) {
                    return Ok(Some((ft, detach)));
                }
            }
            _ => (),
        }
        Ok(None)
    }
}

impl KernelScheme for ProcScheme {
    fn scheme_root(&self, token: &mut CleanLockToken) -> Result<usize> {
        let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        HANDLES
            .write(token.token())
            .try_insert_authority(
                id,
                Handle {
                    // TODO: placeholder
                    context: Arc::clone(&*context::current()),
                    kind: ContextHandle::Authority,
                },
            )
            .map_err(|(err, _)| err)?;
        Ok(id)
    }

    fn fevent(
        &self,
        id: usize,
        _flags: EventFlags,
        token: &mut CleanLockToken,
    ) -> Result<EventFlags> {
        let handles = HANDLES.read(token.token());
        let _handle = handles.get(&id).ok_or(Error::new(EBADF))?;

        Ok(EventFlags::empty())
    }

    fn close(&self, id: usize, token: &mut CleanLockToken) -> Result<()> {
        if let Some((table, detach)) = Self::close_nonrecursive(id, token)? {
            crate::context::file::close_item(
                crate::context::file::CloseItem::Filetable { table, detach },
                token,
            )?;
        }
        Ok(())
    }
    fn kfmap(
        &self,
        id: usize,
        dst_addr_space: &Arc<AddrSpaceWrapper>,
        map: &crate::syscall::data::Map,
        consume: bool,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let handle = HANDLES
            .read(token.token())
            .get_transient(&id)?
            .ok_or(Error::new(EBADF))?;
        let TransientHandle { kind, ref context } = handle;

        match kind {
            TransientContextHandle::AddrSpace { ref addrspace } => {
                if Arc::ptr_eq(addrspace, dst_addr_space) {
                    return Err(Error::new(EBUSY));
                }

                let PageSpan {
                    base: requested_dst_page,
                    ..
                } = crate::syscall::validate_region(map.address, map.size)?;
                let src_span =
                    PageSpan::validate_nonempty(VirtualAddress::new(map.offset), map.size)
                        .ok_or(Error::new(EINVAL))?;

                let fixed = map.flags.contains(MapFlags::MAP_FIXED)
                    || map.flags.contains(MapFlags::MAP_FIXED_NOREPLACE);
                let requested_dst_base = (map.address != 0 || fixed).then_some(requested_dst_page);

                let src_page_count = NonZeroUsize::new(src_span.count).ok_or(Error::new(EINVAL))?;

                let mut notify_files = UnmapVec::new();

                // TODO: Validate flags
                let result_base = {
                    let mut lock_token = token.token();
                    let (mut src_addr_space_guard, mut dst_addrsp_guard) =
                        AddrSpaceWrapper::acquire_write_pair(
                            addrspace,
                            dst_addr_space,
                            lock_token.downgrade(),
                        )?;
                    if consume {
                        dst_addr_space.move_locked(
                            Some((addrspace, &mut *src_addr_space_guard)),
                            &mut *dst_addrsp_guard,
                            src_span,
                            requested_dst_base,
                            src_page_count.get(),
                            map.flags,
                            &mut notify_files,
                        )
                    } else {
                        dst_addrsp_guard.mmap(
                            dst_addr_space,
                            requested_dst_base,
                            src_page_count,
                            map.flags,
                            &mut notify_files,
                            |dst_page, _, dst_mapper, flusher| {
                                Grant::borrow(
                                    Arc::clone(addrspace),
                                    &mut *src_addr_space_guard,
                                    src_span.base,
                                    dst_page,
                                    src_span.count,
                                    map.flags,
                                    dst_mapper,
                                    flusher,
                                    true,
                                    true,
                                    false,
                                )
                            },
                        )
                    }
                };

                handle_notify_files(notify_files, token);

                Ok(result_base?.start_address().data())
            }
            TransientContextHandle::Sighandler => {
                let context = context.read(token.token());
                // let (context, token) = context.token_split();
                let sig = context.sig.as_ref().ok_or(Error::new(EBADF))?;
                let frame = match map.offset {
                    // tctl
                    0 => &sig.thread_control,
                    // pctl
                    PAGE_SIZE => &sig.proc_control,
                    _ => return Err(Error::new(EINVAL)),
                };
                // TODO: Allocated or AllocatedShared?
                let addrsp = AddrSpace::current()?;
                // TODO: Lock ordering violation
                let mut token = unsafe { CleanLockToken::new() };
                let page = addrsp.acquire_write(token.downgrade()).mmap_anywhere(
                    &addrsp,
                    NonZeroUsize::new(1).unwrap(),
                    MapFlags::PROT_READ | MapFlags::PROT_WRITE,
                    |page, flags, mapper, flusher| {
                        Grant::allocated_shared_one_page(
                            frame.get(),
                            page,
                            flags,
                            mapper,
                            flusher,
                            false,
                        )
                    },
                )?;
                Ok(page.start_address().data())
            }
            _ => Err(Error::new(EBADF)),
        }
    }
    fn kreadoff(
        &self,
        id: usize,
        buf: UserSliceWo,
        offset: u64,
        _read_flags: u32,
        _stored_flags: u32,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        // Don't hold a global lock during the context switch later on
        let handle = {
            let handles = HANDLES.read(token.token());
            handles.get_transient(&id)?.ok_or(Error::new(EBADF))?
        };

        let TransientHandle { context, kind } = handle;
        kind.kreadoff(id, context, buf, offset, token)
    }
    fn kcall(
        &self,
        fds: &[usize],
        payload: UserSliceRw,
        flags: CallFlags,
        metadata: &[u64],
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        Self::kcall_inner(fds, payload, flags, metadata, None, token)
    }
    fn kwriteoff(
        &self,
        id: usize,
        buf: UserSliceRo,
        _offset: u64,
        _fcntl_flags: u32,
        _stored_flags: u32,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        // TODO: offset

        // Don't hold a global lock during the context switch later on
        let handle = {
            let handles = HANDLES.read(token.token());
            handles.get_transient(&id)?.ok_or(Error::new(EBADF))?
        };

        let TransientHandle { context, kind } = handle;
        kind.kwriteoff(id, context, buf, token)
    }

    fn kfpath(&self, _id: usize, buf: UserSliceWo, _token: &mut CleanLockToken) -> Result<usize> {
        //TODO: construct useful path?
        buf.copy_common_bytes_from_slice("/scheme/kernel.proc/".as_bytes())
    }

    fn kfstat(&self, id: usize, buffer: UserSliceWo, token: &mut CleanLockToken) -> Result<()> {
        let stat = {
            let handles = HANDLES.read(token.token());
            let handle = handles.get(&id).ok_or(Error::new(EBADF))?;

            Stat {
                st_mode: MODE_FILE | 0o666,
                st_size: handle.fsize()?,

                ..Stat::default()
            }
        };

        buffer.copy_exactly(&stat)?;

        Ok(())
    }

    fn fsize(&self, id: usize, token: &mut CleanLockToken) -> Result<u64> {
        let handles = HANDLES.read(token.token());
        let handle = handles.get(&id).ok_or(Error::new(EBADF))?;

        handle.fsize()
    }

    /// Dup is currently used to implement clone() and execve().
    fn kdup(
        &self,
        old_id: usize,
        raw_buf: UserSliceRo,
        _: CallerCtx,
        token: &mut CleanLockToken,
    ) -> Result<OpenResult> {
        let info = {
            let handles = HANDLES.read(token.token());
            handles.get_transient(&old_id)?.ok_or(Error::new(EBADF))?
        };

        let handle = |h, positioned| {
            (
                h,
                if positioned {
                    InternalFlags::POSITIONED
                } else {
                    InternalFlags::empty()
                },
            )
        };
        let mut array = [0_u8; 64];
        if raw_buf.len() > array.len() {
            return Err(Error::new(EINVAL));
        }
        raw_buf.copy_to_slice(&mut array[..raw_buf.len()])?;
        let buf = &array[..raw_buf.len()];

        new_handle(
            match info {
                TransientHandle {
                    kind: TransientContextHandle::Authority,
                    ..
                } => {
                    return self
                        .open_inner(
                            OpenTy::Auth,
                            Some(core::str::from_utf8(buf).map_err(|_| Error::new(EINVAL))?)
                                .filter(|s| !s.is_empty()),
                            O_RDWR,
                            token,
                        )
                        .map(|(r, fl)| OpenResult::SchemeLocal(r, fl))
                }
                TransientHandle {
                    kind: TransientContextHandle::OpenViaDup,
                    context,
                } => {
                    return self
                        .open_inner(
                            OpenTy::Ctxt(context),
                            Some(core::str::from_utf8(buf).map_err(|_| Error::new(EINVAL))?)
                                .filter(|s| !s.is_empty()),
                            O_RDWR,
                            token,
                        )
                        .map(|(r, fl)| OpenResult::SchemeLocal(r, fl));
                }

                TransientHandle {
                    kind:
                        TransientContextHandle::Filetable {
                            ref filetable,
                            binary_format,
                            ref data,
                        },
                    context,
                } => {
                    // TODO: Maybe allow userspace to either copy or transfer recently dupped file
                    // descriptors between file tables.
                    let new_handle = match buf {
                        b"copy" => {
                            let (new_filetable, cloned_data) =
                                FdTblLease::with_weak(filetable, token, |filetable, token| {
                                    OwnedFdTbl::try_clone_from(filetable, data, token)
                                })?;

                            Handle {
                                kind: ContextHandle::NewFiletable {
                                    filetable: new_filetable,
                                    binary_format,
                                    data: cloned_data,
                                },
                                context,
                            }
                        }
                        b"refresh" => {
                            let new_data =
                                FdTblLease::with_weak(filetable, token, |filetable, token| {
                                    build_filetable_data(filetable, binary_format, token)
                                })?;
                            Handle {
                                kind: ContextHandle::Filetable {
                                    filetable: Weak::clone(filetable),
                                    binary_format,
                                    data: new_data,
                                },
                                context,
                            }
                        }
                        _ => return Err(Error::new(EINVAL)),
                    };
                    handle(new_handle, true)
                }
                TransientHandle {
                    kind: TransientContextHandle::AddrSpace { ref addrspace },
                    context,
                } => {
                    const GRANT_FD_PREFIX: &[u8] = b"grant-fd-";

                    let kind = match buf {
                        // TODO: Better way to obtain new empty address spaces, perhaps using SYS_OPEN. But
                        // in that case, what scheme?
                        b"empty" => ContextHandle::AddrSpace {
                            addrspace: AddrSpaceWrapper::new()?,
                        },
                        b"exclusive" => ContextHandle::AddrSpace {
                            addrspace: addrspace.try_clone(token)?,
                        },
                        b"mmap-min-addr" => ContextHandle::MmapMinAddr(Arc::clone(addrspace)),

                        _ if buf.starts_with(GRANT_FD_PREFIX) => {
                            let string = core::str::from_utf8(&buf[GRANT_FD_PREFIX.len()..])
                                .map_err(|_| Error::new(EINVAL))?;
                            let page_addr = usize::from_str_radix(string, 16)
                                .map_err(|_| Error::new(EINVAL))?;

                            if page_addr % PAGE_SIZE != 0 {
                                return Err(Error::new(EINVAL));
                            }

                            let page = Page::containing_address(VirtualAddress::new(page_addr));

                            let mut token = token.token();
                            let read_lock = addrspace.acquire_read(token.downgrade());
                            let (_, info) =
                                read_lock.grants.contains(page).ok_or(Error::new(EINVAL))?;
                            return Ok(OpenResult::External(
                                info.file_ref()
                                    .map(|r| Arc::clone(&r.description))
                                    .ok_or(Error::new(EBADF))?,
                            ));
                        }

                        _ => return Err(Error::new(EINVAL)),
                    };

                    handle(Handle { context, kind }, true)
                }
                _ => return Err(Error::new(EINVAL)),
            },
            false,
            token,
        )
        .map(|(r, fl)| OpenResult::SchemeLocal(r, fl))
    }
    fn kfdwrite(
        &self,
        id: usize,
        descs: &mut Vec<Arc<context::file::LockedFileDescription>>,
        _flags: CallFlags,
        metadata: &[u64],
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let context = {
            let handles = HANDLES.read(token.token());
            let handle = handles.get(&id).ok_or(Error::new(EBADF))?;

            let Handle { context, kind } = handle;

            if let ContextHandle::Filetable { .. } | ContextHandle::NewFiletable { .. } = &kind {
                context.clone()
            } else {
                return Err(Error::new(EBADF));
            }
        };

        if descs.len() != 1 {
            return Err(Error::new(EINVAL));
        }
        let target_fd = metadata.first().ok_or(Error::new(EINVAL))?;
        let target_handle =
            FileHandle(usize::try_from(*target_fd).map_err(|_| Error::new(EBADFD))?);

        let current_pid = context::current().read(token.token()).pid;
        let description = descs.pop().unwrap();
        let detach_slot = match crate::context::file::reserve_user_detach_slot(
            &description,
            &mut token.token().downgrade(),
        ) {
            Ok(slot) => slot,
            Err(err) => {
                descs.push(description);
                return Err(err);
            }
        };
        let replaced = {
            let mut context_guard = context.read(token.token());
            let same_proc = context_guard.pid == current_pid;
            let (context_ref, mut lock_token) = context_guard.token_split();
            let mut files = context_ref.files.write(lock_token.token());
            match files.replace_file(target_handle, context::file::FileDescriptor { description }) {
                Ok(old_opt) => Ok((old_opt, same_proc)),
                Err(rejected) => Err(rejected.description),
            }
        };

        match replaced {
            Ok((Some(old_file), same_proc)) => {
                detach_slot.commit();
                if !same_proc {
                    crate::context::file::release_user_detach_slot(
                        &old_file.description,
                        &mut token.token().downgrade(),
                    );
                }
                let _ = crate::context::file::close_item(
                    crate::context::file::CloseItem::Descriptor {
                        file: old_file,
                        detach: same_proc,
                    },
                    token,
                );
                Ok(1)
            }
            Ok((None, _)) => {
                detach_slot.commit();
                Ok(1)
            }
            Err(rejected) => {
                descs.push(rejected);
                Err(Error::new(EMFILE))
            }
        }
    }
}
fn with_scheme_number<R>(
    fd: usize,
    token: &mut CleanLockToken,
    f: impl FnOnce(KernelSchemes, usize, &mut CleanLockToken) -> Result<R>,
) -> Result<R> {
    let file_descriptor = {
        let current_lock = context::current();
        let mut current = current_lock.read(token.token());
        let (context, mut token) = current.token_split();
        context
            .get_file(FileHandle::from(fd), &mut token)
            .ok_or(Error::new(EBADF))?
    };

    FileDescLease::with_lease(file_descriptor, token, |desc_arc, token| {
        let (scheme, number) = {
            let desc = desc_arc.read(token.token());
            (desc.scheme_ref.upgrade()?, desc.number)
        };
        f(scheme, number, token)
    })
}
fn verify_scheme(scheme: KernelSchemes) -> Result<()> {
    if !matches!(scheme, KernelSchemes::Global(GlobalSchemes::Proc)) {
        return Err(Error::new(EBADF));
    }
    Ok(())
}
impl Handle {
    fn fsize(&self) -> Result<u64> {
        match self.kind {
            ContextHandle::Filetable { ref data, .. }
            | ContextHandle::NewFiletable { ref data, .. } => Ok(data.len() as u64),
            _ => Ok(0),
        }
    }
}
impl TransientContextHandle {
    fn kwriteoff(
        self,
        id: usize,
        context: Arc<ContextLock>,
        buf: UserSliceRo,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        match self {
            Self::AddrSpace { addrspace } => {
                let mut chunks = buf.usizes();
                let mut words_read = 0;
                let mut next = || {
                    words_read += 1;
                    chunks.next().ok_or(Error::new(EINVAL))
                };

                match next()?? {
                    op @ ADDRSPACE_OP_MMAP | op @ ADDRSPACE_OP_TRANSFER => {
                        let fd = next()??;
                        let offset = next()??;
                        let page_span = crate::syscall::validate_region(next()??, next()??)?;
                        let flags = MapFlags::from_bits(next()??).ok_or(Error::new(EINVAL))?;

                        if fd == !0 {
                            if op == ADDRSPACE_OP_TRANSFER {
                                return Err(Error::new(EOPNOTSUPP));
                            }

                            return MemoryScheme::fmap_anonymous(
                                &addrspace,
                                &Map {
                                    offset,
                                    size: page_span.count * PAGE_SIZE,
                                    address: page_span.base.start_address().data(),
                                    flags,
                                },
                                false,
                                MemoryType::Writeback,
                                token,
                            );
                        } else {
                            return with_scheme_number(fd, token, |scheme, number, token| {
                                scheme.kfmap(
                                    number,
                                    &addrspace,
                                    &Map {
                                        offset,
                                        size: page_span.count * PAGE_SIZE,
                                        address: page_span.base.start_address().data(),
                                        flags,
                                    },
                                    op == ADDRSPACE_OP_TRANSFER,
                                    token,
                                )
                            });
                        }
                    }
                    ADDRSPACE_OP_MUNMAP => {
                        let page_span = crate::syscall::validate_region(next()??, next()??)?;

                        let unpin = false;
                        let res = addrspace.munmap(page_span, unpin, token)?;
                        handle_notify_files(res, token);
                    }
                    ADDRSPACE_OP_MPROTECT => {
                        let page_span = crate::syscall::validate_region(next()??, next()??)?;
                        let flags = MapFlags::from_bits(next()??).ok_or(Error::new(EINVAL))?;

                        addrspace.mprotect(page_span, flags, token)?;
                    }
                    _ => return Err(Error::new(EINVAL)),
                }
                Ok(words_read * size_of::<usize>())
            }
            Self::Regs(kind) => match kind {
                RegsKind::Float => {
                    let regs = unsafe { buf.read_exact::<FloatRegisters>()? };

                    try_stop_context(context, token, |context, _| {
                        // NOTE: The kernel will never touch floats

                        // Ignore the rare case of floating point
                        // registers being uninitiated
                        #[cfg(target_arch = "x86_64")]
                        context.set_fx_regs(regs)?;
                        #[cfg(not(target_arch = "x86_64"))]
                        context.set_fx_regs(regs);

                        Ok(size_of::<FloatRegisters>())
                    })
                }
                RegsKind::Int => {
                    let regs = unsafe { buf.read_exact::<IntRegisters>()? };
                    #[cfg(target_arch = "x86_64")]
                    if regs.rip >= crate::USER_END_OFFSET {
                        return Err(Error::new(EINVAL));
                    }

                    try_stop_context(context, token, |context, _| match context.regs_mut() {
                        None => {
                            println!(
                                "{}:{}: Couldn't read registers from stopped process",
                                file!(),
                                line!()
                            );
                            Err(Error::new(ENOTRECOVERABLE))
                        }
                        Some(stack) => {
                            stack.load(&regs);

                            Ok(size_of::<IntRegisters>())
                        }
                    })
                }
                RegsKind::Env => {
                    let regs = unsafe { buf.read_exact::<EnvRegisters>()? };
                    write_env_regs(context, regs, token)?;
                    Ok(size_of::<EnvRegisters>())
                }
            },
            Self::Sighandler => {
                let data = unsafe { buf.read_exact::<SetSighandlerData>()? };

                if data.user_handler >= crate::USER_END_OFFSET
                    || data.excp_handler >= crate::USER_END_OFFSET
                {
                    return Err(Error::new(EPERM));
                }
                if data.thread_control_addr >= crate::USER_END_OFFSET
                    || data.proc_control_addr >= crate::USER_END_OFFSET
                {
                    return Err(Error::new(EFAULT));
                }

                let state = if data.thread_control_addr != 0 && data.proc_control_addr != 0 {
                    let validate_off = |addr, sz| {
                        let off: usize = addr % PAGE_SIZE;
                        if off.is_multiple_of(align_of::<usize>()) && off + sz <= PAGE_SIZE {
                            Ok(off as u16)
                        } else {
                            Err(Error::new(EINVAL))
                        }
                    };

                    let addrsp = Arc::clone(context.read(token.token()).addr_space()?);

                    Some(SignalState {
                        threadctl_off: validate_off(
                            data.thread_control_addr,
                            size_of::<Sigcontrol>(),
                        )?,
                        procctl_off: validate_off(
                            data.proc_control_addr,
                            size_of::<SigProcControl>(),
                        )?,
                        user_handler: NonZeroUsize::new(data.user_handler)
                            .ok_or(Error::new(EINVAL))?,
                        excp_handler: NonZeroUsize::new(data.excp_handler),
                        thread_control: addrsp.borrow_frame_enforce_rw_allocated(
                            Page::containing_address(VirtualAddress::new(data.thread_control_addr)),
                            token,
                        )?,
                        proc_control: addrsp.borrow_frame_enforce_rw_allocated(
                            Page::containing_address(VirtualAddress::new(data.proc_control_addr)),
                            token,
                        )?,
                    })
                } else {
                    None
                };

                context.write(token.token()).sig = state;

                Ok(size_of::<SetSighandlerData>())
            }
            Self::ForeignCall => {
                // Three words: the entry, then the start and end of the native range. Three zeros
                // unregister. The registration only moves where this thread's own `syscall`
                // instructions resume, so it grants nothing, and no other thread may set it.
                if !cfg!(target_arch = "x86_64") {
                    return Err(Error::new(EOPNOTSUPP));
                }
                let mut words = buf.usizes();
                let mut next = || words.next().ok_or(Error::new(EINVAL))?;
                let (entry, start, end) = (next()?, next()?, next()?);
                if !Arc::ptr_eq(&context, &*crate::context::current()) {
                    return Err(Error::new(EPERM));
                }
                let registration = [entry, start, end];
                if registration != [0; 3]
                    && !(start < end && end <= crate::USER_END_OFFSET && (start..end).contains(&entry))
                {
                    return Err(Error::new(EINVAL));
                }
                // The context first, then this CPU's mirror: a switch in between copies the
                // context's value into the mirror.
                context.write(token.token()).foreign_call = registration;
                crate::percpu::PercpuBlock::current()
                    .foreign_call
                    .set(registration);
                Ok(3 * size_of::<usize>())
            }
            Self::Start => {
                let cpu_id = {
                    let mut guard = context.write(token.token());
                    match guard.status {
                        ref mut status @ Status::HardBlocked {
                            reason: HardBlockedReason::NotYetStarted,
                        } => {
                            *status = Status::Runnable;
                            guard.cpu_id
                        }
                        _ => return Err(Error::new(EINVAL)),
                    }
                };

                wakeup_context(&context, cpu_id, &mut token.downgrade());
                Ok(buf.len())
            }
            Self::Filetable { .. } | Self::OwnedFiletable => Err(Error::new(EBADF)),

            Self::CurrentFiletable => {
                let filetable_fd = buf.read_usize()?;
                with_scheme_number(
                    filetable_fd,
                    token,
                    |hopefully_this_scheme, number, token| {
                        verify_scheme(hopefully_this_scheme)?;

                        let switch_res = HANDLES
                            .write(token.token())
                            .install_filetable_switch(id, number, context);
                        if let Err((err, lease)) = switch_res {
                            if let Some(lease) = lease {
                                lease.release(token);
                            }
                            return Err(err);
                        }

                        Ok(size_of::<usize>())
                    },
                )
            }
            Self::CurrentAddrSpace => {
                let mut iter = buf.usizes();
                let addrspace_fd = iter.next().ok_or(Error::new(EINVAL))??;
                let sp = iter.next().ok_or(Error::new(EINVAL))??;
                let ip = iter.next().ok_or(Error::new(EINVAL))??;
                if ip >= crate::USER_END_OFFSET {
                    return Err(Error::new(EINVAL));
                }
                let arg1 = iter.next().transpose()?;

                with_scheme_number(
                    addrspace_fd,
                    token,
                    |hopefully_this_scheme, number, token| {
                        verify_scheme(hopefully_this_scheme)?;

                        let mut handles = HANDLES.write(token.token());
                        let addrspace = match handles.get(&number).ok_or(Error::new(EBADF))? {
                            Handle {
                                kind: ContextHandle::AddrSpace { addrspace },
                                ..
                            } => Arc::clone(addrspace),
                            _ => return Err(Error::new(EBADF)),
                        };

                        handles
                            .replace(
                                id,
                                Handle {
                                    context,
                                    kind: ContextHandle::AwaitingAddrSpaceChange {
                                        new: addrspace,
                                        new_sp: sp,
                                        new_ip: ip,
                                        arg1,
                                    },
                                },
                            )
                            .ok_or(Error::new(EBADF))?;

                        let written = if arg1.is_some() {
                            4 * size_of::<usize>()
                        } else {
                            3 * size_of::<usize>()
                        };

                        Ok(written)
                    },
                )
            }
            Self::MmapMinAddr(ref addrspace) => {
                let val = buf.read_usize()?;
                if val % PAGE_SIZE != 0 || val > crate::USER_END_OFFSET {
                    return Err(Error::new(EINVAL));
                }
                let mut lock_token = token.token();
                addrspace.acquire_write(lock_token.downgrade()).mmap_min = val;
                Ok(size_of::<usize>())
            }
            Self::SchedAffinity => {
                let cpuset = unsafe { buf.read_exact::<CpuSet>()? };

                context
                    .write(token.token())
                    .sched_affinity
                    .override_from(cpuset.raw());

                Ok(size_of_val(&cpuset))
            }
            Self::Status { privileged } => {
                let mut args = buf.usizes();

                let user_data = args.next().ok_or(Error::new(EINVAL))??;

                let context_verb =
                    ContextVerb::try_from_raw(user_data).ok_or(Error::new(EINVAL))?;

                match context_verb {
                    // TODO: lwp_park/lwp_unpark for bypassing procmgr?
                    ContextVerb::Unstop | ContextVerb::Stop if !privileged => {
                        Err(Error::new(EPERM))
                    }
                    ContextVerb::Stop => {
                        let mut guard = context.write(token.token());

                        match guard.status {
                            Status::Dead { .. } => return Err(Error::new(EOWNERDEAD)),
                            Status::HardBlocked {
                                reason: HardBlockedReason::AwaitingMmap { .. },
                            } => return Ok(size_of::<usize>()),
                            _ => (),
                        }
                        guard.status = Status::HardBlocked {
                            reason: HardBlockedReason::Stopped,
                        };
                        // TODO: wait for context to be switched away from, and/or IPI?
                        Ok(size_of::<usize>())
                    }
                    ContextVerb::Unstop => {
                        let mut guard = context.write(token.token());

                        if let Status::HardBlocked {
                            reason: HardBlockedReason::Stopped,
                        } = guard.status
                        {
                            guard.status = Status::Runnable;
                            let cpu_id = guard.cpu_id;
                            drop(guard);
                            wakeup_context(&context, cpu_id, &mut token.downgrade());
                        }
                        Ok(size_of::<usize>())
                    }
                    ContextVerb::Interrupt => {
                        unblock_context(&context, &mut token.token().downgrade());
                        Ok(size_of::<usize>())
                    }
                    ContextVerb::ForceKill => {
                        if context::is_current(&context) {
                            Err(Error::new(EINVAL))
                        } else {
                            context::request_forcekill(&context, &mut token.downgrade());
                            Ok(size_of::<usize>())
                        }
                    }
                }
            }
            Self::Attr => {
                let info = unsafe { buf.read_exact::<ProcSchemeAttrs>()? };

                let len = info
                    .debug_name
                    .iter()
                    .position(|c| *c == 0)
                    .unwrap_or(info.debug_name.len())
                    .min(crate::context::context::CONTEXT_NAME_CAPAC);

                let mut guard = context.write(token.token());
                let debug_name = core::str::from_utf8(&info.debug_name[..len])
                    .map_err(|_| Error::new(EINVAL))?;
                guard.name.clear();
                guard.name.push_str(debug_name);

                guard.pid = info.pid as usize;
                guard.euid = info.euid;
                guard.egid = info.egid;
                guard.prio = (info.prio as usize).min(39);

                #[cfg(feature = "profiling")]
                {
                    let debug_id = guard.debug_id;
                    let debug_name = guard.name;
                    drop(guard);
                    crate::profiling::DBG_ID_MAP
                        .write(token.token())
                        .insert(debug_id, debug_name);
                }
                Ok(size_of::<ProcSchemeAttrs>())
            }
            Self::OpenViaDup => {
                let mut args = buf.usizes();

                let user_data = args.next().ok_or(Error::new(EINVAL))??;

                let context_verb =
                    ContextVerb::try_from_raw(user_data).ok_or(Error::new(EINVAL))?;

                match context_verb {
                    ContextVerb::ForceKill => {
                        if context::is_current(&context) {
                            Err(Error::new(EINVAL))
                        } else {
                            Err(Error::new(EPERM))
                        }
                    }
                    _ => Err(Error::new(EINVAL)),
                }
            }
            _ => Err(Error::new(EBADF)),
        }
    }
    fn kreadoff(
        &self,
        _id: usize,
        context: Arc<ContextLock>,
        buf: UserSliceWo,
        offset: u64,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        match self {
            Self::Regs(kind) => {
                union Output {
                    float: FloatRegisters,
                    int: IntRegisters,
                    env: EnvRegisters,
                }

                let (output, size) = match kind {
                    RegsKind::Float => {
                        let context = context.read(token.token());
                        // NOTE: The kernel will never touch floats

                        (
                            Output {
                                float: context.get_fx_regs(),
                            },
                            size_of::<FloatRegisters>(),
                        )
                    }
                    RegsKind::Int => {
                        try_stop_context(context, token, |context, _| match context.regs() {
                            None => {
                                assert!(!context.running, "try_stop_context is broken, clearly");
                                println!(
                                    "{}:{}: Couldn't read registers from stopped process",
                                    file!(),
                                    line!()
                                );
                                Err(Error::new(ENOTRECOVERABLE))
                            }
                            Some(stack) => {
                                let mut regs = IntRegisters::default();
                                stack.save(&mut regs);
                                Ok((Output { int: regs }, size_of::<IntRegisters>()))
                            }
                        })?
                    }
                    RegsKind::Env => (
                        Output {
                            env: read_env_regs(context, token)?,
                        },
                        size_of::<EnvRegisters>(),
                    ),
                };

                let src_buf =
                    unsafe { slice::from_raw_parts(&output as *const _ as *const u8, size) };

                buf.copy_common_bytes_from_slice(src_buf)
            }
            Self::AddrSpace { addrspace } => {
                let Ok(offset) = usize::try_from(offset) else {
                    return Ok(0);
                };
                let grants_to_skip = offset / size_of::<GrantDesc>();

                // Output a list of grant descriptors, sufficient to allow relibc's fork()
                // implementation to fmap MAP_SHARED grants.
                let mut grants_read = 0;

                let mut dst = [GrantDesc::default(); 16];

                let mut token = token.token();
                let addr_space = addrspace.acquire_read(token.downgrade());
                for (dst, (grant_base, grant_info)) in dst
                    .iter_mut()
                    .zip(addr_space.grants.iter().skip(grants_to_skip))
                {
                    *dst = GrantDesc {
                        base: grant_base.start_address().data(),
                        size: grant_info.page_count() * PAGE_SIZE,
                        flags: grant_info.grant_flags(),
                        // The !0 is not a sentinel value; the availability of `offset` is
                        // indicated by the GRANT_SCHEME flag.
                        offset: grant_info.file_ref().map_or(!0, |f| f.base_offset as u64),
                    };
                    grants_read += 1;
                }
                drop(addr_space);
                for (src, chunk) in dst
                    .iter()
                    .take(grants_read)
                    .zip(buf.in_exact_chunks(size_of::<GrantDesc>()))
                {
                    chunk.copy_exactly(src)?;
                }

                Ok(grants_read * size_of::<GrantDesc>())
            }

            Self::Filetable { data, .. } => read_from(buf, data, offset),
            Self::MmapMinAddr(addrspace) => {
                let mmap_min = {
                    let mut token = token.token();
                    let addr = addrspace.acquire_read(token.downgrade());
                    addr.mmap_min
                };
                buf.write_usize(mmap_min)?;
                Ok(size_of::<usize>())
            }
            Self::SchedAffinity => {
                let mask = syscall::CpuSet::from_raw_mask(
                    context.read(token.token()).sched_affinity.to_raw(),
                );

                buf.copy_exactly(mask.as_bytes())?;
                Ok(size_of_val(&mask))
            } // TODO: Replace write() with SYS_SENDFD?
            Self::Status { .. } => {
                let status = {
                    let (status, being_sigkilled) = {
                        let context = context.read(token.token());
                        (context.status.clone(), context.being_sigkilled)
                    };
                    match status {
                        Status::Runnable | Status::Dead { excp: None } if being_sigkilled => {
                            ContextStatus::ForceKilled
                        }
                        Status::Dead { excp: None } => ContextStatus::Dead,
                        Status::Dead { excp: Some(excp) } => {
                            let (status, payload) =
                                buf.split_at(size_of::<usize>()).ok_or(Error::new(EINVAL))?;
                            status.copy_from_slice(
                                &(ContextStatus::UnhandledExcp as usize).to_ne_bytes(),
                            )?;
                            let len = payload.copy_common_bytes_from_slice(&excp)?;
                            return Ok(size_of::<usize>() + len);
                        }
                        Status::Runnable => ContextStatus::Runnable,
                        Status::Blocked => ContextStatus::Blocked,
                        Status::HardBlocked {
                            reason: HardBlockedReason::NotYetStarted,
                        } => ContextStatus::NotYetStarted,
                        Status::HardBlocked {
                            reason: HardBlockedReason::Stopped,
                        } => ContextStatus::Stopped,
                        _ => ContextStatus::Other,
                    }
                };
                buf.copy_common_bytes_from_slice(&(status as usize).to_ne_bytes())
            }
            Self::Attr => {
                let mut debug_name = [0; 32];
                let (euid, egid, pid, name, prio) = {
                    let c = context.read(token.token());
                    (c.euid, c.egid, c.pid as u32, c.name, c.prio as u32)
                };
                let min = name.len().min(debug_name.len());
                debug_name[..min].copy_from_slice(&name.as_bytes()[..min]);
                buf.copy_common_bytes_from_slice(&ProcSchemeAttrs {
                    pid,
                    euid,
                    egid,
                    prio,
                    debug_name,
                })
            }
            Self::ForeignCall => {
                let words = context.read(token.token()).foreign_call;
                let mut bytes = [0_u8; 3 * size_of::<usize>()];
                for (chunk, word) in bytes.chunks_exact_mut(size_of::<usize>()).zip(words) {
                    chunk.copy_from_slice(&word.to_ne_bytes());
                }
                buf.copy_common_bytes_from_slice(&bytes)
            }
            Self::Sighandler => {
                let data = match context.read(token.token()).sig {
                    Some(ref sig) => SetSighandlerData {
                        excp_handler: sig.excp_handler.map_or(0, NonZeroUsize::get),
                        user_handler: sig.user_handler.get(),
                        proc_control_addr: sig.procctl_off.into(),
                        thread_control_addr: sig.threadctl_off.into(),
                    },
                    None => SetSighandlerData::default(),
                };
                buf.copy_common_bytes_from_slice(&data)
            }

            // TODO: Find a better way to switch address spaces, since they also require switching
            // the instruction and stack pointer. Maybe remove `<pid>/regs` altogether and replace it
            // with `<pid>/ctx`
            _ => Err(Error::new(EBADF)),
        }
    }
    pub fn kcall(
        &self,
        id: usize,
        payload: UserSliceRw,
        flags: CallFlags,
        metadata: &[u64],
        context: Arc<ContextLock>,
        consumed: Option<ConsumedFile>,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        if let Self::Status { .. } = self {
            let outcome = (|| -> Result<Option<usize>> {
                if !flags.contains(CallFlags::WRITE) {
                    return Err(Error::new(EINVAL));
                }
                let mut args = payload.usizes();
                let user_data = args.next().ok_or(Error::new(EINVAL))??;
                let context_verb =
                    ContextVerb::try_from_raw(user_data).ok_or(Error::new(EINVAL))?;
                match context_verb {
                    ContextVerb::ForceKill => {
                        if context::is_current(&context) {
                            if consumed.is_none() {
                                return Err(Error::new(EINVAL));
                            }
                            forcekill_self_unmap(args, token)?;
                            Ok(None)
                        } else {
                            context::request_forcekill(&context, &mut token.downgrade());
                            Ok(Some(size_of::<usize>()))
                        }
                    }
                    _ => Err(Error::new(EINVAL)),
                }
            })();
            match outcome {
                Ok(None) => forcekill_self_exit(id, context, flags, consumed, token),
                Ok(Some(n)) => {
                    if let Some(consumed) = consumed {
                        consumed.finish(token);
                    }
                    return Ok(n);
                }
                Err(err) => {
                    if let Some(consumed) = consumed {
                        consumed.finish(token);
                    }
                    return Err(err);
                }
            }
        }

        let res = match self {
            Self::OpenViaDup => (|| -> Result<usize> {
                let verb: u8 = (*metadata.first().ok_or(Error::new(EINVAL))?)
                    .try_into()
                    .map_err(|_| Error::new(EINVAL))?;
                let verb = ProcSchemeVerb::try_from_raw(verb).ok_or(Error::new(EINVAL))?;

                // FerrionOS lockdown (S13): any thread could raise its I/O privilege here. Port
                // I/O now comes from the memory scheme's `port-io` handle, which only a process
                // holding the hardware right reaches.
                Err(Error::new(match verb {
                    ProcSchemeVerb::Iopl => EPERM,
                    _ => EINVAL,
                }))
            })(),
            Self::Filetable {
                filetable,
                binary_format,
                ..
            } => (|| -> Result<usize> {
                let op = syscall::flag::FileTableVerb::try_from_raw(
                    u8::try_from(*metadata.first().ok_or(Error::new(EINVAL))?)
                        .map_err(|_| Error::new(EINVAL))?,
                )
                .ok_or(Error::new(EINVAL))?;

                match op {
                    FileTableVerb::Close => {
                        FdTblLease::with_weak(filetable, token, |files, token| {
                            let max_payload_bytes =
                                crate::context::CONTEXT_MAX_FILES * size_of::<usize>();
                            if !payload.len().is_multiple_of(size_of::<usize>())
                                || payload.len() > max_payload_bytes
                            {
                                return Err(Error::new(EINVAL));
                            }
                            let fd_count = payload.len() / size_of::<usize>();
                            let mut fds = Vec::new();
                            crate::percpu::user_charged(|| fds.try_reserve_exact(fd_count))
                                .map_err(|_| Error::new(ENOMEM))?;
                            for chunk in payload.in_exact_chunks(size_of::<usize>()) {
                                let fd = chunk.read_usize()?;
                                fds.push(FileHandle::from(fd));
                            }
                            assert_eq!(fds.len(), fd_count);
                            let num_fds = fds.len();
                            let files_to_close =
                                files.write(token.token()).bulk_remove_files(&fds)?;
                            let cross_ctx = !Arc::ptr_eq(&context, &*context::current());
                            files_to_close.into_iter().for_each(|file| {
                                if cross_ctx {
                                    crate::context::file::track_dma_detach_for_context(
                                        &context,
                                        &file.description,
                                        token,
                                    );
                                }
                                let _ = file.close(token);
                            });
                            Ok(num_fds)
                        })
                    }
                    FileTableVerb::Dup2 | FileTableVerb::Move => {
                        let mut it = payload.usizes();
                        let old = FileHandle(it.next().ok_or(Error::new(EINVAL)).flatten()?);
                        let new = FileHandle(it.next().ok_or(Error::new(EINVAL)).flatten()?);
                        if it.next().is_some() {
                            return Err(Error::new(EINVAL));
                        }

                        if old == new {
                            return Ok(0);
                        }
                        let (dup, detach_slot) = if matches!(op, FileTableVerb::Dup2) {
                            let file = {
                                let mut context = context.read(token.token());
                                let (context, mut lock_token) = context.token_split();
                                context.get_file(old, &mut lock_token)
                            }
                            .ok_or(Error::new(EBADF))?;
                            match crate::context::file::reserve_user_detach_slot(
                                &file.description,
                                &mut token.token().downgrade(),
                            ) {
                                Ok(slot) => (Some(file), slot),
                                Err(err) => {
                                    file.close_in_flight(token);
                                    return Err(err);
                                }
                            }
                        } else {
                            (None, crate::scheme::user::UserTodoSlot::empty())
                        };
                        let replaced = {
                            let mut context = context.read(token.token());
                            let (context, mut lock_token) = context.token_split();
                            let mut files = context.files.write(lock_token.token());
                            match dup {
                                Some(file) => files
                                    .replace_file(new, file)
                                    .map_err(|file| (Error::new(EMFILE), Some(file))),
                                None => match files.remove_file(old) {
                                    None => Err((Error::new(EBADF), None)),
                                    Some(file) => match files.replace_file(new, file) {
                                        Ok(displaced) => Ok(displaced),
                                        Err(file) => Err((
                                            Error::new(EMFILE),
                                            files.try_insert_free_file(old, file).err(),
                                        )),
                                    },
                                },
                            }
                        };
                        match replaced {
                            Ok(displaced) => {
                                detach_slot.commit();
                                if let Some(displaced) = displaced {
                                    if !Arc::ptr_eq(&context, &*context::current()) {
                                        crate::context::file::track_dma_detach_for_context(
                                            &context,
                                            &displaced.description,
                                            token,
                                        );
                                    }
                                    let _ = displaced.close(token);
                                }
                                Ok(0)
                            }
                            Err((err, file)) => {
                                drop(detach_slot);
                                if let Some(file) = file {
                                    if matches!(op, FileTableVerb::Move) {
                                        if !Arc::ptr_eq(&context, &*context::current()) {
                                            crate::context::file::track_dma_detach_for_context(
                                                &context,
                                                &file.description,
                                                token,
                                            );
                                        }
                                        let _ = file.close(token);
                                    } else {
                                        file.close_in_flight(token);
                                    }
                                }
                                Err(err)
                            }
                        }
                    }
                    FileTableVerb::Resize => {
                        FdTblLease::with_weak(filetable, token, |files, token| {
                            let Some(&[which, size]) = metadata.get(1..3) else {
                                return Err(Error::new(EINVAL));
                            };
                            files
                                .write(token.token())
                                .resize(which as usize, size as usize)?;
                            Ok(size as usize)
                        })
                    }
                    FileTableVerb::Refresh => {
                        let new_data =
                            FdTblLease::with_weak(filetable, token, |filetable, token| {
                                build_filetable_data(filetable, *binary_format, token)
                            })?;

                        let mut handles = HANDLES.write(token.token());
                        handles
                            .set_filetable_data(id, new_data)
                            .ok_or(Error::new(EBADF))?;

                        Ok(0)
                    }
                    FileTableVerb::Swap => {
                        let mut it = payload.usizes();
                        let fd1 = FileHandle(it.next().ok_or(Error::new(EINVAL)).flatten()?);
                        let fd2 = FileHandle(it.next().ok_or(Error::new(EINVAL)).flatten()?);
                        if it.next().is_some() {
                            return Err(Error::new(EINVAL));
                        }

                        if fd1 == fd2 {
                            return Ok(0);
                        }
                        let mut context = context.read(token.token());
                        let (context, mut token) = context.token_split();
                        let mut files = context.files.write(token.token());
                        if files.get_file(fd1).is_none() || files.get_file(fd2).is_none() {
                            return Err(Error::new(EBADF));
                        }
                        let file1 = files.remove_file(fd1).expect("validated occupied");
                        let file2 = files.remove_file(fd2).expect("validated occupied");
                        files
                            .try_insert_free_file(fd1, file2)
                            .expect("already removed, must succeed");
                        files
                            .try_insert_free_file(fd2, file1)
                            .expect("already removed, must succeed");
                        Ok(0)
                    }

                    _ => Err(Error::new(EOPNOTSUPP)),
                }
            })(),
            Self::AddrSpace { addrspace } => (|| -> Result<usize> {
                let op = syscall::flag::NumaVerb::try_from_raw(
                    *metadata.first().ok_or(Error::new(EINVAL))?,
                )
                .ok_or(Error::new(EINVAL))?;

                let NumaVerb::MemPolicy = op;

                if !numa::is_supported() {
                    return Err(Error::new(EOPNOTSUPP));
                }

                if flags.contains(CallFlags::WRITE) {
                    let mem_policy =
                        NumaMemoryPolicy::try_from(unsafe { payload.read_exact::<u64>()? })?;
                    let mut addrspace = addrspace.acquire_write(token.downgrade());
                    addrspace.table.utable.allocator_mut().0 = mem_policy;
                }
                if flags.contains(CallFlags::READ) {
                    let addrspace = addrspace.acquire_read(token.downgrade());
                    let mem_policy = (addrspace.table.utable.allocator().0 as u32).to_ne_bytes();
                    drop(addrspace);
                    payload.copy_from_slice(&mem_policy)?;
                }
                Ok(0)
            })(),
            Self::Attr => (|| -> Result<usize> {
                let verb = *metadata.first().ok_or(Error::new(EINVAL))?;
                if verb != ATTR_CALL_SET_RUID {
                    return Err(Error::new(EINVAL));
                }
                let raw_ruid = *metadata.get(1).ok_or(Error::new(EINVAL))?;
                let ruid = u32::try_from(raw_ruid).map_err(|_| Error::new(EINVAL))?;
                context.write(token.token()).ruid = ruid;
                Ok(0)
            })(),
            _ => Err(Error::new(EBADF)),
        };

        if let Some(consumed) = consumed {
            consumed.finish(token);
        }
        res
    }
}

fn forcekill_self_unmap(
    mut args: impl Iterator<Item = Result<usize>>,
    token: &mut CleanLockToken,
) -> Result<()> {
    if let Some(post_unmap) = args.next() {
        let base = post_unmap?;
        let size = args.next().ok_or(Error::new(EINVAL))??;

        if size > 0 {
            let addrsp = AddrSpace::current()?;
            let res = addrsp.munmap(
                PageSpan::validate_nonempty(VirtualAddress::new(base), size)
                    .ok_or(Error::new(EINVAL))?,
                false,
                token,
            )?;
            handle_notify_files(res, token);
        }
    }
    Ok(())
}

fn forcekill_self_exit(
    id: usize,
    context: Arc<ContextLock>,
    flags: CallFlags,
    consumed: Option<ConsumedFile>,
    token: &mut CleanLockToken,
) -> ! {
    match consumed {
        Some(ConsumedFile::Last(desc)) => {
            assert!(flags.contains(CallFlags::CONSUME));
            assert!(desc.number == id);
            assert!(matches!(
                desc.scheme_ref,
                KernelSchemeRef::Global(GlobalSchemes::Proc)
            ));
            let close_res = desc.try_close(token);
            assert!(close_res.is_ok());
            assert!(HANDLES.read(token.token()).get(&id).is_none());
        }
        Some(ConsumedFile::Lease(lease)) => {
            assert!(!flags.contains(CallFlags::CONSUME));
            {
                let desc = lease.description().read(token.token());
                assert!(desc.number == id);
                assert!(matches!(
                    desc.scheme_ref,
                    KernelSchemeRef::Global(GlobalSchemes::Proc)
                ));
            }
            let was_last = Arc::strong_count(lease.description()) == 1;
            lease.release(token);
            if was_last {
                assert!(HANDLES.read(token.token()).get(&id).is_none());
            }
        }
        None => unreachable!("self ForceKill requires CONSUME"),
    }
    drop(context);
    crate::syscall::exit_this_context(None, token);
}

fn write_env_regs(
    context: Arc<ContextLock>,
    regs: EnvRegisters,
    token: &mut CleanLockToken,
) -> Result<()> {
    if context::is_current(&context) {
        context::current()
            .write(token.token())
            .write_current_env_regs(regs)
    } else {
        try_stop_context(context, token, |context, _| context.write_env_regs(regs))
    }
}

fn read_env_regs(context: Arc<ContextLock>, token: &mut CleanLockToken) -> Result<EnvRegisters> {
    if context::is_current(&context) {
        context::current()
            .read(token.token())
            .read_current_env_regs()
    } else {
        try_stop_context(context, token, |context, _| context.read_env_regs())
    }
}
