//! Relibc Threads, or RLCT.

use core::{
    cell::UnsafeCell,
    ptr,
    sync::atomic::{AtomicBool, AtomicPtr, AtomicUsize, Ordering},
};

use alloc::collections::BTreeMap;
#[cfg(target_os = "redox")]
use redox_rt::{
    RtTcb,
    arch::{STACK_SIZE, STACK_TOP},
};

use crate::{
    error::Errno,
    header::{errno::*, pthread as header, sched::sched_param, sys_mman},
    ld_so::tcb::Tcb,
    platform::{
        Pal, Sys,
        types::{c_int, c_void, clockid_t, pthread_t},
    },
};

use crate::sync::{Mutex, waitval::Waitval};

/// Called only by the main thread, as part of relibc_start.
pub unsafe fn init() {
    //TODO: what is the best way to get these values?
    #[cfg(target_os = "redox")]
    let (stack_base, stack_size, stack_guard_size, stack_mapping_base, stack_mapping_size) = {
        let base = crate::platform::get_auxv_saved(redox_rt::auxv_defs::AT_REDOX_STACK_BASE)
            .filter(|&addr| addr != 0)
            .unwrap_or(STACK_TOP - STACK_SIZE);
        let guard =
            crate::platform::get_auxv_saved(redox_rt::auxv_defs::AT_REDOX_STACK_GUARD).unwrap_or(0);
        let mapping_base = base
            .checked_sub(guard)
            .expect("stack guard underflows stack base");
        let mapping_size = STACK_SIZE
            .checked_add(guard)
            .expect("stack mapping size overflow");
        (
            base as *mut c_void,
            STACK_SIZE,
            guard,
            mapping_base as *mut c_void,
            mapping_size,
        )
    };
    #[cfg(target_os = "linux")]
    let (stack_base, stack_size, stack_guard_size, stack_mapping_base, stack_mapping_size) =
        (ptr::null_mut(), 0, 0, ptr::null_mut(), 0);

    let thread = Pthread {
        waitval: Waitval::new(),
        has_enabled_cancelation: AtomicBool::new(true),
        has_queued_cancelation: AtomicBool::new(false),
        has_async_cancelation: AtomicBool::new(false),
        flags: PthreadFlags::empty().bits().into(),

        //index: FIRST_THREAD_IDX,

        // TODO: set these values on Linux as well
        stack_base,
        stack_size,
        stack_guard_size,
        stack_mapping_base,
        stack_mapping_size,

        tcb_selfref: UnsafeCell::new(core::ptr::null_mut()),

        os_tid: UnsafeCell::new(Sys::current_os_tid()),
    };

    let current_tcb = unsafe { Tcb::current() }.expect("no TCB present for main thread");
    current_tcb.pthread = thread;
    unsafe {
        current_tcb.pthread.tcb_selfref.get().write(current_tcb);
    }
    MAIN_THREAD_TCB.store(current_tcb, Ordering::Release);
}

//static NEXT_INDEX: AtomicU32 = AtomicU32::new(FIRST_THREAD_IDX + 1);
//const FIRST_THREAD_IDX: usize = 1;

pub(crate) struct ForkTidGuard<'a>(
    crate::sync::MutexGuard<'a, BTreeMap<OsTid, ForceSendSync<*mut Tcb>>>,
);

pub(crate) fn lock_for_fork() -> ForkTidGuard<'static> {
    ForkTidGuard(OS_TID_TO_PTHREAD.lock())
}

pub(crate) unsafe fn reset_after_fork(mut guard: ForkTidGuard<'static>) {
    let current_tcb = unsafe { Tcb::current() }.expect("no TCB present after fork");
    let old_map = core::mem::take(&mut *guard.0);
    assert!(guard.0.is_empty());
    let prev_main = MAIN_THREAD_TCB.swap(current_tcb, Ordering::AcqRel);
    assert_eq!(
        MAIN_THREAD_TCB.load(Ordering::Acquire),
        current_tcb as *mut Tcb
    );
    drop(guard);

    let current_tid = Sys::current_os_tid();
    unsafe { current_tcb.pthread.os_tid.get().write(current_tid) };
    #[cfg(target_os = "redox")]
    assert_eq!(
        current_tid.thread_fd,
        RtTcb::current().thread_fd().as_raw_fd()
    );

    #[cfg(target_os = "redox")]
    {
        if !prev_main.is_null() && !core::ptr::eq(prev_main, current_tcb) {
            let thr_fd = unsafe { (&*prev_main).os_specific.thr_fd.get().replace(None) };
            drop(thr_fd);
        }
        for tcb in old_map.into_values() {
            if !core::ptr::eq(tcb.0, current_tcb) {
                let thr_fd = unsafe { (&*tcb.0).os_specific.thr_fd.get().replace(None) };
                drop(thr_fd);
            }
        }
    }
}

