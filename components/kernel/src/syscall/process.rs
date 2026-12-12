use alloc::sync::Arc;
use core::{mem, num::NonZeroUsize};

use rmm::Arch;
use syscall::data::GlobalSchemes;

use crate::{
    context::{
        context::SyscallFrame,
        file::{
            link_addrspace_to_filetable, FileDescription, FileDescriptor, InternalFlags,
            KernelSchemeRef,
        },
        memory::{AddrSpace, Grant, PageSpan, UnmapVec},
        ContextRef,
    },
    event,
    sync::{CleanLockToken, RwLock},
    syscall::flag::{EventFlags, O_CREAT, O_RDWR},
};

use crate::{
    context::{
        self,
        context::{FdTbl, LockedFdTbl},
    },
    memory::{Page, VirtualAddress, PAGE_SIZE},
    scheme::{
        FileHandle, KernelScheme, SchemeExt, SchemeList, ALL_KERNEL_SCHEMES, KERNEL_SCHEMES_COUNT,
    },
    startup::Bootstrap,
    syscall::{error::*, flag::MapFlags},
    CurrentRmmArch,
};

use super::usercopy::UserSliceWo;

/// Exit current context
///
/// SAFETY: Returns Never type, all things that implement `Drop` must be dropped manually before calling this to prevent memory leak.
///
pub fn exit_this_context(excp: Option<syscall::Exception>, token: &mut CleanLockToken) -> ! {
    let context_lock = Arc::clone(&*context::current());
    exit_context(excp, token, context_lock);
    context::switch(token);
    unreachable!();
}

fn exit_context(
    excp: Option<syscall::Exception>,
    token: &mut CleanLockToken,
    context_lock: Arc<RwLock<crate::sync::L4, context::Context>>,
) {
    assert!(context::is_current(&context_lock));
    let (old_files, exiting_space, exit_pid, exit_debug_id) = {
        let mut context = context_lock.write(token.token());
        let exit_pid = context.pid;
        let exit_debug_id = context.debug_id;
        context.files_closed = true;
        let (context, token) = context.token_split();
        let old_files = mem::replace(&mut context.files, Arc::new(LockedFdTbl::ownerless()));
        context.exiting_addr_space = context.set_addr_space(None, token);
        let exiting_space = context.exiting_addr_space.clone();
        drop(mem::replace(&mut context.syscall_head, SyscallFrame::Dummy));
        drop(mem::replace(&mut context.syscall_tail, SyscallFrame::Dummy));
        (old_files, exiting_space, exit_pid, exit_debug_id)
    };
    let was_oom_victim = crate::memory::is_oom_victim_pid(exit_pid);
    assert!(
        old_files.owners() >= 1,
        "exiting context filetable had no owner"
    );
    if let Some(ref space) = exiting_space {
        link_addrspace_to_filetable(space, &old_files, token);
    }
    drop(exiting_space);
    let mut close_files = old_files.release_owner(token).unwrap_or_else(FdTbl::new);

    // Files must be closed while context is valid so that messages can be passed
    close_files.force_close_all(token);
    let old_addrspace = context_lock.write(token.token()).exiting_addr_space.take();
    if let Some(addrspace) = old_addrspace.and_then(Arc::into_inner) {
        addrspace.into_drop(token);
    }
    // TODO: Should status == Status::HardBlocked be handled differently?
    let owner = {
        let mut guard = context_lock.write(token.token());
        assert!(guard.deferred_closes.is_empty());
        assert!(!guard.draining_closes);
        guard.status = context::Status::Dead { excp };

        guard.owner_proc_id
    };
    if let Some(owner) = owner {
        event::trigger(
            GlobalSchemes::Proc.scheme_id(),
            owner.get(),
            EventFlags::EVENT_READ,
            token,
        );
    }
    {
        let context_ref = ContextRef(context_lock);
        if !context::contexts_mut(token.downgrade()).remove(&context_ref) {
            #[cfg(feature = "drop_panic")]
            {
                panic!("This context is not in the cpu")
            }
        }
        drop(context_ref);
    }
    if was_oom_victim {
        info!(
            "OUT OF MEMORY: PID {} context {} exited",
            exit_pid, exit_debug_id
        );
        crate::memory::clear_oom_victim_if_gone(exit_pid, token);
    }
    drop(close_files);
}

