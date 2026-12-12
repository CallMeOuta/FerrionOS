use std::collections::BTreeMap;
use std::ffi::OsString;
use std::os::fd::{FromRawFd, OwnedFd, RawFd};
use std::path::Path;
use std::{env, fs, io};

use libredox::flag::{O_RDONLY, O_WRONLY};

use crate::scheduler::Scheduler;
use crate::unit::{UnitId, UnitStore};

mod scheduler;
mod script;
mod service;
mod unit;

fn switch_stdio(stdio: &str) -> io::Result<()> {
    let stdin = libredox::Fd::open(stdio, O_RDONLY, 0)?;
    let stdout = libredox::Fd::open(stdio, O_WRONLY, 0)?;
    let stderr = libredox::Fd::open(stdio, O_WRONLY, 0)?;

    stdin.dup2(0)?;
    stdout.dup2(1)?;
    stderr.dup2(2)?;

    Ok(())
}

fn take_init_cap_fd(var: &str) -> Option<RawFd> {
    match env::var(var) {
        Ok(val) => {
            unsafe { env::remove_var(var) };
            match val.parse::<RawFd>() {
                Ok(fd) if fd >= 0 => {
                    if unsafe { libc::fcntl(fd, libc::F_SETFD, libc::FD_CLOEXEC) } == -1 {
                        eprintln!("init: failed to set FD_CLOEXEC on {var}");
                        unsafe { libc::close(fd) };
                        None
                    } else {
                        Some(fd)
                    }
                }
                _ => {
                    eprintln!("init: invalid {var}={val:?}");
                    None
                }
            }
        }
        Err(_) => None,
    }
}

struct InitConfig {
    log_debug: bool,
    skip_cmd: Vec<String>,
    envs: BTreeMap<String, OsString>,
    cwd: OsString,
    pty_authority_fd: Option<RawFd>,
    log_sink_authority_fd: Option<RawFd>,
    proc_creds_cap_fd: Option<RawFd>,
    dma_quarantine_cap_fd: Option<OwnedFd>,
}

impl InitConfig {
    fn new() -> Self {
        let log_level = env::var("INIT_LOG_LEVEL").unwrap_or("INFO".into());
        let log_debug = matches!(log_level.as_str(), "DEBUG" | "TRACE");
        let skip_cmd: Vec<String> = match env::var("INIT_SKIP") {
            Ok(v) if !v.is_empty() => v.split(',').map(|s| s.to_string()).collect(),
            _ => Vec::new(),
        };
        let pty_authority_fd = take_init_cap_fd("INIT_PTY_AUTHORITY");
        let proc_creds_cap_fd = take_init_cap_fd("INIT_PROC_CREDS_CAP");
        let dma_quarantine_cap_fd = take_init_cap_fd("INIT_DMA_QUARANTINE_CAP")
            .map(|fd| unsafe { OwnedFd::from_raw_fd(fd) });

        Self {
            log_debug,
            skip_cmd,
            envs: BTreeMap::from([("RUST_BACKTRACE".to_owned(), "1".into())]),
            cwd: "/scheme/initfs".into(),
            pty_authority_fd,
            log_sink_authority_fd: None,
            proc_creds_cap_fd,
            dma_quarantine_cap_fd,
        }
    }
}

fn switch_root(
    unit_store: &mut UnitStore,
    config: &mut InitConfig,
    prefix: &Path,
    etcdir: &Path,
    cwd: &Path,
) {
    eprintln!(
        "init: switchroot to {} {}",
        prefix.display(),
        etcdir.display()
    );

    config
        .envs
        .insert("PATH".to_owned(), prefix.join("bin").into_os_string());
    config.envs.insert(
        "LD_LIBRARY_PATH".to_owned(),
        prefix.join("lib").into_os_string(),
    );
    config.cwd = cwd.to_path_buf().into_os_string();

    unit_store.config_dirs = vec![prefix.join("lib").join("init.d"), etcdir.join("init.d")];

    let env_dirs = &[
        prefix.join("lib").join("environment.d"),
        etcdir.join("environment.d"),
    ];
    match config::config_for_dirs(env_dirs) {
        Ok(files) => {
            for file in files {
                match fs::read_to_string(&file) {
                    Ok(envs) => {
                        for env in envs.lines() {
                            if env.is_empty() || env.starts_with("#") {
                                continue;
                            }
                            let Some((key, value)) = env.split_once('=') else {
                                eprintln!(
                                    "init: failed to parse env line from {}: {env:?}",
                                    file.display(),
                                );
                                continue;
                            };
                            config
                                .envs
                                .insert(key.to_owned().into(), value.to_owned().into());
                        }
                    }
                    Err(err) => {
                        eprintln!(
                            "init: failed to read environment from {}: {err}",
                            file.display(),
                        );
                    }
                }
            }
        }
        Err(err) => {
            eprintln!(
                "init: failed to read environments from {}: {err}",
                env_dirs
                    .iter()
                    .map(|dir| dir.display().to_string())
                    .collect::<Vec<_>>()
                    .join(", ")
            );
        }
    }
}

