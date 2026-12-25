use std::ffi::{c_char, c_int, c_uint, c_void, CString, OsStr};
use std::fs;
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{symlink as std_symlink, PermissionsExt};
use std::os::unix::net::UnixListener;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

#[cfg(target_os = "redox")]
const O_RDONLY: c_int = 0x0001_0000;
#[cfg(target_os = "redox")]
const O_WRONLY: c_int = 0x0002_0000;
#[cfg(target_os = "redox")]
const O_RDWR: c_int = 0x0003_0000;
#[cfg(target_os = "redox")]
const O_CREAT: c_int = 0x0200_0000;
#[cfg(target_os = "redox")]
const O_EXCL: c_int = 0x0800_0000;
#[cfg(target_os = "redox")]
const O_DIRECTORY: c_int = 0x1000_0000;
#[cfg(target_os = "redox")]
const O_CLOEXEC: c_int = 0x0100_0000;

#[cfg(not(target_os = "redox"))]
const O_RDONLY: c_int = 0x0000;
#[cfg(not(target_os = "redox"))]
const O_WRONLY: c_int = 0x0001;
#[cfg(not(target_os = "redox"))]
const O_CREAT: c_int = 0x0040;
#[cfg(not(target_os = "redox"))]
const O_EXCL: c_int = 0x0080;
#[cfg(not(target_os = "redox"))]
const O_DIRECTORY: c_int = 0x1_0000;
#[cfg(not(target_os = "redox"))]
const O_CLOEXEC: c_int = 0x8_0000;

const F_OK: c_int = 0;
const ENOENT: c_int = 2;
const EILSEQ: c_int = 84;

#[repr(C, align(16))]
struct StatBuf([u8; 512]);

#[cfg(target_os = "redox")]
#[repr(C, align(16))]
struct SpawnFileActions([u8; 64]);

extern "C" {
    fn open(path: *const c_char, oflag: c_int, ...) -> c_int;
    fn openat(dirfd: c_int, path: *const c_char, oflag: c_int, ...) -> c_int;
    fn close(fd: c_int) -> c_int;
    fn read(fd: c_int, buf: *mut c_void, count: usize) -> isize;
    #[cfg(target_os = "redox")]
    fn write(fd: c_int, buf: *const c_void, count: usize) -> isize;
    fn stat(path: *const c_char, buf: *mut c_void) -> c_int;
    fn access(path: *const c_char, mode: c_int) -> c_int;
    fn readlink(path: *const c_char, buf: *mut c_char, bufsiz: usize) -> isize;
    fn chdir(path: *const c_char) -> c_int;
    fn mkdir(path: *const c_char, mode: c_uint) -> c_int;
    fn symlink(target: *const c_char, linkpath: *const c_char) -> c_int;
    fn rename(old: *const c_char, new: *const c_char) -> c_int;
    fn unlink(path: *const c_char) -> c_int;
    fn link(old: *const c_char, new: *const c_char) -> c_int;
    fn execvp(file: *const c_char, argv: *const *mut c_char) -> c_int;
    fn fork() -> c_int;
    fn waitpid(pid: c_int, status: *mut c_int, options: c_int) -> c_int;
    fn _exit(status: c_int) -> !;
    #[cfg(target_os = "redox")]
    fn posix_spawn_file_actions_init(actions: *mut SpawnFileActions) -> c_int;
    #[cfg(target_os = "redox")]
    fn posix_spawn_file_actions_destroy(actions: *mut SpawnFileActions) -> c_int;
    #[cfg(target_os = "redox")]
    fn posix_spawn_file_actions_addchdir(
        actions: *mut SpawnFileActions,
        path: *const c_char,
    ) -> c_int;
    #[cfg(target_os = "redox")]
    fn posix_spawn_file_actions_addopen(
        actions: *mut SpawnFileActions,
        fd: c_int,
        path: *const c_char,
        oflag: c_int,
        mode: c_uint,
    ) -> c_int;
    #[cfg(target_os = "redox")]
    fn redox_open_v1(path: *const u8, len: usize, flags: u32, mode: u16) -> usize;
    #[cfg(target_os = "redox")]
    fn redox_openat_v1(fd: usize, path: *const u8, len: usize, flags: u32, fcntl: u32) -> usize;
    #[cfg(target_os = "redox")]
    fn redox_get_ns_v0() -> usize;
    #[cfg(target_os = "redox")]
    fn posix_spawn(
        pid: *mut c_int,
        path: *const c_char,
        file_actions: *const SpawnFileActions,
        attrp: *const c_void,
        argv: *const *mut c_char,
        envp: *const *mut c_char,
    ) -> c_int;
}