pub unsafe fn terminate_from_main_thread() {
    for tcb in OS_TID_TO_PTHREAD.lock().values() {
        let _ = unsafe { cancel(&(*tcb.0).pthread) };
    }
}

bitflags::bitflags! {
    pub struct PthreadFlags: usize {
        const DETACHED = 1;
    }
}

#[derive(Debug)]
pub struct Pthread {
    pub(crate) waitval: Waitval<Retval>,
    pub(crate) has_queued_cancelation: AtomicBool,
    pub(crate) has_enabled_cancelation: AtomicBool,
    pub(crate) has_async_cancelation: AtomicBool,
    pub(crate) flags: AtomicUsize,

    pub(crate) stack_base: *mut c_void,
    pub(crate) stack_size: usize,
    pub(crate) stack_guard_size: usize,
    pub(crate) stack_mapping_base: *mut c_void,
    pub(crate) stack_mapping_size: usize,

    pub(crate) tcb_selfref: UnsafeCell<*mut Tcb>,

    pub os_tid: UnsafeCell<OsTid>,
}

#[derive(Clone, Copy, Debug, Default, Ord, Eq, PartialOrd, PartialEq)]
pub struct OsTid {
    #[cfg(target_os = "redox")]
    pub thread_fd: usize,
    #[cfg(target_os = "linux")]
    pub thread_id: usize,
}

unsafe impl Send for Pthread {}
unsafe impl Sync for Pthread {}

#[derive(Clone, Copy, Debug)]
pub struct Retval(pub *mut c_void);

struct MmapGuard {
    page_start: *mut c_void,
    mmap_size: usize,
}
impl Drop for MmapGuard {
    fn drop(&mut self) {
        unsafe {
            let _ = Sys::munmap(self.page_start, self.mmap_size);
        }
    }
}