pub fn mprotect(
    address: usize,
    size: usize,
    flags: MapFlags,
    token: &mut CleanLockToken,
) -> Result<()> {
    // println!("mprotect {:#X}, {}, {:#X}", address, size, flags);

    let span = PageSpan::validate_nonempty(VirtualAddress::new(address), size)
        .ok_or(Error::new(EINVAL))?;

    AddrSpace::current()?.mprotect(span, flags, token)
}

pub fn madvise(
    address: usize,
    size: usize,
    flags: usize,
    token: &mut CleanLockToken,
) -> Result<()> {
    if flags != 0 || !address.is_multiple_of(PAGE_SIZE) {
        return Err(Error::new(EINVAL));
    }
    if size == 0 {
        return Ok(());
    }
    let aligned_size = size
        .checked_add(PAGE_SIZE - 1)
        .map(|n| n & !(PAGE_SIZE - 1))
        .ok_or(Error::new(EINVAL))?;
    let span = PageSpan::validate_nonempty(VirtualAddress::new(address), aligned_size)
        .ok_or(Error::new(EINVAL))?;

    AddrSpace::current()?.discard_pages(span, token)
}

const KERNEL_METADATA_BASE: usize = crate::USER_END_OFFSET - syscall::KERNEL_METADATA_SIZE;
const KERNEL_METADATA_PAGE_COUNT: usize = syscall::KERNEL_METADATA_SIZE / PAGE_SIZE + {
    if syscall::KERNEL_METADATA_SIZE.is_multiple_of(PAGE_SIZE) {
        0
    } else {
        1
    }
};

pub unsafe fn usermode_bootstrap(bootstrap: &Bootstrap, token: &mut CleanLockToken) {
    assert_ne!(bootstrap.page_count, 0);

    {
        let addr_space =
            AddrSpace::current().expect("expected bootstrap context to have an address space");

        let base = Page::containing_address(VirtualAddress::new(PAGE_SIZE));
        let flags = MapFlags::MAP_FIXED_NOREPLACE
            | MapFlags::PROT_EXEC
            | MapFlags::PROT_READ
            | MapFlags::PROT_WRITE;

        let page_count =
            NonZeroUsize::new(bootstrap.page_count).expect("bootstrap contained no pages!");

        let _base_page = {
            let mut lock_token = token.token();
            let mut addr_space_lock = addr_space.acquire_write(lock_token.downgrade());
            let mut notify_files = UnmapVec::new();
            let page = addr_space_lock
                .mmap(
                    &addr_space,
                    Some(base),
                    page_count,
                    flags,
                    &mut notify_files,
                    |page, flags, mapper, flusher| {
                        let shared = false;
                        Ok(Grant::zeroed(
                            PageSpan::new(page, bootstrap.page_count),
                            flags,
                            mapper,
                            flusher,
                            shared,
                        )?)
                    },
                )
                .expect("Failed to allocate bootstrap pages");
            assert!(notify_files.is_empty());
            page
        };

        // Insert kernel schemes root capabilities.
        let mut kernel_schemes_infos =
            [syscall::data::KernelSchemeInfo::default(); KERNEL_SCHEMES_COUNT];
        assert_eq!(kernel_schemes_infos.len(), ALL_KERNEL_SCHEMES.len());
        for (i, scheme) in ALL_KERNEL_SCHEMES.iter().enumerate() {
            if let Some(inner) = kernel_schemes_infos.get_mut(i) {
                inner.scheme_id = scheme.scheme_id().get() as u8;
                inner.fd = {
                    let cap_fd = match scheme.as_scheme().scheme_root(token) {
                        Ok(fd) => fd,
                        Err(_) => usize::MAX,
                    };
                    insert_fd(KernelSchemeRef::Global(*scheme), cap_fd, token)
                };
            }
        }
        // Insert a scheme creation capability for the usermode bootstrap.
        let scheme_creation_cap = {
            // First, get the scheme root to initialize the schemelist.
            let cap_fd = match &SchemeList.scheme_root(token) {
                Ok(fd) => *fd,
                Err(_) => usize::MAX,
            };
            // Second, retrieve the scheme ID.
            insert_fd(KernelSchemeRef::SchemeMgr, cap_fd, token)
        };

        let mut lock_token = token.token();
        let mut notify_files = UnmapVec::new();
        let kernel_schemes_info_page = addr_space
            .acquire_write(lock_token.downgrade())
            .mmap(
                &addr_space,
                Some(Page::containing_address(VirtualAddress::new(
                    KERNEL_METADATA_BASE,
                ))),
                NonZeroUsize::new(KERNEL_METADATA_PAGE_COUNT).unwrap(),
                MapFlags::MAP_FIXED_NOREPLACE | MapFlags::PROT_READ | MapFlags::PROT_WRITE,
                &mut notify_files,
                |page, flags, mapper, flusher| {
                    let shared = false;
                    Ok(Grant::zeroed(
                        PageSpan::new(page, KERNEL_METADATA_PAGE_COUNT),
                        flags,
                        mapper,
                        flusher,
                        shared,
                    )?)
                },
            )
            .expect("Failed to allocate kernel scheme info page");
        assert!(notify_files.is_empty());

        let mut cursor = kernel_schemes_info_page.start_address().data();
        const HEADER_SIZE: usize = size_of::<usize>();
        UserSliceWo::new(cursor, HEADER_SIZE)
            .expect("failed to create kernel schemes header user slice")
            .copy_common_bytes_from_slice(&KERNEL_SCHEMES_COUNT.to_ne_bytes())
            .expect("failed to copy kernel schemes count");
        cursor += HEADER_SIZE;
        let info_bytes = unsafe {
            core::slice::from_raw_parts(
                kernel_schemes_infos.as_ptr() as *const u8,
                KERNEL_SCHEMES_COUNT * size_of::<syscall::data::KernelSchemeInfo>(),
            )
        };
        UserSliceWo::new(
            cursor,
            KERNEL_SCHEMES_COUNT * size_of::<syscall::data::KernelSchemeInfo>(),
        )
        .expect("failed to create kernel schemes info user slice")
        .copy_common_bytes_from_slice(info_bytes)
        .expect("failed to copy kernel schemes info");
        cursor += KERNEL_SCHEMES_COUNT * size_of::<syscall::data::KernelSchemeInfo>();
        UserSliceWo::new(cursor, size_of::<usize>())
            .expect("failed to create scheme creation cap user slice")
            .copy_common_bytes_from_slice(&scheme_creation_cap.to_ne_bytes())
            .expect("failed to copy scheme creation cap");

        mprotect(
            KERNEL_METADATA_BASE,
            KERNEL_METADATA_PAGE_COUNT * PAGE_SIZE,
            MapFlags::PROT_READ,
            token,
        )
        .expect("failed to mprotect kernel schemes info page");
    }

    let bootstrap_slice = unsafe { bootstrap_mem(bootstrap) };
    UserSliceWo::new(PAGE_SIZE, bootstrap.page_count * PAGE_SIZE)
        .expect("failed to create bootstrap user slice")
        .copy_from_slice(bootstrap_slice)
        .expect("failed to copy memory to bootstrap");

    let bootstrap_entry = u64::from_le_bytes(bootstrap_slice[0x1a..0x22].try_into().unwrap());
    debug!("Bootstrap entry point: {:X}", bootstrap_entry);
    assert_ne!(bootstrap_entry, 0);

    // Start in a minimal environment without any stack.

    let ctx = context::current();
    let mut lock = ctx.write(token.token());
    let regs = &mut lock
        .regs_mut()
        .expect("bootstrap needs registers to be available");
    {
        regs.init();
        regs.set_instr_pointer(bootstrap_entry.try_into().unwrap());
    }
}