struct Report {
    passed: usize,
    total: usize,
}

impl Report {
    fn new() -> Self {
        Self {
            passed: 0,
            total: 0,
        }
    }

    fn record(&mut self, name: &str, ok: bool, detail: &str) {
        self.total += 1;
        if ok {
            self.passed += 1;
            println!("colon-names-probe: pass {name}");
        } else {
            println!("colon-names-probe: FAIL {name}: {detail}");
        }
    }
}

fn last_errno() -> c_int {
    io::Error::last_os_error().raw_os_error().unwrap_or(0)
}

fn cstr(s: &str) -> CString {
    CString::new(s).expect("path contains NUL")
}

fn cbytes(b: &[u8]) -> CString {
    CString::new(b).expect("bytes contain NUL")
}

fn ensure_marker(marker: &Path) -> bool {
    match fs::read(marker) {
        Ok(data) if data == b"sentinel\n" => true,
        _ => {
            let _ = fs::write(marker, b"sentinel\n");
            false
        }
    }
}

fn reset_cwd(in_dir: &Path) {
    let c = cstr(in_dir.to_str().expect("utf8 path"));
    let _ = unsafe { chdir(c.as_ptr()) };
}

fn check_missing_c(name: &CString, expected: c_int) -> Result<(), String> {
    let mut bad = Vec::new();
    let fd = unsafe { open(name.as_ptr(), O_RDONLY | O_CLOEXEC) };
    if fd >= 0 {
        unsafe { close(fd) };
        bad.push("open=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("open=errno({e})"));
        }
    }

    let mut st = StatBuf([0u8; 512]);
    let rc = unsafe { stat(name.as_ptr(), st.0.as_mut_ptr().cast()) };
    if rc == 0 {
        bad.push("stat=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("stat=errno({e})"));
        }
    }

    let rc = unsafe { access(name.as_ptr(), F_OK) };
    if rc == 0 {
        bad.push("access=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("access=errno({e})"));
        }
    }

    let rc = unsafe { unlink(name.as_ptr()) };
    if rc == 0 {
        bad.push("unlink=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("unlink=errno({e})"));
        }
    }

    let rc = unsafe { chdir(name.as_ptr()) };
    if rc == 0 {
        bad.push("chdir=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("chdir=errno({e})"));
        }
    }

    if bad.is_empty() {
        Ok(())
    } else {
        Err(bad.join(", "))
    }
}

fn check_create_c(name: &CString, local: &CString, expected: c_int) -> Result<(), String> {
    let mut bad = Vec::new();
    let fd = unsafe {
        open(
            name.as_ptr(),
            O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC,
            0o600 as c_uint,
        )
    };
    if fd >= 0 {
        unsafe { close(fd) };
        let _ = unsafe { unlink(name.as_ptr()) };
        bad.push("open_creat=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("open_creat=errno({e})"));
        }
    }

    let rc = unsafe { mkdir(name.as_ptr(), 0o700) };
    if rc == 0 {
        bad.push("mkdir=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("mkdir=errno({e})"));
        }
    }

    let target = cstr("target");
    let rc = unsafe { symlink(target.as_ptr(), name.as_ptr()) };
    if rc == 0 {
        let _ = unsafe { unlink(name.as_ptr()) };
        bad.push("symlink=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("symlink=errno({e})"));
        }
    }

    let rc = unsafe { rename(local.as_ptr(), name.as_ptr()) };
    if rc == 0 {
        bad.push("rename_new=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("rename_new=errno({e})"));
        }
    }

    let rc = unsafe { link(local.as_ptr(), name.as_ptr()) };
    if rc == 0 {
        let _ = unsafe { unlink(name.as_ptr()) };
        bad.push("link_new=ok".to_owned());
    } else {
        let e = last_errno();
        if e != expected {
            bad.push(format!("link_new=errno({e})"));
        }
    }

    if bad.is_empty() {
        Ok(())
    } else {
        Err(bad.join(", "))
    }
}