pub(crate) unsafe fn create(
    attrs: Option<&header::RlctAttr>,
    start_routine: extern "C" fn(arg: *mut c_void) -> *mut c_void,
    arg: *mut c_void,
) -> Result<pthread_t, Errno> {
    let attrs = attrs.cloned().unwrap_or_default();

    #[cfg(not(target_os = "redox"))]
    let current_sigmask = 0_u64;
    #[cfg(target_os = "redox")]
    let current_sigmask =
        redox_rt::signal::get_sigmask().expect("failed to obtain sigprocmask for caller");

    // Create a locked mutex, unlocked by the thread after it has started.
    let synchronization_mutex = unsafe { Mutex::locked((current_sigmask, OsTid::default())) };
    let synchronization_mutex = &synchronization_mutex;

    let page_size = Sys::getpagesize();
    assert!(page_size > 0 && page_size.is_power_of_two());
    let stack_size = attrs
        .stacksize
        .checked_next_multiple_of(page_size)
        .ok_or(Errno(EAGAIN))?;

    let (stack_base, stack_guard_size, stack_mapping_base, stack_mapping_size, stack_raii) =
        if attrs.stack != 0 {
            let base = attrs.stack as *mut c_void;
            (base, 0, base, stack_size, None)
        } else {
            let guard_size = if attrs.guardsize == 0 {
                0
            } else {
                attrs
                    .guardsize
                    .checked_next_multiple_of(page_size)
                    .ok_or(Errno(EAGAIN))?
            };
            let mapping_size = guard_size.checked_add(stack_size).ok_or(Errno(EAGAIN))?;
            let mapping_base = unsafe {
                sys_mman::mmap(
                    core::ptr::null_mut(),
                    mapping_size,
                    sys_mman::PROT_READ | sys_mman::PROT_WRITE,
                    sys_mman::MAP_PRIVATE | sys_mman::MAP_ANONYMOUS,
                    -1,
                    0,
                )
            };
            if mapping_base as isize == -1 {
                return Err(Errno(EAGAIN));
            }
            let raii = MmapGuard {
                page_start: mapping_base,
                mmap_size: mapping_size,
            };
            if guard_size > 0
                && unsafe { sys_mman::mprotect(mapping_base, guard_size, sys_mman::PROT_NONE) } != 0
            {
                return Err(Errno(EAGAIN));
            }
            let usable_base = unsafe { mapping_base.byte_add(guard_size) };
            assert_eq!(mapping_base as usize + guard_size, usable_base as usize);
            assert_eq!(guard_size + stack_size, mapping_size);
            (
                usable_base,
                guard_size,
                mapping_base,
                mapping_size,
                Some(raii),
            )
        };

    let mut flags = PthreadFlags::empty();
    match i32::from(attrs.detachstate) {
        header::PTHREAD_CREATE_DETACHED => flags |= PthreadFlags::DETACHED,
        header::PTHREAD_CREATE_JOINABLE => (),

        other => unreachable!("unknown detachstate {}", other),
    }

    let current_tcb = unsafe { Tcb::current() }.expect("no TCB!");
    let new_tcb = unsafe { Tcb::new(current_tcb.tls_len) }.map_err(|_| Errno(ENOMEM))?;
    let (tcb_base, tcb_map_size) = new_tcb.mapping_layout();
    let tcb_raii = MmapGuard {
        page_start: tcb_base.cast(),
        mmap_size: tcb_map_size,
    };
    new_tcb.pthread.flags = flags.bits().into();
    new_tcb.pthread.stack_base = stack_base;
    new_tcb.pthread.stack_size = stack_size;
    new_tcb.pthread.stack_guard_size = stack_guard_size;
    new_tcb.pthread.stack_mapping_base = stack_mapping_base;
    new_tcb.pthread.stack_mapping_size = stack_mapping_size;

    new_tcb.masters_table = current_tcb.masters_table;
    new_tcb.linker_ptr = current_tcb.linker_ptr;

    let stack_end = unsafe { stack_base.add(stack_size) };
    let mut stack = stack_end.cast::<usize>();
    {
        let mut push = |value: usize| {
            stack = unsafe { stack.sub(1) };
            unsafe { stack.write(value) };
        };

        if cfg!(target_arch = "aarch64") {
            // Aarch64 requires the stack to be 16 byte aligned after
            // the call instruction, unlike x86 which requires it to be
            // aligned before the call instruction. As such push an
            // extra word on the stack to align the stack to 16 bytes.
            push(0);
        }
        push(0);
        push(0);
        push(ptr::from_ref(synchronization_mutex) as usize);
        push(ptr::from_mut(new_tcb) as usize);

        push(arg as usize);
        push(start_routine as usize);

        push(new_thread_shim as *const () as usize);
    }

    let Ok(os_tid) = (unsafe { Sys::rlct_clone(stack, &mut new_tcb.os_specific) }) else {
        #[cfg(target_os = "redox")]
        assert!(unsafe { (*new_tcb.os_specific.thr_fd.get()).is_none() });
        return Err(Errno(EAGAIN));
    };
    core::mem::forget(tcb_raii);
    if let Some(stack_raii) = stack_raii {
        core::mem::forget(stack_raii);
    }

    let sync_state = synchronization_mutex.lock();
    assert_eq!(sync_state.1, os_tid);
    drop(sync_state);

    Ok(&raw const new_tcb.pthread as *mut _)
}

/// A shim to wrap thread entry points in logic to set up TLS, for example
unsafe extern "C" fn new_thread_shim(
    entry_point: unsafe extern "C" fn(*mut c_void) -> *mut c_void,
    arg: *mut c_void,
    tcb: *mut Tcb,
    synchronization_mutex: *const Mutex<(u64, OsTid)>,
) -> ! {
    let tcb = unsafe { tcb.as_mut() }.expect("non-null TLS is required");

    #[cfg(not(target_os = "redox"))]
    {
        unsafe { tcb.activate() };
    }
    #[cfg(target_os = "redox")]
    {
        // `thr_fd` in `tcb` is set by [`Sys::rlct_clone`] *before* jumping to
        // the entry point of the new thread.
        unsafe {
            tcb.activate(None);
        }
        redox_rt::signal::setup_sighandler_thread(&tcb.os_specific);
    }

    #[cfg(target_os = "redox")]
    let procmask = unsafe { (*(&*synchronization_mutex).as_ptr()).0 };

    unsafe { tcb.copy_masters() }.unwrap();

    let os_tid = Sys::current_os_tid();
    unsafe { tcb.pthread.os_tid.get().write(os_tid) };
    let prev = OS_TID_TO_PTHREAD
        .lock()
        .insert(os_tid, ForceSendSync(ptr::from_mut(tcb)));
    assert!(prev.is_none());
    unsafe { (*(&*synchronization_mutex).as_ptr()).1 = os_tid };

    unsafe { (&*synchronization_mutex).manual_unlock() };

    #[cfg(target_os = "redox")]
    {
        redox_rt::signal::set_sigmask(Some(procmask), None)
            .expect("failed to set procmask in child thread");
    }

    let retval = unsafe { entry_point(arg) };

    unsafe { exit_current_thread(Retval(retval)) }
}
pub unsafe fn join(thread: &Pthread) -> Result<Retval, Errno> {
    // We don't have to return EDEADLK, but unlike e.g. pthread_t lifetime checking, it's a
    // relatively easy check.
    if core::ptr::eq(
        thread,
        current_thread().expect("current thread not present"),
    ) {
        return Err(Errno(EDEADLK));
    }

    // Waitval starts locked, and is unlocked when the thread finishes.
    let retval = *thread.waitval.wait();

    // We have now awaited the thread and received its return value. POSIX states that the
    // pthread_t of this thread, will no longer be valid. In practice, we can thus deallocate the
    // thread state.

    unsafe { dealloc_thread(thread) };

    Ok(retval)
}

