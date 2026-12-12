//! File structs

use crate::{
    context::{
        self,
        context::{FdTbl, LockedFdTbl},
        dma::{track_dma_pending, DmaTrackTarget, PendingCloseAcks},
        memory::AddrSpaceWrapper,
        ContextLock,
    },
    event,
    scheme::{
        user::{UserInner, UserScheme, UserTodoSlot},
        KernelSchemes,
    },
    sync::{CleanLockToken, LockToken, RwLock, L1, L6},
    syscall::error::Result,
};
use alloc::{
    sync::{Arc, Weak},
    vec::Vec,
};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use syscall::{
    schemev2::NewFdFlags, Error, GlobalSchemes, RwFlags, ENODEV, ENOMEM, EOWNERDEAD, O_APPEND,
    O_NONBLOCK,
};

static LIVE_FILE_DESCRIPTIONS: AtomicUsize = AtomicUsize::new(0);
static CREATED_FILE_DESCRIPTIONS: AtomicUsize = AtomicUsize::new(0);
static DESCRIPTIONS_DROPPED_UNCLOSED: AtomicUsize = AtomicUsize::new(0);
static DESCRIPTIONS_DROPPED_SCHEME_GONE: AtomicUsize = AtomicUsize::new(0);
static FILE_TABLE_LEASES_DROPPED_UNRELEASED: AtomicUsize = AtomicUsize::new(0);
static UNCLOSED_DROP_LOGGED: AtomicBool = AtomicBool::new(false);
static UNRELEASED_FDTBL_LEASE_LOGGED: AtomicBool = AtomicBool::new(false);
const MAX_CLOSE_FANOUT: usize = crate::context::CONTEXT_MAX_FILES;

pub fn live_file_descriptions() -> usize {
    LIVE_FILE_DESCRIPTIONS.load(Ordering::SeqCst)
}

pub fn created_file_descriptions() -> usize {
    CREATED_FILE_DESCRIPTIONS.load(Ordering::SeqCst)
}

pub fn descriptions_dropped_unclosed() -> usize {
    DESCRIPTIONS_DROPPED_UNCLOSED.load(Ordering::Relaxed)
}

pub fn descriptions_dropped_scheme_gone() -> usize {
    DESCRIPTIONS_DROPPED_SCHEME_GONE.load(Ordering::Relaxed)
}