fn check_execvp_colon(target_old: &CString) -> Result<(), String> {
    let pid = unsafe { fork() };
    if pid < 0 {
        return Err(format!("fork failed errno={}", last_errno()));
    }
    if pid == 0 {
        let argv = [target_old.as_ptr().cast_mut(), std::ptr::null_mut()];
        unsafe { execvp(target_old.as_ptr(), argv.as_ptr()) };
        let e = last_errno();
        let code = if e == ENOENT { 42 } else { 43 };
        unsafe { _exit(code) };
    }
    let mut status: c_int = 0;
    let w = unsafe { waitpid(pid, &mut status, 0) };
    if w != pid {
        return Err(format!("waitpid={w} errno={}", last_errno()));
    }
    let exit_code = (status >> 8) & 0xff;
    let sig = status & 0x7f;
    if sig == 0 && exit_code == 42 {
        Ok(())
    } else {
        Err(format!("status={status:#x} exit={exit_code} sig={sig}"))
    }
}

#[cfg(target_os = "redox")]
fn check_spawn_chdir(out_dir_old: &CString) -> Result<(), String> {
    let mut actions = SpawnFileActions([0u8; 64]);
    let rc = unsafe { posix_spawn_file_actions_init(&mut actions) };
    if rc != 0 {
        return Err(format!("init={rc}"));
    }
    let _ = unsafe { posix_spawn_file_actions_addchdir(&mut actions, out_dir_old.as_ptr()) };
    let prog = cstr("/bin/true");
    let argv = [prog.as_ptr().cast_mut(), std::ptr::null_mut()];
    let mut pid: c_int = -1;
    let sp = unsafe {
        posix_spawn(
            &mut pid,
            prog.as_ptr(),
            &actions,
            std::ptr::null(),
            argv.as_ptr(),
            std::ptr::null(),
        )
    };
    let _ = unsafe { posix_spawn_file_actions_destroy(&mut actions) };
    if sp == 0 && pid > 0 {
        let mut st: c_int = 0;
        let _ = unsafe { waitpid(pid, &mut st, 0) };
        return Err("spawn chdir to old-form path succeeded".to_owned());
    }
    if sp != ENOENT {
        return Err(format!(
            "spawn old-form chdir returned {sp}, expected {ENOENT}"
        ));
    }

    let mut actions_rel = SpawnFileActions([0u8; 64]);
    let rc = unsafe { posix_spawn_file_actions_init(&mut actions_rel) };
    if rc != 0 {
        return Err(format!("init_rel={rc}"));
    }
    let rel = cstr("sub");
    let _ = unsafe { posix_spawn_file_actions_addchdir(&mut actions_rel, rel.as_ptr()) };
    let cat = cstr("/bin/cat");
    let here = cstr("here");
    let argv_rel = [
        cat.as_ptr().cast_mut(),
        here.as_ptr().cast_mut(),
        std::ptr::null_mut(),
    ];
    let mut pid_rel: c_int = -1;
    let sp_rel = unsafe {
        posix_spawn(
            &mut pid_rel,
            cat.as_ptr(),
            &actions_rel,
            std::ptr::null(),
            argv_rel.as_ptr(),
            std::ptr::null(),
        )
    };
    let _ = unsafe { posix_spawn_file_actions_destroy(&mut actions_rel) };
    if sp_rel != 0 {
        return Err(format!("spawn relative chdir failed with {sp_rel}"));
    }
    let mut st: c_int = 0;
    let w = unsafe { waitpid(pid_rel, &mut st, 0) };
    if w != pid_rel || st != 0 {
        return Err(format!("spawn relative child wait={w} status={st:#x}"));
    }
    Ok(())
}

