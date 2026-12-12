use std::collections::{BTreeMap, BTreeSet};
use std::ffi::OsString;
use std::io::Read;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::process::CommandExt;
use std::process::Command;
use std::time::{Duration, Instant};
use std::{env, io};

use serde::Deserialize;

use crate::script::subst_env;

pub const MAX_READY_TIMEOUT_MS: u64 = 60_000;
const NOTIFY_POLL_SLICE_MS: i32 = 250;
const NOTIFY_POLL_SLACK_ITERS: usize = 16;
const MAX_SCHEME_READY_EINTR: usize = 64;

#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Service {
    pub cmd: String,
    #[serde(default)]
    pub args: Vec<String>,
    #[serde(default)]
    pub envs: BTreeMap<String, String>,
    #[serde(default)]
    pub inherit_envs: BTreeSet<String>,
    #[serde(rename = "type")]
    pub type_: ServiceType,
    #[serde(default)]
    pub priority: Option<i32>,
    /// The hardware right (FerrionOS lockdown, S13): the service may open `irq`, `serio`,
    /// `kernel.acpi`, `pci` and `acpi`, map physical memory and use I/O ports, and what it starts
    /// inherits the right. Only drivers and the driver managers set it; every other service,
    /// root's included, starts without it.
    #[serde(default)]
    pub hardware: bool,
    #[serde(default)]
    pub ready_timeout_ms: Option<u64>,
    #[serde(default)]
    pub pty_authority: bool,
    #[serde(default)]
    pub log_sink_provider: bool,
    #[serde(default)]
    pub log_sink_authority: bool,
    #[serde(default)]
    pub proc_creds_capability: bool,
    #[serde(default)]
    pub dma_quarantine_capability: bool,
}

#[derive(Clone, Debug, Default, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ServiceType {
    #[default]
    Notify,
    Scheme(String),
    Oneshot,
    OneshotAsync,
}

impl Service {
    pub fn validate(&self) -> Result<(), String> {
        if let Some(ms) = self.ready_timeout_ms {
            if !matches!(self.type_, ServiceType::Notify) {
                return Err("ready_timeout_ms is only valid for notify services".to_owned());
            }
            if ms == 0 || ms > MAX_READY_TIMEOUT_MS {
                return Err(format!(
                    "ready_timeout_ms {ms} out of bounds (1..={MAX_READY_TIMEOUT_MS})"
                ));
            }
        }
        if self.dma_quarantine_capability
            && (self.cmd != "hwd" || !self.hardware || !matches!(self.type_, ServiceType::Notify))
        {
            return Err("dma_quarantine_capability requires the hardware manager".to_owned());
        }
        if self.log_sink_provider && !matches!(self.type_, ServiceType::Scheme(_)) {
            return Err("log_sink_provider is only valid for scheme services".to_owned());
        }
        Ok(())
    }

