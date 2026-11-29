#![no_std]

use core::ffi::c_int;
use core::mem::size_of;
use core::panic::PanicInfo;
use core::slice;

use redox_protocols::protocol::{ProcCall, WaitFlags};
use syscall::{Call, CallFlags, EBADF, EINVAL, SYS_READ2};

unsafe extern "C" {
    fn abort() -> !;
    fn redox_cur_procfd_v0() -> usize;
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