pub unsafe fn detach(thread: &Pthread) -> Result<(), Errno> {
    thread
        .flags
        .fetch_or(PthreadFlags::DETACHED.bits(), Ordering::AcqRel);
    Ok(())
}

pub fn current_thread() -> Option<&'static Pthread> {
    unsafe { Tcb::current().map(|p| &p.pthread) }
}

pub unsafe fn testcancel() {
    let this_thread = current_thread().expect("current thread not present");

    if this_thread.has_queued_cancelation.load(Ordering::Acquire)
        && this_thread.has_enabled_cancelation.load(Ordering::Acquire)
    {
        unsafe { cancel_current_thread() };
    }
}

pub unsafe fn exit_current_thread(retval: Retval) -> ! {
    // Run pthread_cleanup_push/pthread_cleanup_pop destructors.
    unsafe { header::run_destructor_stack() };

    unsafe { header::tls::run_all_destructors() };

    let this = current_thread().expect("failed to obtain current thread when exiting");
    let stack_mapping_base = this.stack_mapping_base;
    let stack_mapping_size = this.stack_mapping_size;

    // dealloc_thread() or waitval.post() might unmaps the tcb so extract the thread_fd now
    #[cfg(target_os = "redox")]
    let status_fd = {
        core::mem::forget(redox_rt::signal::tmp_disable_signals());
        let thread_fd = RtTcb::current().thread_fd();
        redox_rt::thread::open_thread_status_for_exit(thread_fd)
    };

    if this.flags.load(Ordering::Acquire) & PthreadFlags::DETACHED.bits() != 0 {
        // When detached, the thread state no longer makes any sense, and can immediately be
        // deallocated.
        unsafe { dealloc_thread(this) };
    } else {
        // When joinable, the return value should be made available to other threads.
        unsafe { this.waitval.post(retval) };
    }

    #[cfg(target_os = "redox")]
    unsafe {
        redox_rt::thread::exit_this_thread_inner(
            stack_mapping_base.cast(),
            stack_mapping_size,
            status_fd,
        )
    }
    unsafe { Sys::exit_thread(stack_mapping_base.cast(), stack_mapping_size) }
}

unsafe fn dealloc_thread(thread: &Pthread) {
    // TODO: How should this be handled on Linux?
    let tcb = unsafe { thread.tcb_selfref.get().read() };
    {
        let mut map = OS_TID_TO_PTHREAD.lock();
        unsafe {
            map.remove(&thread.os_tid.get().read());
        }
        let _ = MAIN_THREAD_TCB.compare_exchange(
            tcb,
            ptr::null_mut(),
            Ordering::AcqRel,
            Ordering::Acquire,
        );
    }
    #[cfg(target_os = "redox")]
    unsafe {
        if !tcb.is_null() {
            let thr_fd = (&*tcb).os_specific.thr_fd.get().replace(None);
            drop(thr_fd);
            const MAX_FUNMAP_EINTR_RETRIES: usize = 64;
            let mut finished = false;
            for _ in 0..MAX_FUNMAP_EINTR_RETRIES {
                match syscall::funmap(tcb as usize, syscall::PAGE_SIZE) {
                    Ok(_) => {
                        finished = true;
                        break;
                    }
                    // might be not guarded by tmp_disable_signals()
                    Err(syscall::Error { errno: EINTR }) => continue,
                    Err(e) => {
                        log::warn!("Cannot dealloc_thread: {e:?}");
                        finished = true;
                        break;
                    }
                }
            }
            if !finished {
                log::warn!(
                    "Cannot dealloc_thread: funmap interrupted {MAX_FUNMAP_EINTR_RETRIES} times"
                );
            }
        }
    }
}
pub const SIGRT_RLCT_CANCEL: usize = 33;
pub const SIGRT_RLCT_TIMER: usize = 34;