pub fn file_table_leases_dropped_unreleased() -> usize {
    FILE_TABLE_LEASES_DROPPED_UNRELEASED.load(Ordering::Relaxed)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CloseState {
    Open,
    Closed,
    SchemeGone,
}

#[derive(Debug)]
struct LiveFileDescGuard {
    state: CloseState,
    scheme_id: Option<usize>,
    number: usize,
}

impl LiveFileDescGuard {
    fn new(scheme_id: Option<usize>, number: usize) -> Self {
        let prev_live = LIVE_FILE_DESCRIPTIONS.fetch_add(1, Ordering::SeqCst);
        assert!(prev_live < usize::MAX);
        let prev_created = CREATED_FILE_DESCRIPTIONS.fetch_add(1, Ordering::SeqCst);
        assert!(prev_created < usize::MAX);
        Self {
            state: CloseState::Open,
            scheme_id,
            number,
        }
    }
}

impl Drop for LiveFileDescGuard {
    fn drop(&mut self) {
        let prev = LIVE_FILE_DESCRIPTIONS.fetch_sub(1, Ordering::SeqCst);
        assert!(prev > 0);
        match self.state {
            CloseState::Closed => {}
            CloseState::SchemeGone => {
                let prev_gone = DESCRIPTIONS_DROPPED_SCHEME_GONE.fetch_add(1, Ordering::Relaxed);
                assert!(prev_gone < usize::MAX);
            }
            CloseState::Open => {
                let prev_unclosed = DESCRIPTIONS_DROPPED_UNCLOSED.fetch_add(1, Ordering::Relaxed);
                assert!(prev_unclosed < usize::MAX);
                if !UNCLOSED_DROP_LOGGED.swap(true, Ordering::Relaxed) {
                    if let Some(id) = self.scheme_id {
                        warn!(
                            "descriptions_dropped_unclosed: scheme_id={} number={}",
                            id, self.number
                        );
                    } else {
                        warn!(
                            "descriptions_dropped_unclosed: scheme_id=none number={}",
                            self.number
                        );
                    }
                }
            }
        }
    }
}

#[derive(Debug)]
pub enum CloseItem {
    Descriptor { file: FileDescriptor, detach: bool },
    Filetable { table: FdTbl, detach: bool },
}

const _: () = assert!(core::mem::size_of::<CloseItem>() <= 64);

pub type LockedFileDescription = RwLock<L6, FileDescription>;

#[derive(Clone, Debug)]
pub enum KernelSchemeRef {
    SchemeMgr,
    Global(GlobalSchemes),
    User(Weak<UserInner>),
}
impl KernelSchemeRef {
    pub fn upgrade(&self) -> Result<KernelSchemes> {
        Ok(match self {
            Self::SchemeMgr => KernelSchemes::SchemeMgr,
            Self::Global(gl) => KernelSchemes::Global(*gl),
            Self::User(u) => {
                KernelSchemes::User(UserScheme::new(u.upgrade().ok_or(Error::new(ENODEV))?))
            }
        })
    }
    #[inline]
    pub fn same_ref_as(&self, other: &KernelSchemes) -> bool {
        match (self, other) {
            (Self::SchemeMgr, KernelSchemes::SchemeMgr) => true,
            (Self::Global(gl1), KernelSchemes::Global(gl2)) => gl1 == gl2,
            (Self::User(weak), KernelSchemes::User(user)) => {
                Weak::as_ptr(weak) == Arc::as_ptr(&user.inner)
            }
            _ => false,
        }
    }
}

/// A file description, as defined in e.g. POSIX.
//
// TODO: Consider "rotating" the way these are stored so that there's one big file description
// array/radix tree per scheme. That would improve efficiency in part because `scheme_ref` would be
// implicit. The scheme can be pointed to either by aligning-down the pointers or in the
// `PageInfo`s. Another advantage is that `number` can be typed into e.g. `Arc<T>`, improving code
// clarity and likely performance as redundant slabs/hashmaps can be eliminated.
#[derive(Debug)]
pub struct FileDescription {
    /// The current file offset (seek)
    // XXX: This is stored in the kernel because of the nowadays rather stupid design decision of
    // POSIX to associate the file cursor with *file descriptions* rather than *file descriptors*.
    // This makes it much harder to move that state to userspace as POSIX applications can
    // technically expect this cursor to be updated across multiple fork children whose address
    // spaces can have diverged for long. It would be good to either work around that, or find
    // another use for this field for the other 99% of cases in practice.
    pub offset: u64,
    /// The scheme that this file refers to
    pub scheme_ref: KernelSchemeRef,
    /// An arbitrary identifier chosen by the scheme to distinguish between file descriptions it
    /// provides.
    pub number: usize,
    /// The flags passed to open or fcntl(SETFL)
    pub flags: u32,
    pub internal_flags: InternalFlags,
    close_slot: UserTodoSlot,
    _live: LiveFileDescGuard,
}
#[derive(Clone, Debug)]
pub struct FileDescriptionSnapshot {
    pub offset: u64,
    pub scheme_ref: KernelSchemeRef,
    pub number: usize,
    pub flags: u32,
    pub internal_flags: InternalFlags,
}
impl FileDescriptionSnapshot {
    pub fn rw_flags(&self, rw: RwFlags) -> u32 {
        let mut ret = self.flags & !(O_NONBLOCK | O_APPEND) as u32;
        if rw.contains(RwFlags::APPEND) {
            ret |= O_APPEND as u32;
        }
        if rw.contains(RwFlags::NONBLOCK) {
            ret |= O_NONBLOCK as u32;
        }
        ret
    }
}
bitflags! {
    #[derive(Clone, Copy, Debug)]
    pub struct InternalFlags: u32 {
        const POSITIONED = 1 << 0;
        const NOTIFY_ON_NEXT_DETACH = 1 << 1;
        const DMA_QUARANTINE = 1 << 2;
    }
}
impl FileDescription {
    fn new_with_slot(
        offset: u64,
        scheme_ref: KernelSchemeRef,
        number: usize,
        flags: u32,
        internal_flags: InternalFlags,
        close_slot: UserTodoSlot,
    ) -> Self {
        let scheme_id = scheme_ref.upgrade().ok().map(|s| s.scheme_id().get());
        Self {
            offset,
            scheme_ref,
            number,
            flags,
            internal_flags,
            close_slot,
            _live: LiveFileDescGuard::new(scheme_id, number),
        }
    }

    pub fn new(
        offset: u64,
        scheme_ref: KernelSchemeRef,
        number: usize,
        flags: u32,
        internal_flags: InternalFlags,
    ) -> Self {
        assert!(!matches!(scheme_ref, KernelSchemeRef::User(_)));
        Self::new_with_slot(
            offset,
            scheme_ref,
            number,
            flags,
            internal_flags,
            UserTodoSlot::empty(),
        )
    }

    pub fn try_new_locked_with_slot(
        offset: u64,
        scheme_ref: KernelSchemeRef,
        number: usize,
        flags: u32,
        internal_flags: InternalFlags,
        close_slot: UserTodoSlot,
    ) -> core::result::Result<Arc<LockedFileDescription>, (Error, UserTodoSlot)> {
        let mut slot = match crate::percpu::user_charged(|| {
            Arc::<LockedFileDescription>::try_new_uninit()
        }) {
            Ok(slot) => slot,
            Err(_) => return Err((Error::new(ENOMEM), close_slot)),
        };
        let slot_mut = Arc::get_mut(&mut slot).expect("fresh Arc::try_new_uninit is unique");
        let desc = Self::new_with_slot(
            offset,
            scheme_ref,
            number,
            flags,
            internal_flags,
            close_slot,
        );
        slot_mut.write(RwLock::new(desc));
        Ok(unsafe { slot.assume_init() })
    }

    pub fn try_new_locked(
        offset: u64,
        scheme_ref: KernelSchemeRef,
        number: usize,
        flags: u32,
        internal_flags: InternalFlags,
        token: LockToken<'_, L1>,
    ) -> Result<Arc<LockedFileDescription>> {
        let close_slot = match scheme_ref {
            KernelSchemeRef::User(ref weak) => match weak.upgrade() {
                Some(user) => user.reserve_todo_slots(1, token)?,
                None => UserTodoSlot::empty(),
            },
            _ => UserTodoSlot::empty(),
        };
        Self::try_new_locked_with_slot(
            offset,
            scheme_ref,
            number,
            flags,
            internal_flags,
            close_slot,
        )
        .map_err(|(err, _slot)| err)
    }

    pub fn snapshot(&self) -> FileDescriptionSnapshot {
        FileDescriptionSnapshot {
            offset: self.offset,
            scheme_ref: self.scheme_ref.clone(),
            number: self.number,
            flags: self.flags,
            internal_flags: self.internal_flags,
        }
    }
}
impl InternalFlags {
    pub fn from_extra0(fl: u8, allow_dma_quarantine: bool) -> Option<Self> {
        static IGNORED_QUARANTINE_LOGGED: AtomicBool = AtomicBool::new(false);
        let flags = NewFdFlags::from_bits(fl)?;
        let mut result = Self::empty();
        result.set(Self::POSITIONED, flags.contains(NewFdFlags::POSITIONED));
        if flags.contains(NewFdFlags::DMA_QUARANTINE) {
            if allow_dma_quarantine {
                result.insert(Self::DMA_QUARANTINE);
            } else if !IGNORED_QUARANTINE_LOGGED.swap(true, Ordering::Relaxed) {
                warn!("Ignoring DMA quarantine request from an unauthorized scheme");
            }
        }
        Some(result)
    }
}

/// A file descriptor
#[derive(Clone, Debug)]
#[must_use = "File descriptors must be closed"]
pub struct FileDescriptor {
    /// Corresponding file description
    pub description: Arc<LockedFileDescription>,
}

pub fn reserve_user_close_slot(
    scheme: &KernelSchemes,
    token: &mut LockToken<L1>,
) -> Result<UserTodoSlot> {
    match scheme {
        KernelSchemes::User(user) => user.inner.reserve_todo_slots(1, token.token()),
        _ => Ok(UserTodoSlot::empty()),
    }
}

pub fn reserve_user_detach_slot(
    desc: &Arc<LockedFileDescription>,
    token: &mut LockToken<L1>,
) -> Result<UserTodoSlot> {
    let scheme_ref = desc.read(token.token()).scheme_ref.clone();
    match scheme_ref {
        KernelSchemeRef::User(weak) => match weak.upgrade() {
            Some(user) => user.reserve_todo_slots(1, token.token()),
            None => Ok(UserTodoSlot::empty()),
        },
        _ => Ok(UserTodoSlot::empty()),
    }
}

pub fn release_user_detach_slot(desc: &Arc<LockedFileDescription>, token: &mut LockToken<L1>) {
    let scheme_ref = desc.read(token.token()).scheme_ref.clone();
    if let KernelSchemeRef::User(weak) = scheme_ref
        && let Some(user) = weak.upgrade()
    {
        user.release_reserved_slots(1);
    }
}

pub(crate) fn track_dma_detach(
    scheme_ref: &KernelSchemeRef,
    number: usize,
    internal_flags: InternalFlags,
    target: DmaTrackTarget<'_>,
    token: &mut CleanLockToken,
) {
    if !internal_flags.contains(InternalFlags::DMA_QUARANTINE) {
        return;
    }
    let pending = match scheme_ref.upgrade() {
        Ok(KernelSchemes::User(user)) if user.is_daemon_alive() => {
            user.register_dma_close(number, false)
        }
        _ => None,
    };
    track_dma_pending(pending, target, token);
}

pub(crate) fn track_dma_detach_desc(
    desc: &Arc<LockedFileDescription>,
    target: DmaTrackTarget<'_>,
    token: &mut CleanLockToken,
) {
    let (scheme_ref, number, internal_flags) = {
        let guard = desc.read(token.token());
        if !guard.internal_flags.contains(InternalFlags::DMA_QUARANTINE) {
            return;
        }
        (guard.scheme_ref.clone(), guard.number, guard.internal_flags)
    };
    track_dma_detach(&scheme_ref, number, internal_flags, target, token);
}

pub(crate) fn track_dma_detach_for_context(
    context: &Arc<ContextLock>,
    desc: &Arc<LockedFileDescription>,
    token: &mut CleanLockToken,
) {
    let (scheme_ref, number, internal_flags) = {
        let guard = desc.read(token.token());
        if !guard.internal_flags.contains(InternalFlags::DMA_QUARANTINE) {
            return;
        }
        (guard.scheme_ref.clone(), guard.number, guard.internal_flags)
    };
    let target_space = {
        let guard = context.read(token.token());
        guard
            .addr_space
            .clone()
            .or_else(|| guard.exiting_addr_space.clone())
    };
    if let Some(space) = target_space {
        track_dma_detach(
            &scheme_ref,
            number,
            internal_flags,
            DmaTrackTarget::Space(&space),
            token,
        );
        if let Some(space) = Arc::into_inner(space) {
            space.into_drop(token);
        }
    }
}

pub(crate) fn link_addrspace_to_filetable(
    space: &Arc<AddrSpaceWrapper>,
    files: &Arc<LockedFdTbl>,
    token: &mut CleanLockToken,
) {
    if !space.has_dma_exposed(token) {
        return;
    }
    let mut leases = Vec::new();
    let mut overflow = false;
    {
        let mut guard = files.read(token.token());
        let (tbl, mut ftoken) = guard.token_split();
        tbl.for_each(|file_opt| {
            if overflow {
                return;
            }
            let Some(file) = file_opt else {
                return;
            };
            if !file
                .description
                .read(ftoken.token())
                .internal_flags
                .contains(InternalFlags::DMA_QUARANTINE)
            {
                return;
            }
            if leases.try_reserve(1).is_err() {
                overflow = true;
                return;
            }
            leases.push(FileDescLease::new(file.clone()));
        });
    }
    for lease in leases {
        track_dma_detach_desc(lease.description(), DmaTrackTarget::Space(space), token);
        lease.release(token);
    }
    if overflow {
        track_dma_pending(None, DmaTrackTarget::Space(space), token);
    }
}

impl FileDescription {
    /// Try closing a file, although at this point the description will be destroyed anyway, if
    /// doing so fails.
    pub fn try_close(self, token: &mut CleanLockToken) -> Result<()> {
        self.try_close_with_pending(None, token)
    }

    pub(crate) fn try_close_with_pending(
        mut self,
        dropping: Option<&mut PendingCloseAcks>,
        token: &mut CleanLockToken,
    ) -> Result<()> {
        let close_slot = core::mem::replace(&mut self.close_slot, UserTodoSlot::empty());
        let dma_quarantine = self.internal_flags.contains(InternalFlags::DMA_QUARANTINE);
        let target = match dropping {
            Some(acks) => DmaTrackTarget::Pending(acks),
            None => DmaTrackTarget::Current,
        };
        let scheme = match self.scheme_ref.upgrade() {
            Ok(scheme) => scheme,
            Err(err) => {
                if dma_quarantine {
                    track_dma_pending(None, target, token);
                }
                self._live.state = CloseState::SchemeGone;
                return Err(err);
            }
        };
        event::unregister_file(scheme.scheme_id(), self.number, token);

        match scheme {
            KernelSchemes::User(user) => {
                if !user.is_daemon_alive() {
                    if dma_quarantine {
                        track_dma_pending(None, target, token);
                    }
                    self._live.state = CloseState::SchemeGone;
                    return Ok(());
                }
                if dma_quarantine {
                    let pending = user.register_dma_close(self.number, true);
                    track_dma_pending(pending, target, token);
                }
                self._live.state = CloseState::Closed;
                user.close_with_slot(self.number, close_slot, token)
            }
            _ => {
                if dma_quarantine {
                    track_dma_pending(None, target, token);
                }
                self._live.state = CloseState::Closed;
                scheme.close(self.number, token)
            }
        }
    }
}

impl FileDescriptor {
    pub(crate) fn take_last(self) -> Option<FileDescription> {
        Arc::into_inner(self.description).map(RwLock::into_inner)
    }

    pub(crate) fn into_last_or_lease(self) -> core::result::Result<FileDescription, FileDescLease> {
        match Arc::try_unwrap(self.description) {
            Ok(locked) => Ok(locked.into_inner()),
            Err(description) => Err(FileDescLease::from_description(description)),
        }
    }

    pub(crate) fn detach_and_take_last(
        self,
        token: &mut CleanLockToken,
    ) -> Result<Option<FileDescription>> {
        {
            let (scheme_ref, number, internal_flags) = {
                let desc = self.description.read(token.token());
                (desc.scheme_ref.clone(), desc.number, desc.internal_flags)
            };
            let detach_slot = match scheme_ref {
                KernelSchemeRef::User(ref weak) => UserTodoSlot::from_committed(Weak::clone(weak)),
                _ => UserTodoSlot::empty(),
            };
            if internal_flags.contains(InternalFlags::DMA_QUARANTINE)
                && Arc::strong_count(&self.description) > 1
            {
                track_dma_detach(
                    &scheme_ref,
                    number,
                    internal_flags,
                    DmaTrackTarget::Current,
                    token,
                );
            }
            if let Ok(scheme) = scheme_ref.upgrade()
                && internal_flags.contains(InternalFlags::NOTIFY_ON_NEXT_DETACH)
            {
                match scheme {
                    KernelSchemes::User(user) => {
                        user.detach_with_slot(number, detach_slot, token)?;
                    }
                    _ => scheme.detach(number, token)?,
                }
            }
        }

        Ok(self.take_last())
    }

    pub fn close(self, token: &mut CleanLockToken) -> Result<()> {
        close_item(
            CloseItem::Descriptor {
                file: self,
                detach: true,
            },
            token,
        )
    }

    pub fn close_in_flight(self, token: &mut CleanLockToken) {
        let _ = close_item(
            CloseItem::Descriptor {
                file: self,
                detach: false,
            },
            token,
        );
    }
}

#[derive(Debug)]
#[must_use = "FileDescLease must be released with a lock token"]
pub struct FileDescLease {
    file: Option<FileDescriptor>,
}

impl FileDescLease {
    pub fn new(file: FileDescriptor) -> Self {
        Self { file: Some(file) }
    }

    pub fn from_description(description: Arc<LockedFileDescription>) -> Self {
        Self::new(FileDescriptor { description })
    }

    pub fn description(&self) -> &Arc<LockedFileDescription> {
        &self
            .file
            .as_ref()
            .expect("FileDescLease accessed after release")
            .description
    }

    pub fn with_lease<R>(
        file: FileDescriptor,
        token: &mut CleanLockToken,
        f: impl FnOnce(&Arc<LockedFileDescription>, &mut CleanLockToken) -> R,
    ) -> R {
        let lease = Self::new(file);
        let res = f(lease.description(), token);
        lease.release(token);
        res
    }

    pub fn release(mut self, token: &mut CleanLockToken) {
        if let Some(file) = self.file.take() {
            file.close_in_flight(token);
        }
    }
}

impl Drop for FileDescLease {
    fn drop(&mut self) {
        if self.file.is_some() {
            #[cfg(feature = "drop_panic")]
            {
                panic!("FileDescLease dropped without release");
            }
        }
    }
}

#[derive(Debug)]
#[must_use = "ConsumedFile must be finished with a lock token"]
pub enum ConsumedFile {
    Last(FileDescription),
    Lease(FileDescLease),
}

impl ConsumedFile {
    pub fn finish(self, token: &mut CleanLockToken) {
        match self {
            Self::Last(desc) => {
                let _ = desc.try_close(token);
            }
            Self::Lease(lease) => lease.release(token),
        }
    }
}

#[derive(Debug)]
#[must_use = "FdTblLease must be released with a lock token"]
pub struct FdTblLease {
    table: Option<Arc<LockedFdTbl>>,
}

impl FdTblLease {
    pub fn from_arc(table: Arc<LockedFdTbl>) -> Self {
        Self { table: Some(table) }
    }

    pub fn with_weak<R>(
        weak: &Weak<LockedFdTbl>,
        token: &mut CleanLockToken,
        f: impl FnOnce(&LockedFdTbl, &mut CleanLockToken) -> Result<R>,
    ) -> Result<R> {
        let table = weak.upgrade().ok_or(Error::new(EOWNERDEAD))?;
        let lease = Self::from_arc(table);
        let res = if lease.as_table().owners() == 0 {
            Err(Error::new(EOWNERDEAD))
        } else {
            f(lease.as_table(), token)
        };
        lease.release(token);
        res
    }

    fn as_table(&self) -> &LockedFdTbl {
        self.table
            .as_ref()
            .expect("FdTblLease accessed after release")
    }

    pub fn release(mut self, token: &mut CleanLockToken) {
        if let Some(table) = self.table.take()
            && let Some(locked) = Arc::into_inner(table)
        {
            assert!(
                locked.owners() == 0,
                "FdTblLease ended last with live owners"
            );
            let _ = close_item(
                CloseItem::Filetable {
                    table: locked.into_inner(),
                    detach: false,
                },
                token,
            );
        }
    }
}

impl Drop for FdTblLease {
    fn drop(&mut self) {
        if self.table.is_some() {
            let prev = FILE_TABLE_LEASES_DROPPED_UNRELEASED.fetch_add(1, Ordering::Relaxed);
            assert!(prev < usize::MAX);
            if !UNRELEASED_FDTBL_LEASE_LOGGED.swap(true, Ordering::Relaxed) {
                warn!("file_table_leases_dropped_unreleased");
            }
            #[cfg(feature = "drop_panic")]
            {
                panic!("FdTblLease dropped without release");
            }
        }
    }
}

fn drain_one_close_item(item: CloseItem, token: &mut CleanLockToken) -> (Result<()>, usize) {
    match item {
        CloseItem::Descriptor { file, detach } => {
            let desc = if detach {
                match file.detach_and_take_last(token) {
                    Ok(desc) => desc,
                    Err(err) => return (Err(err), 0),
                }
            } else {
                file.take_last()
            };
            if let Some(desc) = desc {
                let res = desc.try_close(token);
                (res, 1)
            } else {
                (Ok(()), 0)
            }
        }
        CloseItem::Filetable { mut table, detach } => {
            let mut destructions = 0usize;
            table.drain_with(|file| {
                let desc = if detach {
                    let Ok(Some(desc)) = file.detach_and_take_last(token) else {
                        return;
                    };
                    desc
                } else {
                    release_user_detach_slot(&file.description, &mut token.token().downgrade());
                    let Some(desc) = file.take_last() else {
                        return;
                    };
                    desc
                };
                destructions += 1;
                let _ = desc.try_close(token);
            });
            (Ok(()), destructions)
        }
    }
}

fn assert_close_invariants(
    steps: usize,
    destructions: usize,
    initial_items: usize,
    live_at_entry: usize,
    created_at_entry: usize,
) {
    let created_delta = created_file_descriptions()
        .checked_sub(created_at_entry)
        .expect("close invariant violated: created description counter regressed");
    let reachable_descriptions = live_at_entry
        .checked_add(created_delta)
        .expect("close invariant violated: description count arithmetic overflow");
    assert!(destructions <= reachable_descriptions);
    let reachable_steps = destructions
        .checked_mul(MAX_CLOSE_FANOUT)
        .and_then(|v| v.checked_add(initial_items))
        .and_then(|v| v.checked_add(1))
        .expect("close invariant violated: step count arithmetic overflow");
    assert!(steps <= reachable_steps);
}

fn drain_deferred_closes(
    current_lock: &Arc<ContextLock>,
    mut steps: usize,
    mut destructions: usize,
    initial_items: usize,
    live_at_entry: usize,
    created_at_entry: usize,
    token: &mut CleanLockToken,
) {
    loop {
        let next = {
            let mut guard = current_lock.write(token.token());
            assert!(guard.draining_closes);
            match guard.deferred_closes.pop_front() {
                Some(item) => item,
                None => {
                    guard.draining_closes = false;
                    assert!(guard.deferred_closes.is_empty());
                    break;
                }
            }
        };
        let (_, item_destructions) = drain_one_close_item(next, token);
        steps = steps
            .checked_add(1)
            .expect("close invariant violated: step counter overflow");
        destructions = destructions
            .checked_add(item_destructions)
            .expect("close invariant violated: destruction counter overflow");
        assert_close_invariants(
            steps,
            destructions,
            initial_items,
            live_at_entry,
            created_at_entry,
        );
    }
}

pub fn close_item(item: CloseItem, token: &mut CleanLockToken) -> Result<()> {
    let current_lock = Arc::clone(&*context::current());
    {
        let mut guard = current_lock.write(token.token());
        if guard.draining_closes {
            guard.deferred_closes.push_back(item);
            return Ok(());
        }
        guard.draining_closes = true;
    }
    let created_at_entry = created_file_descriptions();
    let live_at_entry = live_file_descriptions();
    let (res, first_destructions) = drain_one_close_item(item, token);
    assert_close_invariants(1, first_destructions, 1, live_at_entry, created_at_entry);
    drain_deferred_closes(
        &current_lock,
        1,
        first_destructions,
        1,
        live_at_entry,
        created_at_entry,
        token,
    );
    res
}

pub fn close_items<I: IntoIterator<Item = CloseItem>>(items: I, token: &mut CleanLockToken) {
    let current_lock = Arc::clone(&*context::current());
    let initial_items = {
        let mut guard = current_lock.write(token.token());
        if guard.draining_closes {
            let before = guard.deferred_closes.len();
            guard.deferred_closes.extend(items);
            let added = guard.deferred_closes.len() - before;
            assert!(added <= MAX_CLOSE_FANOUT);
            return;
        }
        guard.draining_closes = true;
        guard.deferred_closes.extend(items);
        guard.deferred_closes.len()
    };
    let created_at_entry = created_file_descriptions();
    let live_at_entry = live_file_descriptions();
    drain_deferred_closes(
        &current_lock,
        0,
        0,
        initial_items,
        live_at_entry,
        created_at_entry,
        token,
    );
}
