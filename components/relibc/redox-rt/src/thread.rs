use core::mem::size_of;

use syscall::{CallFlags, EAGAIN, EBUSY, EINTR, EOWNERDEAD, ESRCH, Error, Result};

use crate::{RtTcb, arch::*, proc::*, static_proc_info, sys::sys_call};

const THREAD_CALL_DISCARD_UNSTARTED: u64 = 0x4645_0005;
const MAX_DISCARD_EINTR_RETRIES: usize = 16;

fn discard_unstarted_thread_fd(raw_thr_fd: usize) -> Result<()> {
    let _siglock = crate::signal::tmp_disable_signals();
    let mut retried = false;
    for _ in 0..MAX_DISCARD_EINTR_RETRIES {
        match sys_call(
            raw_thr_fd,
            CallFlags::empty(),
            &[THREAD_CALL_DISCARD_UNSTARTED],
        ) {
            Ok(_) => return Ok(()),
            Err(Error { errno: EINTR }) => {
                retried = true;
                continue;
            }
            Err(Error {
                errno: EOWNERDEAD | ESRCH,
            }) if retried => return Ok(()),
            Err(
                err @ Error {
                    errno: EAGAIN | ESRCH | EOWNERDEAD,
                },
            ) => wait_for_teardown("discard-unstarted", err),
            Err(err) => return Err(err),
        }
    }
    Err(Error::new(EINTR))
}

struct UnstartedThreadGuard(Option<FdGuardUpper>);

impl Drop for UnstartedThreadGuard {
    fn drop(&mut self) {
        if let Some(thr_fd) = self.0.take()
            && let Err(err) = discard_unstarted_thread_fd(thr_fd.as_raw_fd())
        {
            panic!("rlct_clone: failed to discard unstarted thread: {err:?}");
        }
    }
}

/// Spawns a new context sharing the same address space as the current one (i.e. a new thread).
pub unsafe fn rlct_clone_impl(stack: *mut usize, tcb: &RtTcb) -> Result<usize> {
    let proc_info = static_proc_info();
    let cur_proc_fd = proc_info.proc_fd.as_ref().unwrap();

    let cur_thr_fd = RtTcb::current().thread_fd();
    let mut new_thr_guard = UnstartedThreadGuard(Some(cur_proc_fd.dup_into_upper(b"new-thread")?));
    let new_thr_fd = new_thr_guard.0.as_ref().unwrap();

    // Inherit existing address space
    {
        let cur_addr_space_fd = cur_thr_fd.dup_into_upper(b"addrspace")?;
        let new_addr_space_sel_fd = new_thr_fd.dup_into_upper(b"current-addrspace")?;

        let buf = create_set_addr_space_buf(
            cur_addr_space_fd.as_raw_fd(),
            __relibc_internal_rlct_clone_ret as *const () as usize,
            stack as usize,
        );
        new_addr_space_sel_fd.write(&buf)?;
    }

    // Inherit reference to file table
    {
        let cur_filetable_fd = cur_thr_fd.dup_into_upper(b"filetable")?;
        let new_filetable_sel_fd = new_thr_fd.dup_into_upper(b"current-filetable")?;

        new_filetable_sel_fd.write(&usize::to_ne_bytes(cur_filetable_fd.as_raw_fd()))?;
    }

    // Since the signal handler is not yet initialized, signals specifically targeting the thread
    // (relibc is only required to implement thread-specific signals that already originate from
    // the same process) will be discarded. Process-specific signals will ignore this new thread,
    // until it has initialized its own signal handler.

    let start_fd = new_thr_fd.dup_into_upper(b"start")?;

    let new_thr_fd = new_thr_guard.0.take().unwrap();
    let fd = new_thr_fd.as_raw_fd();
    unsafe {
        tcb.thr_fd.get().write(Some(new_thr_fd));
    }

    // Unblock context.
    if let Err(err) = start_fd.write(&[0]) {
        match discard_unstarted_thread_fd(fd) {
            Ok(()) => {
                drop(unsafe { (*tcb.thr_fd.get()).take() });
                return Err(err);
            }
            Err(Error { errno: EBUSY }) => {
                return Ok(fd);
            }
            Err(discard_err) => {
                panic!("rlct_clone: discard after start failure failed: {discard_err:?}");
            }
        }
    }

    Ok(fd)
}

const MAX_TEARDOWN_YIELDS: usize = 1024;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ThreadExitError {
    Teardown,
    Fatal,
}

pub fn classify_thread_exit_error(err: syscall::Error) -> ThreadExitError {
    match err.errno {
        syscall::EBADF | syscall::EOWNERDEAD => ThreadExitError::Teardown,
        _ => ThreadExitError::Fatal,
    }
}

pub fn wait_for_teardown(step: &str, err: syscall::Error) -> ! {
    for _ in 0..MAX_TEARDOWN_YIELDS {
        let _ = syscall::sched_yield();
    }
    panic!(
        "thread exit {step} hit teardown error {err:?} without process exit after {MAX_TEARDOWN_YIELDS} yields"
    );
}

pub fn open_thread_status_for_exit(thread_fd: &FdGuardUpper) -> FdGuardUpper {
    match thread_fd.dup_into_upper(b"status") {
        Ok(fd) => fd,
        Err(err) => match classify_thread_exit_error(err) {
            ThreadExitError::Teardown => wait_for_teardown("dup(status)", err),
            ThreadExitError::Fatal => panic!("thread exit dup(status) failed: {err:?}"),
        },
    }
}

pub unsafe fn exit_this_thread(stack_base: *mut (), stack_size: usize) -> ! {
    core::mem::forget(crate::signal::tmp_disable_signals());
    let status_fd = open_thread_status_for_exit(RtTcb::current().thread_fd());
    drop(unsafe { (*RtTcb::current().thr_fd.get()).take() });
    unsafe { exit_this_thread_inner(stack_base, stack_size, status_fd) }
}

/// exit_this_thread, but current thread_fd might has disappear
pub unsafe fn exit_this_thread_inner(
    stack_base: *mut (),
    stack_size: usize,
    status_fd: FdGuard<true>,
) -> ! {
    let mut buf = [0; size_of::<usize>() * 3];
    plain::slice_from_mut_bytes(&mut buf)
        .unwrap()
        .copy_from_slice(&[usize::MAX, stack_base as usize, stack_size]);
    let raw_status_fd = status_fd.take();
    crate::current_filetable().retire_consumed_upper(raw_status_fd);
    if let Err(err) = crate::sys::sys_call_wo(raw_status_fd, &buf, syscall::CallFlags::CONSUME, &[])
    {
        match classify_thread_exit_error(err) {
            ThreadExitError::Teardown => wait_for_teardown("call(status)", err),
            ThreadExitError::Fatal => panic!("thread exit call(status) failed: {err:?}"),
        }
    }
    unreachable!()
}