unsafe fn bootstrap_mem(bootstrap: &crate::startup::Bootstrap) -> &'static [u8] {
    unsafe {
        core::slice::from_raw_parts(
            CurrentRmmArch::phys_to_virt(bootstrap.base.base()).data() as *const u8,
            bootstrap.page_count * PAGE_SIZE,
        )
    }
}

fn insert_fd(scheme_ref: KernelSchemeRef, number: usize, token: &mut CleanLockToken) -> usize {
    let current_lock = context::current();
    let mut current = current_lock.read(token.token());
    let (context, mut token) = current.token_split();
    context
        .files
        .write(token.token())
        .resize(0, 64)
        .expect("failed to resize lower fdtbl");
    context
        .files
        .write(token.token())
        .resize(syscall::flag::UPPER_FDTBL_TAG, 64)
        .expect("failed to resize upper fdtbl");
    let id = scheme_ref.upgrade().unwrap().scheme_id(); // TODO: clean up
    context
        .insert_file(
            FileHandle::from(syscall::flag::UPPER_FDTBL_TAG | id.get()),
            FileDescriptor {
                description: Arc::new(RwLock::new(FileDescription::new(
                    0,
                    scheme_ref,
                    number,
                    (O_CREAT | O_RDWR) as u32,
                    InternalFlags::empty(),
                ))),
            },
            &mut token,
        )
        .expect("failed to insert fd to current context")
        .get()
}
