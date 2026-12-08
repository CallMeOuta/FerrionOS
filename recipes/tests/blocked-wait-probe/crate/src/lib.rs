#![no_std]

use core::ffi::c_int;
use core::mem::size_of;
use core::panic::PanicInfo;
use core::ptr;
use core::slice;

use redox_protocols::protocol::{ProcCall, WaitFlags};
use syscall::{
    Call, CallFlags, ContextVerb, EBADF, EINVAL, EVENT_TIMEOUT_ID, Error, Event, EventFlags,
    FUTEX_WAIT, FUTEX_WAKE, SYS_READ2, TimeSpec,
};

unsafe extern "C" {
    fn abort() -> !;
    fn redox_cur_procfd_v0() -> usize;
    fn redox_cur_thrfd_v0() -> usize;
    fn redox_dup_v1(fd: usize, buf: *const u8, len: usize) -> usize;
}

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    unsafe { abort() }
}

fn write_err(err_out: *mut c_int, errno: c_int) {
    if !err_out.is_null() {
        unsafe {
            *err_out = errno;
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_read(
    fd: c_int,
    buf: *mut u8,
    len: usize,
    err_out: *mut c_int,
) -> isize {
    let Ok(fd) = usize::try_from(fd) else {
        write_err(err_out, EBADF as c_int);
        return -1;
    };
    if len > 0 && buf.is_null() {
        write_err(err_out, EINVAL as c_int);
        return -1;
    }
    let slice = if len == 0 {
        &mut []
    } else {
        unsafe { slice::from_raw_parts_mut(buf, len) }
    };
    match syscall::read(fd, slice) {
        Ok(n) => {
            write_err(err_out, 0);
            n as isize
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_pread(
    fd: c_int,
    buf: *mut u8,
    len: usize,
    offset: i64,
    err_out: *mut c_int,
) -> isize {
    let Ok(fd) = usize::try_from(fd) else {
        write_err(err_out, EBADF as c_int);
        return -1;
    };
    let Ok(offset) = usize::try_from(offset) else {
        write_err(err_out, EINVAL as c_int);
        return -1;
    };
    if len > 0 && buf.is_null() {
        write_err(err_out, EINVAL as c_int);
        return -1;
    }
    let res = unsafe { syscall::syscall5(SYS_READ2, fd, buf as usize, len, offset, !0) };
    match res {
        Ok(n) => {
            write_err(err_out, 0);
            n as isize
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_waitpid(
    pid: i32,
    status_out: *mut c_int,
    options: c_int,
    err_out: *mut c_int,
) -> i32 {
    let Some(flags) = usize::try_from(options).ok().and_then(WaitFlags::from_bits) else {
        write_err(err_out, EINVAL as c_int);
        return -1;
    };
    let (call, target_pid) = match pid {
        0 => (ProcCall::Waitpgid, 0usize),
        -1 => (ProcCall::Waitpid, 0usize),
        1.. => (ProcCall::Waitpid, pid as usize),
        ..-1 => (ProcCall::Waitpgid, pid.unsigned_abs() as usize),
    };
    let proc_fd = unsafe { redox_cur_procfd_v0() };
    let mut status: usize = 0;
    let metadata = [call as u64, target_pid as u64, flags.bits() as u64];
    let call_flags = CallFlags::READ | proc_fd.extra_flags();
    let res = unsafe {
        proc_fd.raw_call(
            (&raw mut status).cast::<u8>().cast_const(),
            size_of::<usize>(),
            call_flags,
            &metadata,
        )
    };
    match res {
        Ok(val) => {
            let pid_res = val as i32;
            if pid_res > 0 && !status_out.is_null() {
                unsafe {
                    *status_out = status as c_int;
                }
            }
            write_err(err_out, 0);
            pid_res
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_open_self_status(err_out: *mut c_int) -> c_int {
    let thr_fd = unsafe { redox_cur_thrfd_v0() };
    let path = b"status";
    let raw = unsafe { redox_dup_v1(thr_fd, path.as_ptr(), path.len()) };
    match Error::demux(raw) {
        Ok(fd) => {
            write_err(err_out, 0);
            fd as c_int
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_send_context_interrupt(status_fd: c_int, err_out: *mut c_int) -> c_int {
    let Ok(fd) = usize::try_from(status_fd) else {
        write_err(err_out, EBADF as c_int);
        return -1;
    };
    let verb = (ContextVerb::Interrupt as usize).to_ne_bytes();
    match syscall::write(fd, &verb) {
        Ok(_) => {
            write_err(err_out, 0);
            0
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_futex_wait(
    addr: *mut i32,
    expected: i32,
    has_deadline: c_int,
    deadline_sec: i64,
    deadline_nsec: i32,
    err_out: *mut c_int,
) -> c_int {
    if addr.is_null() {
        write_err(err_out, EINVAL as c_int);
        return -1;
    }
    let ts = TimeSpec {
        tv_sec: deadline_sec,
        tv_nsec: deadline_nsec,
    };
    let val2 = if has_deadline != 0 {
        (&raw const ts) as usize
    } else {
        0
    };
    match unsafe { syscall::futex(addr, FUTEX_WAIT, expected, val2, ptr::null_mut()) } {
        Ok(_) => {
            write_err(err_out, 0);
            0
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_futex_wake(
    addr: *mut i32,
    count: i32,
    err_out: *mut c_int,
) -> c_int {
    if addr.is_null() {
        write_err(err_out, EINVAL as c_int);
        return -1;
    }
    match unsafe { syscall::futex(addr, FUTEX_WAKE, count, 0, ptr::null_mut()) } {
        Ok(n) => {
            write_err(err_out, 0);
            n as c_int
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_nanosleep(
    req_sec: i64,
    req_nsec: i32,
    rem_sec: *mut i64,
    rem_nsec: *mut i32,
    err_out: *mut c_int,
) -> c_int {
    let req = TimeSpec {
        tv_sec: req_sec,
        tv_nsec: req_nsec,
    };
    let mut rem = TimeSpec::default();
    match syscall::nanosleep(&req, &mut rem) {
        Ok(_) => {
            if !rem_sec.is_null() {
                unsafe {
                    *rem_sec = rem.tv_sec;
                }
            }
            if !rem_nsec.is_null() {
                unsafe {
                    *rem_nsec = rem.tv_nsec;
                }
            }
            write_err(err_out, 0);
            0
        }
        Err(err) => {
            if !rem_sec.is_null() {
                unsafe {
                    *rem_sec = rem.tv_sec;
                }
            }
            if !rem_nsec.is_null() {
                unsafe {
                    *rem_nsec = rem.tv_nsec;
                }
            }
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn bw_raw_event_read_timeout(
    ep_fd: c_int,
    timeout_ms: usize,
    out_id: *mut usize,
    err_out: *mut c_int,
) -> c_int {
    let Ok(fd) = usize::try_from(ep_fd) else {
        write_err(err_out, EBADF as c_int);
        return -1;
    };
    let arm = Event {
        id: EVENT_TIMEOUT_ID,
        flags: EventFlags::EVENT_READ,
        data: timeout_ms,
    };
    let arm_bytes =
        unsafe { slice::from_raw_parts((&raw const arm).cast::<u8>(), size_of::<Event>()) };
    if let Err(err) = syscall::write(fd, arm_bytes) {
        write_err(err_out, err.errno as c_int);
        return -1;
    }
    let mut ev = Event::default();
    let ev_bytes =
        unsafe { slice::from_raw_parts_mut((&raw mut ev).cast::<u8>(), size_of::<Event>()) };
    match syscall::read(fd, ev_bytes) {
        Ok(n) => {
            if !out_id.is_null() {
                unsafe {
                    *out_id = ev.id;
                }
            }
            write_err(err_out, 0);
            if n >= size_of::<Event>() && ev.id == EVENT_TIMEOUT_ID {
                0
            } else {
                1
            }
        }
        Err(err) => {
            write_err(err_out, err.errno as c_int);
            -1
        }
    }
}