    pub fn spawn(
        &self,
        base_envs: &BTreeMap<String, OsString>,
        pty_authority_fd: &mut Option<RawFd>,
        log_sink_authority_fd: &mut Option<RawFd>,
        proc_creds_cap_fd: Option<RawFd>,
        dma_quarantine_cap: Option<OwnedFd>,
    ) {
        let mut command = Command::new(&self.cmd);
        command.args(self.args.iter().map(|arg| subst_env(arg)));
        command.env_clear();
        for env in &self.inherit_envs {
            if let Some(value) = env::var_os(env) {
                command.env(env, value);
            }
        }
        command.envs(base_envs).envs(&self.envs);
        if !self.hardware {
            daemon::without_hardware(&mut command);
        }

        let (mut read_pipe, write_pipe) = io::pipe().unwrap();
        unsafe { pass_fd(&mut command, "INIT_NOTIFY", write_pipe.as_raw_fd()) };

        let handed_pty_authority = if self.pty_authority {
            let taken = pty_authority_fd.take();
            if let Some(fd) = taken {
                unsafe { pass_fd(&mut command, "PTY_AUTHORITY_FD", fd) };
            }
            taken
        } else {
            None
        };

        let handed_log_sink_authority = if self.log_sink_authority {
            let taken = log_sink_authority_fd.take();
            if let Some(fd) = taken {
                unsafe { pass_fd(&mut command, "LOG_SINK_AUTHORITY_FD", fd) };
            }
            taken
        } else {
            None
        };

        if self.proc_creds_capability {
            if let Some(fd) = proc_creds_cap_fd {
                unsafe { pass_fd(&mut command, "PROC_CREDS_CAP_FD", fd) };
            }
        }
        command.env_remove("DMA_QUARANTINE_CAP_FD");
        if let Some(cap) = &dma_quarantine_cap {
            unsafe { pass_fd(&mut command, "DMA_QUARANTINE_CAP_FD", cap.as_raw_fd()) };
        }

        if let Some(priority) = self.priority {
            unsafe {
                command.pre_exec(move || {
                    if libc::setpriority(libc::PRIO_PROCESS, 0, priority) == -1 {
                        Err(io::Error::last_os_error())
                    } else {
                        Ok(())
                    }
                });
            }
        }

        let mut child = match command.spawn() {
            Ok(child) => child,
            Err(err) => {
                if let Some(fd) = handed_pty_authority {
                    unsafe { libc::close(fd) };
                }
                if let Some(fd) = handed_log_sink_authority {
                    unsafe { libc::close(fd) };
                }
                eprintln!("init: failed to execute {:?}: {}", command, err);
                return;
            }
        };
        drop(dma_quarantine_cap);
        drop(write_pipe);
        if let Some(fd) = handed_pty_authority {
            unsafe { libc::close(fd) };
        }
        if let Some(fd) = handed_log_sink_authority {
            unsafe { libc::close(fd) };
        }

        match &self.type_ {
            ServiceType::Notify => match self.ready_timeout_ms {
                Some(timeout_ms) => wait_for_notify_bounded(&mut read_pipe, &command, timeout_ms),
                None => match read_pipe.read_exact(&mut [0]) {
                    Ok(()) => {}
                    Err(err) if err.kind() == io::ErrorKind::UnexpectedEof => {
                        eprintln!("init: {command:?} exited without notifying readiness");
                    }
                    Err(err) => {
                        eprintln!("init: failed to wait for {command:?}: {err}");
                    }
                },
            },
            ServiceType::Scheme(scheme) => {
                let mut new_fds = [usize::MAX; 2];
                let mut received = 0usize;

                for _ in 0..MAX_SCHEME_READY_EINTR {
                    match libredox::call::call_ro(
                        read_pipe.as_raw_fd() as usize,
                        unsafe { plain::as_mut_bytes(&mut new_fds[..]) },
                        syscall::CallFlags::FD | syscall::CallFlags::FD_UPPER,
                        &[],
                    ) {
                        Err(err) if err.is_interrupt() => continue,
                        Ok(0) => {
                            eprintln!("init: {command:?} exited without notifying readiness");
                            return;
                        }
                        Ok(n @ (1 | 2)) => {
                            received = n;
                            break;
                        }
                        Ok(n) => {
                            eprintln!("init: incorrect amount of fds {n} returned");
                            return;
                        }
                        Err(err) => {
                            eprintln!("init: failed to wait for {command:?}: {err}");
                            return;
                        }
                    }
                }

                if received == 0 {
                    eprintln!("init: {command:?} interrupted too many times waiting for readiness");
                    return;
                }

                if received == 2 {
                    let extra_fd = new_fds[1];
                    if self.log_sink_provider && log_sink_authority_fd.is_none() {
                        let lower = libredox::call::dup(extra_fd, &[]);
                        let _ = libredox::call::close(extra_fd);
                        match lower {
                            Ok(fd) if fd <= RawFd::MAX as usize => {
                                let raw = fd as RawFd;
                                if unsafe { libc::fcntl(raw, libc::F_SETFD, libc::FD_CLOEXEC) }
                                    == -1
                                {
                                    eprintln!(
                                        "init: failed to set FD_CLOEXEC on log sink capability"
                                    );
                                    unsafe { libc::close(raw) };
                                } else {
                                    *log_sink_authority_fd = Some(raw);
                                }
                            }
                            Ok(fd) => {
                                let _ = libredox::call::close(fd);
                            }
                            Err(err) => {
                                eprintln!("init: failed to duplicate log sink capability: {err}");
                            }
                        }
                    } else {
                        let _ = libredox::call::close(extra_fd);
                    }
                }

                let current_namespace_fd = libredox::call::getns().expect("TODO");
                libredox::call::register_scheme_to_ns(current_namespace_fd, scheme, new_fds[0])
                    .expect("TODO");
            }
            ServiceType::Oneshot => {
                drop(read_pipe);
                match child.wait() {
                    Ok(exit_status) => {
                        if !exit_status.success() {
                            eprintln!("init: {command:?} failed with {exit_status}");
                        }
                    }
                    Err(err) => {
                        eprintln!("init: failed to wait for {:?}: {}", command, err)
                    }
                }
            }
            ServiceType::OneshotAsync => {}
        }
    }
}

fn wait_for_notify_bounded(read_pipe: &mut io::PipeReader, command: &Command, timeout_ms: u64) {
    assert!((1..=MAX_READY_TIMEOUT_MS).contains(&timeout_ms));
    let max_iters = ((timeout_ms.div_ceil(NOTIFY_POLL_SLICE_MS as u64)) as usize)
        .saturating_add(NOTIFY_POLL_SLACK_ITERS);
    let deadline = Instant::now() + Duration::from_millis(timeout_ms);
    let mut pfd = libc::pollfd {
        fd: read_pipe.as_raw_fd(),
        events: libc::POLLIN,
        revents: 0,
    };
    for _ in 0..max_iters {
        let now = Instant::now();
        if now >= deadline {
            break;
        }
        let remaining_ms = deadline.duration_since(now).as_millis();
        let slice_ms = remaining_ms.min(NOTIFY_POLL_SLICE_MS as u128).max(1) as i32;
        pfd.revents = 0;
        let rc = unsafe { libc::poll(&mut pfd, 1, slice_ms) };
        if rc < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            eprintln!("init: failed to wait for {command:?}: {err}");
            return;
        }
        if rc == 0 {
            continue;
        }
        match read_pipe.read_exact(&mut [0]) {
            Ok(()) => return,
            Err(err) if err.kind() == io::ErrorKind::UnexpectedEof => {
                eprintln!("init: {command:?} exited without notifying readiness");
                return;
            }
            Err(err) => {
                eprintln!("init: failed to wait for {command:?}: {err}");
                return;
            }
        }
    }
    eprintln!("init: {command:?} timed out after {timeout_ms}ms waiting for readiness");
}

unsafe fn pass_fd(cmd: &mut Command, env: &str, fd: RawFd) {
    cmd.env(env, format!("{}", fd));
    unsafe {
        cmd.pre_exec(move || {
            // Pass notify pipe to child
            if libc::fcntl(fd, libc::F_SETFD, 0) == -1 {
                Err(io::Error::last_os_error())
            } else {
                Ok(())
            }
        });
    }
}