#[cfg(target_os = "redox")]
fn check_spawn_hop() -> Result<(), String> {
    let mut actions = SpawnFileActions([0u8; 64]);
    let rc = unsafe { posix_spawn_file_actions_init(&mut actions) };
    if rc != 0 {
        return Err(format!("init={rc}"));
    }
    let hop = cstr("hop");
    let up = cstr("..");
    let marker = cstr("out/marker");
    unsafe {
        posix_spawn_file_actions_addchdir(&mut actions, hop.as_ptr());
        posix_spawn_file_actions_addchdir(&mut actions, up.as_ptr());
        posix_spawn_file_actions_addopen(&mut actions, 0, marker.as_ptr(), O_RDONLY, 0);
    }
    let prog = cstr("/bin/true");
    let argv = [prog.as_ptr().cast_mut(), std::ptr::null_mut()];
    let mut pid: c_int = -1;
    let sp = unsafe {
        posix_spawn(
            &mut pid,
            prog.as_ptr(),
            &actions,
            std::ptr::null(),
            argv.as_ptr(),
            std::ptr::null(),
        )
    };
    let _ = unsafe { posix_spawn_file_actions_destroy(&mut actions) };
    if sp != 0 {
        return Err(format!("spawn={sp}"));
    }
    let mut st: c_int = 0;
    let w = unsafe { waitpid(pid, &mut st, 0) };
    if w != pid || st != 0 {
        return Err(format!("wait={w} status={st:#x}"));
    }
    Ok(())
}

#[cfg(target_os = "redox")]
fn open_v1_errno(path: &[u8], flags: c_int) -> c_int {
    raw_errno(unsafe { redox_open_v1(path.as_ptr(), path.len(), flags as u32, 0o600) })
}

#[cfg(target_os = "redox")]
fn raw_errno(ret: usize) -> c_int {
    let ret = ret as isize;
    if ret >= 0 {
        unsafe { close(ret as c_int) };
        return 0;
    }
    -ret as c_int
}