unsafe extern "C" fn cancel_sighandler(_: c_int) {
    unsafe { cancel_current_thread() };
}
unsafe fn cancel_current_thread() {
    // Terminate the thread
    unsafe { exit_current_thread(Retval(header::PTHREAD_CANCELED)) };
}

pub unsafe fn cancel(thread: &Pthread) -> Result<(), Errno> {
    // TODO: What order should these atomic bools be accessed in?
    thread.has_queued_cancelation.store(true, Ordering::Release);

    if thread.has_enabled_cancelation.load(Ordering::Acquire)
        && thread.has_async_cancelation.load(Ordering::Acquire)
    {
        (unsafe { Sys::rlct_kill(thread.os_tid.get().read(), SIGRT_RLCT_CANCEL) })?;
    }

    Ok(())
}

pub fn set_sched_param(
    _thread: &Pthread,
    _policy: c_int,
    _param: &sched_param,
) -> Result<(), Errno> {
    // TODO
    Ok(())
}
pub fn set_sched_priority(_thread: &Pthread, _prio: c_int) -> Result<(), Errno> {
    // TODO
    Ok(())
}
pub fn set_cancel_state(state: c_int) -> Result<c_int, Errno> {
    let this_thread = current_thread().expect("current thread not present");

    let was_cancelable = match state {
        header::PTHREAD_CANCEL_ENABLE => {
            let old = this_thread
                .has_enabled_cancelation
                .swap(true, Ordering::Release);

            if this_thread.has_queued_cancelation.load(Ordering::Acquire) {
                unsafe {
                    cancel_current_thread();
                }
            }
            old
        }
        header::PTHREAD_CANCEL_DISABLE => this_thread
            .has_enabled_cancelation
            .swap(false, Ordering::Release),

        _ => return Err(Errno(EINVAL)),
    };

    Ok(match was_cancelable {
        true => header::PTHREAD_CANCEL_ENABLE,
        false => header::PTHREAD_CANCEL_DISABLE,
    })
}
pub fn set_cancel_type(ty: c_int) -> Result<c_int, Errno> {
    let this_thread = current_thread().expect("current thread not present");

    let new_async = match ty {
        header::PTHREAD_CANCEL_DEFERRED => false,
        header::PTHREAD_CANCEL_ASYNCHRONOUS => true,

        _ => return Err(Errno(EINVAL)),
    };

    let was_async = this_thread
        .has_async_cancelation
        .swap(new_async, Ordering::AcqRel);

    Ok(match was_async {
        true => header::PTHREAD_CANCEL_ASYNCHRONOUS,
        false => header::PTHREAD_CANCEL_DEFERRED,
    })
}
#[expect(unused_variables, reason = "function not yet fully implemented")]
pub fn get_cpu_clkid(thread: &Pthread) -> Result<clockid_t, Errno> {
    // TODO
    Err(Errno(ENOENT))
}
#[expect(unused_variables, reason = "function not yet fully implemented")]
pub fn get_sched_param(thread: &Pthread) -> Result<(clockid_t, sched_param), Errno> {
    // TODO should be possible to return sched_param
    Err(Errno(ENOSYS))
}

// TODO: Hash map?
// TODO: RwLock to improve perf?
static OS_TID_TO_PTHREAD: Mutex<BTreeMap<OsTid, ForceSendSync<*mut Tcb>>> =
    Mutex::new(BTreeMap::new());
static MAIN_THREAD_TCB: AtomicPtr<Tcb> = AtomicPtr::new(ptr::null_mut());

#[derive(Clone, Copy)]
struct ForceSendSync<T>(T);
unsafe impl<T> Send for ForceSendSync<T> {}
unsafe impl<T> Sync for ForceSendSync<T> {}

/*pub(crate) fn current_thread_index() -> u32 {
    current_thread().expect("current thread not present").index
}*/

#[derive(Clone, Copy, Default, Debug)]
pub enum Pshared {
    #[default]
    Private,

    Shared,
}
impl Pshared {
    pub const fn from_raw(raw: c_int) -> Option<Self> {
        Some(match raw {
            header::PTHREAD_PROCESS_PRIVATE => Self::Private,
            header::PTHREAD_PROCESS_SHARED => Self::Shared,

            _ => return None,
        })
    }
    pub const fn raw(self) -> c_int {
        match self {
            Self::Private => header::PTHREAD_PROCESS_PRIVATE,
            Self::Shared => header::PTHREAD_PROCESS_SHARED,
        }
    }
}
