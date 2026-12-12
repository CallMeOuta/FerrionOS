use alloc::string::ToString;
use alloc::sync::Arc;
use alloc::vec::Vec;
use core::ffi::CStr;
use core::str::FromStr;

use hashbrown::HashMap;
use libredox::protocol::O_CLOEXEC;
use redox_rt::proc::*;
use redox_scheme::Socket;
use syscall::data::{GlobalSchemes, KernelSchemeInfo};
use syscall::flag::{O_DIRECTORY, O_RDONLY, O_STAT};
use syscall::{CallFlags, EINTR, Error};

use crate::KernelSchemeMap;

struct Logger;

impl log::Log for Logger {
    fn enabled(&self, metadata: &log::Metadata) -> bool {
        metadata.level() <= log::max_level()
    }
    fn log(&self, record: &log::Record) {
        let file = record.file().unwrap_or("");
        let line = record.line().unwrap_or(0);
        let level = record.level();
        let msg = record.args();
        let _ = syscall::write(
            1,
            alloc::format!("[{file}:{line} {level}] {msg}\n").as_bytes(),
        );
    }
    fn flush(&self) {}
}

const KERNEL_METADATA_BASE: usize = crate::arch::USERMODE_END - syscall::KERNEL_METADATA_SIZE;

pub fn main() -> ! {
    let mut cursor = KERNEL_METADATA_BASE;
    let kernel_scheme_infos = unsafe {
        let base_ptr = cursor as *const u8;
        let infos_len = *(base_ptr as *const usize);
        let infos_ptr = base_ptr.add(core::mem::size_of::<usize>()) as *const KernelSchemeInfo;
        let slice = core::slice::from_raw_parts(infos_ptr, infos_len);
        cursor += core::mem::size_of::<usize>() // kernel scheme number size
            + infos_len // kernel scheme number
            * core::mem::size_of::<KernelSchemeInfo>();
        slice
    };
    let scheme_creation_cap = unsafe {
        let base_ptr = cursor as *const u8;
        FdGuard::new(*(base_ptr as *const usize))
    };

    let cur_context_idx = scheme_creation_cap.as_raw_fd() + 1;

    let mut kernel_schemes = KernelSchemeMap::new(kernel_scheme_infos);

    let auth = kernel_schemes
        .0
        .remove(&GlobalSchemes::Proc)
        .expect("failed to get proc fd");

    let this_thr_fd = syscall::dup_into(auth.as_raw_fd(), cur_context_idx, b"cur-context")
        .map(FdGuard::new)
        .expect("failed to open open_via_dup")
        .to_upper()
        .unwrap();
    let this_thr_fd = unsafe { redox_rt::initialize_freestanding(this_thr_fd) };

    let mut env_bytes = [0_u8; 4096];
    let mut envs = {
        let fd = FdGuard::new(
            redox_rt::sys::openat(
                kernel_schemes
                    .get(GlobalSchemes::Sys)
                    .expect("failed to get sys fd")
                    .as_raw_fd(),
                "env",
                O_RDONLY | O_CLOEXEC,
                0,
            )
            .expect("bootstrap: failed to open env"),
        );
        let bytes_read = fd
            .read(&mut env_bytes)
            .expect("bootstrap: failed to read env");

        if bytes_read >= env_bytes.len() {
            // TODO: Handle this, we can allocate as much as we want in theory.
            panic!("env is too large");
        }
        let env_bytes = &mut env_bytes[..bytes_read];

        env_bytes
            .split(|&c| c == b'\n')
            .filter(|var| !var.is_empty())
            .filter(|var| !var.starts_with(b"INITFS_"))
            .collect::<Vec<_>>()
    };
    envs.push(b"RUST_BACKTRACE=1");
    //envs.push(b"LD_DEBUG=all");
    envs.push(b"LD_LIBRARY_PATH=/scheme/initfs/lib");

    log::set_max_level(log::LevelFilter::Warn);

    if let Some(log_env) = envs
        .iter()
        .find_map(|var| var.strip_prefix(b"BOOTSTRAP_LOG_LEVEL="))
        && let Ok(Ok(log_level)) = str::from_utf8(log_env).map(log::LevelFilter::from_str)
    {
        log::set_max_level(log_level);
    }

    let _ = log::set_logger(&Logger);

    unsafe extern "C" {
        // The linker script will define this as the location of the initfs header.
        static __initfs_header: u8;

        // The linker script will define this as the end of the executable (excluding initfs).
        static __bss_end: u8;
    }

    let initfs_start = core::ptr::addr_of!(__initfs_header);
    let initfs_length = unsafe {
        (*(core::ptr::addr_of!(__initfs_header) as *const redox_initfs::types::Header))
            .initfs_size
            .get() as usize
    };

    let (scheme_creation_cap, auth, kernel_schemes, initfs_fd, _) = spawn(
        "initfs daemon",
        "initfs",
        auth,
        this_thr_fd,
        scheme_creation_cap,
        kernel_schemes,
        false,
        0,
        |write_fd, socket, auth, kernel_schemes| {
            drop(auth);
            drop(kernel_schemes);
            unsafe {
                crate::initfs::run(
                    core::slice::from_raw_parts(initfs_start, initfs_length),
                    write_fd,
                    socket,
                );
            }
        },
    );

    // Unmap initfs data as only the initfs scheme implementation needs it.
    unsafe {
        let executable_end = core::ptr::addr_of!(__bss_end)
            .add(core::ptr::addr_of!(__bss_end).align_offset(syscall::PAGE_SIZE));
        syscall::funmap(
            executable_end as usize,
            initfs_length.next_multiple_of(syscall::PAGE_SIZE)
                - (executable_end.offset_from(initfs_start) as usize),
        )
        .unwrap();
    }

    let (scheme_creation_cap, auth, kernel_schemes, proc_fd, procmgr_extra) = spawn(
        "process manager",
        "procmgr",
        auth,
        this_thr_fd,
        scheme_creation_cap,
        kernel_schemes,
        true,
        3,
        |write_fd, socket, auth, mut kernel_schemes| {
            let event = kernel_schemes
                .0
                .remove(&GlobalSchemes::Event)
                .expect("failed to get event fd");
            drop(kernel_schemes);
            crate::procmgr::run(write_fd, socket, auth, event)
        },
    );
    let mut procmgr_extra = procmgr_extra.into_iter();
    let pty_auth_fd = procmgr_extra
        .next()
        .expect("failed to receive pty authority fd");
    let proc_creds_fd = procmgr_extra
        .next()
        .expect("failed to receive proc creds capability fd");
    let init_cap_fd = procmgr_extra
        .next()
        .expect("failed to receive init capability fd");
    let pty_auth_raw = pty_auth_fd.as_raw_fd();
    let proc_creds_raw = proc_creds_fd.as_raw_fd();
    let init_cap_raw = init_cap_fd.as_raw_fd();

    let dma_quarantine_cap = scheme_creation_cap
        .dup_into_upper(b"create-quarantine-cap")
        .expect("failed to create DMA quarantine capability");
    let dma_quarantine_raw = dma_quarantine_cap.as_raw_fd();
    let scheme_creation_cap_dup = scheme_creation_cap
        .dup(b"")
        .expect("failed to dup scheme creation cap");
    let (_, _, _, initns_fd, _) = spawn(
        "init namespace manager",
        "initnsmgr",
        auth,
        this_thr_fd,
        scheme_creation_cap,
        kernel_schemes,
        false,
        0,
        |write_fd, socket, auth, kernel_schemes| {
            drop(auth);
            drop(FdGuard::new(pty_auth_raw));
            drop(FdGuard::new(proc_creds_raw));
            drop(FdGuard::new(init_cap_raw));
            redox_rt::sys::close(dma_quarantine_raw)
                .expect("failed to close DMA quarantine capability in initnsmgr");
            let mut schemes = HashMap::default();
            for (scheme, fd) in kernel_schemes.0.into_iter() {
                schemes.insert(scheme.as_str().to_string(), Arc::new(fd));
            }
            schemes.insert(
                "proc".to_string(),
                // A bit dirty, but necessary as the parent process still needs access to it. Rust
                // doesn't know that the fd got cloned by fork.
                Arc::new(FdGuard::new(proc_fd.as_raw_fd())),
            );
            schemes.insert("initfs".to_string(), Arc::new(initfs_fd));

            crate::initnsmgr::run(write_fd, socket, schemes, scheme_creation_cap_dup)
        },
    );

    drop(proc_fd);
    let (init_proc_fd, init_thr_fd) = unsafe { make_init(init_cap_fd.as_raw_fd()) };
    drop(init_cap_fd);
    // from this point, this_thr_fd is no longer valid

    const CWD: &[u8] = b"/scheme/initfs";

    let initfs_root_fd = initns_fd
        .openat_into_upper("/scheme/initfs", O_DIRECTORY, 0)
        .expect("failed to open initfs root fd");
    let cwd_fd = initfs_root_fd
        .openat_into_upper("", O_STAT, 0)
        .expect("failed to open cwd fd");
    let filetable_binary_fd = init_thr_fd
        .dup_into_upper(b"filetable-binary")
        .expect("faild to create filetable-binary fd");
    let extrainfo = ExtraInfo {
        cwd: Some(CWD),
        sigprocmask: 0,
        sigignmask: 0,
        umask: redox_rt::sys::get_umask(),
        thr_fd: init_thr_fd.as_raw_fd(),
        proc_fd: init_proc_fd.as_raw_fd(),
        ns_fd: Some(initns_fd.take()),
        cwd_fd: Some(cwd_fd.as_raw_fd()),
        filetable_fd: Some(filetable_binary_fd.as_raw_fd()),
        same_process: true,
    };

    let pty_auth_init_fd = redox_rt::sys::fdcntl(
        pty_auth_fd.as_raw_fd(),
        Some(3),
        syscall::FileTableVerb::Move,
        0,
    )
    .expect("failed to move pty authority fd for init");
    assert_eq!(pty_auth_init_fd, 3);
    let _ = pty_auth_fd.take();
    let pty_auth_env = alloc::format!("INIT_PTY_AUTHORITY={pty_auth_init_fd}");
    envs.push(pty_auth_env.as_bytes());

    let proc_creds_init_fd = redox_rt::sys::fdcntl(
        proc_creds_fd.as_raw_fd(),
        Some(4),
        syscall::FileTableVerb::Move,
        0,
    )
    .expect("failed to move proc creds capability fd for init");
    assert_eq!(proc_creds_init_fd, 4);
    let _ = proc_creds_fd.take();
    let proc_creds_env = alloc::format!("INIT_PROC_CREDS_CAP={proc_creds_init_fd}");
    envs.push(proc_creds_env.as_bytes());

    let dma_quarantine_init_fd = redox_rt::sys::fdcntl(
        dma_quarantine_cap.as_raw_fd(),
        Some(5),
        syscall::FileTableVerb::Move,
        0,
    )
    .expect("failed to move DMA quarantine capability for init");
    assert_eq!(dma_quarantine_init_fd, 5);
    let _ = dma_quarantine_cap.take();
    let dma_quarantine_env = alloc::format!("INIT_DMA_QUARANTINE_CAP={dma_quarantine_init_fd}");
    envs.push(dma_quarantine_env.as_bytes());

    let exe_path = "/scheme/initfs/bin/init";
    let exe_reference = "bin/init";

    let image_file = initfs_root_fd
        .openat_into_upper(exe_reference, O_RDONLY | O_CLOEXEC, 0)
        .expect("failed to open init");

    let FexecResult::Interp {
        path: interp_path,
        interp_override,
    } = fexec_impl(
        image_file,
        init_thr_fd,
        init_proc_fd,
        exe_path.as_bytes(),
        &[exe_path.as_bytes()],
        &envs,
        &extrainfo,
        None,
    )
    .ok()
    .flatten()
    .expect("failed to execute init");

    // According to elf(5), PT_INTERP requires that the interpreter path be
    // null-terminated. Violating this should therefore give the "format error" ENOEXEC.
    let interp_cstr = CStr::from_bytes_with_nul(&interp_path).expect("interpreter not valid C str");
    let interp_path = interp_cstr.to_str().expect("interpreter not UTF-8");
    let redox_path = redox_path::RedoxPath::from_absolute(interp_path)
        .expect("interpreter path is not a Scheme-rooted path");
    let (_, interp_reference) = redox_path
        .as_parts()
        .expect("redox_path is not scheme root path");
    let interp_file = initfs_root_fd
        .openat_into_upper(interp_reference.as_ref(), O_RDONLY | O_CLOEXEC, 0)
        .expect("failed to open dynamic linker");

    fexec_impl(
        interp_file,
        init_thr_fd,
        init_proc_fd,
        exe_path.as_bytes(),
        &[exe_path.as_bytes()],
        &envs,
        &extrainfo,
        Some(interp_override),
    )
    .expect("failed to execute init");

    unreachable!()
}