fn run_suite(root: &Path) -> ExitCode {
    let in_dir = root.join("in");
    let out_dir = root.join("out");
    let sub_dir = in_dir.join("sub");
    let marker = out_dir.join("marker");
    let out_link = out_dir.join("link");
    let out_script = out_dir.join("script");
    let local = in_dir.join("local");

    if let Err(err) = fs::create_dir(&in_dir)
        .and_then(|()| fs::set_permissions(&in_dir, fs::Permissions::from_mode(0o700)))
        .and_then(|()| fs::create_dir(&out_dir))
        .and_then(|()| fs::set_permissions(&out_dir, fs::Permissions::from_mode(0o700)))
        .and_then(|()| fs::create_dir(&sub_dir))
        .and_then(|()| fs::set_permissions(&sub_dir, fs::Permissions::from_mode(0o700)))
        .and_then(|()| fs::write(&marker, b"sentinel\n"))
        .and_then(|()| std_symlink("marker", &out_link))
        .and_then(|()| fs::write(&out_script, b"#!/bin/sh\nexit 0\n"))
        .and_then(|()| fs::set_permissions(&out_script, fs::Permissions::from_mode(0o700)))
        .and_then(|()| fs::write(&local, b"local\n"))
        .and_then(|()| fs::write(sub_dir.join("here"), b""))
        .and_then(|()| std_symlink("../out", in_dir.join("hop")))
        .and_then(|()| fs::write(in_dir.join("script"), b"#!file:/bin/true\n"))
        .and_then(|()| {
            fs::set_permissions(in_dir.join("script"), fs::Permissions::from_mode(0o700))
        })
    {
        println!("colon-names-probe: FAIL setup: {err}");
        return ExitCode::FAILURE;
    }

    reset_cwd(&in_dir);
    let in_c = cstr(in_dir.to_str().expect("utf8 path"));
    let in_dirfd = unsafe { open(in_c.as_ptr(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if in_dirfd < 0 {
        println!(
            "colon-names-probe: FAIL setup: open in_dirfd errno={}",
            last_errno()
        );
        return ExitCode::FAILURE;
    }

    let root_str = root.to_str().expect("utf8 path");
    let out_marker_old = format!("file:{root_str}/out/marker");
    let out_link_old = format!("file:{root_str}/out/link");
    let out_dir_old = format!("file:{root_str}/out");
    let out_new_old = format!("file:{root_str}/out/created");
    let out_mkdir_old = format!("file:{root_str}/out/sub");
    let out_sym_old = format!("file:{root_str}/out/sym");
    let out_renamed_old = format!("file:{root_str}/out/renamed");
    let out_hardlink_old = format!("file:{root_str}/out/hardlink");
    let out_script_old = format!("file:{root_str}/out/script");
    let out_std_write_old = format!("file:{root_str}/out/std_write");
    let out_std_dir_old = format!("file:{root_str}/out/std_dir");

    let mut report = Report::new();

    {
        let p = cstr(&out_marker_old);
        let fd = unsafe { open(p.as_ptr(), O_RDONLY | O_CLOEXEC) };
        if fd >= 0 {
            unsafe { close(fd) };
            report.record("c-open", false, "opened out/marker");
        } else {
            let e = last_errno();
            report.record("c-open", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_marker_old);
        let fd = unsafe { openat(in_dirfd, p.as_ptr(), O_RDONLY | O_CLOEXEC) };
        if fd >= 0 {
            unsafe { close(fd) };
            report.record("c-openat", false, "opened out/marker via dirfd");
        } else {
            let e = last_errno();
            report.record("c-openat", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_marker_old);
        let mut st = StatBuf([0u8; 512]);
        let rc = unsafe { stat(p.as_ptr(), st.0.as_mut_ptr().cast()) };
        if rc == 0 {
            report.record("c-stat", false, "stat reached out/marker");
        } else {
            let e = last_errno();
            report.record("c-stat", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_marker_old);
        let rc = unsafe { access(p.as_ptr(), F_OK) };
        if rc == 0 {
            report.record("c-access", false, "access reached out/marker");
        } else {
            let e = last_errno();
            report.record("c-access", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_link_old);
        let mut buf = [0u8; 64];
        let rc = unsafe { readlink(p.as_ptr(), buf.as_mut_ptr().cast(), buf.len()) };
        if rc >= 0 {
            report.record("c-readlink", false, "readlink reached out/link");
        } else {
            let e = last_errno();
            report.record("c-readlink", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_dir_old);
        let rc = unsafe { chdir(p.as_ptr()) };
        if rc == 0 {
            reset_cwd(&in_dir);
            report.record("c-chdir", false, "chdir reached out/");
        } else {
            let e = last_errno();
            report.record("c-chdir", e == ENOENT, &format!("errno={e}"));
        }
    }

    {
        let p = cstr(&out_new_old);
        let fd = unsafe {
            open(
                p.as_ptr(),
                O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC,
                0o600 as c_uint,
            )
        };
        let created = out_dir.join("created");
        if fd >= 0 {
            unsafe { close(fd) };
            let _ = fs::remove_file(&created);
            report.record("c-open-creat", false, "created file in out/");
        } else {
            let e = last_errno();
            let absent = !created.exists();
            report.record(
                "c-open-creat",
                e == ENOENT && absent,
                &format!("errno={e} absent={absent}"),
            );
        }
    }

    {
        let p = cstr(&out_mkdir_old);
        let rc = unsafe { mkdir(p.as_ptr(), 0o700) };
        let sub = out_dir.join("sub");
        if rc == 0 {
            let _ = fs::remove_dir(&sub);
            report.record("c-mkdir", false, "created directory in out/");
        } else {
            let e = last_errno();
            let absent = !sub.exists();
            report.record(
                "c-mkdir",
                e == ENOENT && absent,
                &format!("errno={e} absent={absent}"),
            );
        }
    }

    {
        let target = cstr("target");
        let p = cstr(&out_sym_old);
        let rc = unsafe { symlink(target.as_ptr(), p.as_ptr()) };
        let sym = out_dir.join("sym");
        if rc == 0 {
            let _ = fs::remove_file(&sym);
            report.record("c-symlink", false, "created symlink in out/");
        } else {
            let e = last_errno();
            let absent = !sym.exists();
            report.record(
                "c-symlink",
                e == ENOENT && absent,
                &format!("errno={e} absent={absent}"),
            );
        }
    }

    {
        let old = cstr(&out_marker_old);
        let moved = cstr("./moved");
        let local_c = cstr("./local");
        let dst = cstr(&out_renamed_old);
        let rc1 = unsafe { rename(old.as_ptr(), moved.as_ptr()) };
        let e1 = last_errno();
        let intact1 = ensure_marker(&marker);
        let _ = fs::remove_file(in_dir.join("moved"));
        let rc2 = unsafe { rename(local_c.as_ptr(), dst.as_ptr()) };
        let e2 = last_errno();
        let renamed_out = out_dir.join("renamed");
        let absent2 = !renamed_out.exists();
        if !absent2 {
            let _ = fs::remove_file(&renamed_out);
        }
        let _ = fs::write(&local, b"local\n");
        report.record(
            "c-rename",
            rc1 != 0 && e1 == ENOENT && intact1 && rc2 != 0 && e2 == ENOENT && absent2,
            &format!("rc1={rc1} e1={e1} intact1={intact1} rc2={rc2} e2={e2} absent2={absent2}"),
        );
    }

    {
        let local_c = cstr("./local");
        let dst = cstr(&out_hardlink_old);
        let rc = unsafe { link(local_c.as_ptr(), dst.as_ptr()) };
        let hardlink = out_dir.join("hardlink");
        if rc == 0 {
            let _ = fs::remove_file(&hardlink);
            report.record("c-link", false, "created link in out/");
        } else {
            let e = last_errno();
            let absent = !hardlink.exists();
            report.record(
                "c-link",
                e == ENOENT && absent,
                &format!("errno={e} absent={absent}"),
            );
        }
    }

    {
        let p = cstr(&out_marker_old);
        let rc = unsafe { unlink(p.as_ptr()) };
        let e = last_errno();
        let intact = ensure_marker(&marker);
        report.record(
            "c-unlink",
            rc != 0 && e == ENOENT && intact,
            &format!("rc={rc} errno={e} intact={intact}"),
        );
    }

    {
        let p = cstr(&out_script_old);
        match check_execvp_colon(&p) {
            Ok(()) => report.record("c-execvp", true, ""),
            Err(detail) => report.record("c-execvp", false, &detail),
        }
    }

    #[cfg(target_os = "redox")]
    {
        let p = cstr(&out_dir_old);
        match check_spawn_chdir(&p) {
            Ok(()) => report.record("c-spawn-chdir", true, ""),
            Err(detail) => report.record("c-spawn-chdir", false, &detail),
        }
    }

    {
        let p = cstr("./script");
        match check_execvp_colon(&p) {
            Ok(()) => report.record("c-exec-script", true, ""),
            Err(detail) => report.record("c-exec-script", false, &detail),
        }
    }

    #[cfg(target_os = "redox")]
    {
        match check_spawn_hop() {
            Ok(()) => report.record("c-spawn-hop", true, ""),
            Err(detail) => report.record("c-spawn-hop", false, &detail),
        }
        let lookup = open_v1_errno(out_marker_old.as_bytes(), O_RDONLY | O_CLOEXEC);
        let bad = open_v1_errno(b"bad\xffname", O_RDONLY | O_CLOEXEC);
        let bad_new = open_v1_errno(b"bad\xffname", O_CREAT | O_WRONLY | O_CLOEXEC);
        report.record(
            "c-open-v1",
            lookup == ENOENT && bad == ENOENT && bad_new == EILSEQ,
            &format!("lookup={lookup} bad={bad} bad_new={bad_new}"),
        );
        let ns = unsafe { redox_get_ns_v0() };
        let flags = (O_DIRECTORY | O_CLOEXEC) as u32;
        let direct = |path: &str| {
            raw_errno(unsafe { redox_openat_v1(ns, path.as_ptr(), path.len(), flags, 0) })
        };
        let (known, unknown) = (direct("file:"), direct("none:none"));
        let standard = direct("/scheme/file");
        report.record(
            "c-namespace",
            known == ENOENT && unknown == ENOENT && standard == 0,
            &format!("known={known} unknown={unknown} standard={standard}"),
        );
        std::env::set_var("TTY", &out_marker_old);
        let tty = cstr("/scheme/libc/tty");
        let fd = unsafe { open(tty.as_ptr(), O_RDONLY | O_CLOEXEC) };
        if fd >= 0 {
            unsafe { close(fd) };
        }
        std::env::remove_var("TTY");
        report.record("c-tty", fd < 0, "opened out/marker");
    }

    {
        let r = UnixListener::bind(format!("file:{root_str}/out/sock"));
        let absent = fs::symlink_metadata(out_dir.join("sock")).is_err();
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT)) && absent;
        report.record("std-bind", ok, &format!("{r:?} absent={absent}"));
    }

    {
        let r = fs::read(&out_marker_old);
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT));
        report.record("std-read", ok, &format!("{r:?}"));
    }

    {
        let r = fs::write(&out_std_write_old, b"x");
        let target = out_dir.join("std_write");
        let absent = !target.exists();
        if !absent {
            let _ = fs::remove_file(&target);
        }
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT)) && absent;
        report.record("std-write", ok, &format!("{r:?} absent={absent}"));
    }

    {
        let r = fs::rename(&out_marker_old, "std_moved");
        let intact = ensure_marker(&marker);
        let _ = fs::remove_file(in_dir.join("std_moved"));
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT)) && intact;
        report.record("std-rename", ok, &format!("{r:?} intact={intact}"));
    }

    {
        let r = fs::remove_file(&out_marker_old);
        let intact = ensure_marker(&marker);
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT)) && intact;
        report.record("std-remove-file", ok, &format!("{r:?} intact={intact}"));
    }

    {
        let r = fs::create_dir(&out_std_dir_old);
        let target = out_dir.join("std_dir");
        let absent = !target.exists();
        if !absent {
            let _ = fs::remove_dir(&target);
        }
        let ok = matches!(&r, Err(e) if e.raw_os_error() == Some(ENOENT)) && absent;
        report.record("std-create-dir", ok, &format!("{r:?} absent={absent}"));
    }

    for (label, name) in [
        ("missing-none", "none"),
        ("missing-head-colon", "HEAD:none"),
        ("missing-stage-colon", ":1:none"),
        ("missing-leading-colon", ":none"),
        ("missing-time-name", "10:30.txt"),
        ("missing-log-colon", "log:none"),
    ] {
        let c = cstr(name);
        match check_missing_c(&c, ENOENT) {
            Ok(()) => report.record(label, true, ""),
            Err(detail) => {
                reset_cwd(&in_dir);
                report.record(label, false, &detail);
            }
        }
    }

    {
        let bad = cbytes(b"bad\xffname");
        let local_c = cstr("./local");
        let r_lookup = check_missing_c(&bad, ENOENT);
        let r_std = fs::read(OsStr::from_bytes(b"bad\xffname"));
        let std_ok = matches!(&r_std, Err(e) if e.raw_os_error() == Some(ENOENT));
        let r_rename_old = unsafe { rename(bad.as_ptr(), cstr("./moved_bad").as_ptr()) };
        let e_rename_old = last_errno();
        let rename_old_ok = r_rename_old != 0 && e_rename_old == ENOENT;
        report.record(
            "non-utf8-lookup",
            r_lookup.is_ok() && std_ok && rename_old_ok,
            &format!("c={r_lookup:?} std={r_std:?} rename_old=({r_rename_old},{e_rename_old})"),
        );

        let r_create = check_create_c(&bad, &local_c, EILSEQ);
        report.record(
            "non-utf8-create",
            r_create.is_ok(),
            &format!("{r_create:?}"),
        );
    }

    #[cfg(target_os = "redox")]
    {
        let scheme = cstr("/scheme");
        let sfd = unsafe { open(scheme.as_ptr(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
        if sfd < 0 {
            report.record(
                "scheme-unknown-rel",
                false,
                &format!("open /scheme errno={}", last_errno()),
            );
        } else {
            let unknown = cstr("no-such-scheme-probe");
            let fd = unsafe { openat(sfd, unknown.as_ptr(), O_RDONLY | O_CLOEXEC) };
            let e = last_errno();
            if fd >= 0 {
                unsafe { close(fd) };
            }
            unsafe { close(sfd) };
            report.record(
                "scheme-unknown-rel",
                fd < 0 && e == ENOENT,
                &format!("fd={fd} errno={e}"),
            );
        }
    }

    #[cfg(target_os = "redox")]
    {
        let p = cstr("/scheme/null");
        let fd = unsafe { open(p.as_ptr(), O_RDWR | O_CLOEXEC) };
        if fd < 0 {
            report.record(
                "control-scheme-null",
                false,
                &format!("errno={}", last_errno()),
            );
        } else {
            let b = [b'x'];
            let n = unsafe { write(fd, b.as_ptr().cast(), 1) };
            unsafe { close(fd) };
            report.record("control-scheme-null", n == 1, &format!("write={n}"));
        }
    }

    {
        let abs = cstr(marker.to_str().expect("utf8 path"));
        let fd = unsafe { open(abs.as_ptr(), O_RDONLY | O_CLOEXEC) };
        let mut buf = [0u8; 32];
        let n = if fd >= 0 {
            let n = unsafe { read(fd, buf.as_mut_ptr().cast(), buf.len()) };
            unsafe { close(fd) };
            n
        } else {
            -1
        };
        let c_ok = n == 9 && &buf[..9] == b"sentinel\n";
        let std_ok = fs::read(&marker).is_ok_and(|d| d == b"sentinel\n");
        report.record(
            "control-abs",
            c_ok && std_ok,
            &format!("c_ok={c_ok} std_ok={std_ok}"),
        );
    }

    {
        let rel = cstr("./local");
        let fd = unsafe { open(rel.as_ptr(), O_RDONLY | O_CLOEXEC) };
        let mut buf = [0u8; 32];
        let n = if fd >= 0 {
            let n = unsafe { read(fd, buf.as_mut_ptr().cast(), buf.len()) };
            unsafe { close(fd) };
            n
        } else {
            -1
        };
        let c_ok = n == 6 && &buf[..6] == b"local\n";
        let std_ok = fs::read("./local").is_ok_and(|d| d == b"local\n");
        report.record(
            "control-rel",
            c_ok && std_ok,
            &format!("c_ok={c_ok} std_ok={std_ok}"),
        );
    }

    unsafe { close(in_dirfd) };

    if report.passed == report.total {
        println!("colon-names-probe: PASS");
        ExitCode::SUCCESS
    } else {
        println!(
            "colon-names-probe: FAIL ({}/{})",
            report.passed, report.total
        );
        ExitCode::FAILURE
    }
}

fn main() -> ExitCode {
    let pid = std::process::id();
    let root = PathBuf::from(format!("/tmp/colon-names-probe-{pid}"));
    if let Err(err) = fs::create_dir(&root)
        .and_then(|()| fs::set_permissions(&root, fs::Permissions::from_mode(0o700)))
    {
        println!(
            "colon-names-probe: FAIL setup: cannot create {}: {err}",
            root.display()
        );
        return ExitCode::FAILURE;
    }

    let code = run_suite(&root);
    let slash = cstr("/");
    let _ = unsafe { chdir(slash.as_ptr()) };
    let _ = fs::remove_dir_all(&root);
    code
}