fn main() {
    let mut init_config = InitConfig::new();
    let mut unit_store = UnitStore::new();
    let mut scheduler = Scheduler::new();

    switch_root(
        &mut unit_store,
        &mut init_config,
        Path::new("/scheme/initfs"),
        Path::new("/scheme/initfs/etc"),
        Path::new("/scheme/initfs"),
    );

    // Start logd first such that we can pass /scheme/log as stdio to all other services
    scheduler
        .schedule_start_and_report_errors(&mut unit_store, UnitId("00_logd.service".to_owned()));
    scheduler.step(&mut unit_store, &mut init_config);
    if let Err(err) = switch_stdio("/scheme/log") {
        eprintln!("init: failed to switch stdio to '/scheme/log': {err}");
    }

    let runtime_target = UnitId("00_runtime.target".to_owned());
    scheduler.schedule_start_and_report_errors(&mut unit_store, runtime_target.clone());
    unit_store.set_runtime_target(runtime_target);

    scheduler
        .schedule_start_and_report_errors(&mut unit_store, UnitId("90_initfs.target".to_owned()));
    scheduler.step(&mut unit_store, &mut init_config);
    drop(init_config.dma_quarantine_cap_fd.take());

    match libredox::call::getns().and_then(|ns| {
        libredox::call::call_wo(
            ns,
            b"/scheme/initfs",
            syscall::CallFlags::STD_FS,
            &syscall::StdFsCallMeta::new(syscall::StdFsCallKind::Unlinkat, 0, 0),
        )
    }) {
        Ok(_) => eprintln!("init: sealed /scheme/initfs"),
        Err(err) => eprintln!("init: failed to seal /scheme/initfs: {err}"),
    }

    switch_root(
        &mut unit_store,
        &mut init_config,
        Path::new("/usr"),
        Path::new("/etc"),
        Path::new("/"),
    );
    {
        // FIXME introduce multi-user.target unit and replace the config dir iteration
        // scheduler.schedule_start_and_report_errors(&mut unit_store, UnitId("multi-user.target".to_owned()));

        let entries = match config::config_for_dirs(&unit_store.config_dirs) {
            Ok(entries) => entries,
            Err(err) => {
                eprintln!(
                    "init: failed to read configs from {}: {err}",
                    unit_store
                        .config_dirs
                        .iter()
                        .map(|dir| dir.display().to_string())
                        .collect::<Vec<_>>()
                        .join(", ")
                );
                return;
            }
        };
        for entry in entries {
            if entry.file_name().unwrap().to_str().unwrap().contains('@') {
                continue;
            }

            scheduler.schedule_start_and_report_errors(
                &mut unit_store,
                UnitId(entry.file_name().unwrap().to_str().unwrap().to_owned()),
            );
        }
    };

    scheduler.step(&mut unit_store, &mut init_config);

    if let Some(fd) = init_config.pty_authority_fd.take() {
        unsafe { libc::close(fd) };
    }
    if let Some(fd) = init_config.log_sink_authority_fd.take() {
        unsafe { libc::close(fd) };
    }
    if let Some(fd) = init_config.proc_creds_cap_fd.take() {
        unsafe { libc::close(fd) };
    }

    libredox::call::setrens(0, 0).expect("init: failed to enter null namespace");

    loop {
        let mut status = 0;
        libredox::call::waitpid(usize::MAX, &mut status, 0).unwrap();
    }
}