#[expect(clippy::too_many_arguments, reason = "all required")]
pub(crate) fn spawn(
    name: &str,
    short_name: &str,
    auth: FdGuard,
    this_thr_fd: &FdGuardUpper,
    scheme_creation_cap: FdGuard,
    kernel_schemes: KernelSchemeMap,
    nonblock: bool,
    extra_fds: usize,
    inner: impl FnOnce(FdGuard, Socket, FdGuard, KernelSchemeMap) -> !,
) -> (FdGuard, FdGuard, KernelSchemeMap, FdGuard, Vec<FdGuard>) {
    const MAX_EXTRA_FDS: usize = 8;
    assert!(extra_fds <= MAX_EXTRA_FDS);
    let read = FdGuard::new(
        redox_rt::sys::openat(
            kernel_schemes
                .get(GlobalSchemes::Pipe)
                .expect("failed to get pipe fd")
                .as_raw_fd(),
            "",
            O_CLOEXEC,
            0,
        )
        .expect("failed to open sync read pipe"),
    );

    // The write pipe will not inherit O_CLOEXEC, but is closed by the daemon later.
    let write = FdGuard::new(
        redox_rt::sys::dup(read.as_raw_fd(), b"write").expect("failed to open sync write pipe"),
    );

    match fork_impl(&ForkArgs::Init {
        this_thr_fd,
        auth: &auth,
        name: short_name,
    }) {
        Err(err) => {
            panic!("Failed to fork in order to start {name}: {err}");
        }
        // Continue serving the scheme as the child.
        Ok(0) => {
            drop(read);

            let socket = Socket::create_inner(scheme_creation_cap.as_raw_fd(), nonblock)
                .expect("failed to open proc scheme socket");
            drop(scheme_creation_cap);

            inner(write, socket, auth, kernel_schemes)
        }
        // Return in order to execute init, as the parent.
        Ok(_) => {
            drop(write);

            let mut new_fd = usize::MAX;
            let fd_bytes = unsafe {
                core::slice::from_raw_parts_mut(
                    core::slice::from_mut(&mut new_fd).as_mut_ptr() as *mut u8,
                    core::mem::size_of::<usize>(),
                )
            };
            while let Err(Error { errno: EINTR }) = redox_rt::sys::sys_call_ro(
                read.as_raw_fd(),
                fd_bytes,
                CallFlags::FD | CallFlags::FD_UPPER,
                &[],
            ) {}

            let mut extras = Vec::with_capacity(extra_fds);
            const MAX_EXTRA_FD_RETRIES: usize = 16;
            for _ in 0..extra_fds {
                let mut extra_raw = usize::MAX;
                let extra_bytes = unsafe {
                    core::slice::from_raw_parts_mut(
                        core::slice::from_mut(&mut extra_raw).as_mut_ptr() as *mut u8,
                        core::mem::size_of::<usize>(),
                    )
                };
                let mut received = false;
                for _ in 0..MAX_EXTRA_FD_RETRIES {
                    match redox_rt::sys::sys_call_ro(
                        read.as_raw_fd(),
                        extra_bytes,
                        CallFlags::FD | CallFlags::FD_UPPER,
                        &[],
                    ) {
                        Err(Error { errno: EINTR }) => continue,
                        Ok(_) => {
                            received = true;
                            break;
                        }
                        Err(err) => panic!("failed to receive extra fd: {err}"),
                    }
                }
                assert!(received, "exceeded retries receiving extra fd");
                extras.push(FdGuard::new(extra_raw));
            }

            (
                scheme_creation_cap,
                auth,
                kernel_schemes,
                FdGuard::new(new_fd),
                extras,
            )
        }
    }
}
