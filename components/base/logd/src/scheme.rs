use std::collections::{BTreeMap, VecDeque};
use std::fs::{File, OpenOptions};
use std::io::{Read, Write};
use std::mem;
use std::os::fd::{FromRawFd, RawFd};
use std::rc::Rc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc::{self, SyncSender};
use std::sync::Arc;

use libredox::protocol::ProcMeta;
use redox_scheme::{CallerCtx, SendFdRequest, Socket};
use scheme_utils::{resource_scheme, FpathWriter, ResourceOpenResult, ResourceSync};
use syscall::data::Stat;
use syscall::error::*;
use syscall::schemev2::NewFdFlags;

const MAX_SINKS: usize = 16;
const MAX_BACKFILL_LINES: usize = 1000;
const MAX_LINE_BYTES: usize = 4096;
const MAX_PENDING_PIDS: usize = 1024;
const MAX_CONTEXT_BYTES: usize = 64;
const MAX_QUEUE_LINES: usize = 1024;

resource_scheme! {
   pub(crate) LogScheme<>;
   type SchemeData = LogSchemeData;

   pub(crate) enum LogResource {
       SchemeRoot(SchemeRoot),
       AddSink(AddSink),
       Log(Log),
   }
}

pub struct LogSchemeData {
    socket: Rc<Socket>,
    kernel_debug: File,
    output_tx: SyncSender<OutputCmd>,
    proc_creds_cap: libredox::Fd,
    sink_count: Arc<AtomicUsize>,
    dropped_lines: Arc<AtomicUsize>,
}

enum OutputCmd {
    Log(Vec<u8>),
    AddSink(usize),
}

fn get_euid_from_pid(cap_fd: &libredox::Fd, target_pid: usize) -> Option<u32> {
    let mut buffer = [0u8; core::mem::size_of::<ProcMeta>()];
    libredox::call::get_proc_credentials(cap_fd.raw(), target_pid, &mut buffer).ok()?;
    let meta = unsafe { core::ptr::read_unaligned(buffer.as_ptr().cast::<ProcMeta>()) };
    Some(meta.euid)
}

fn sanitize_context(path: &str) -> Box<str> {
    let mut out = String::with_capacity(path.len().min(MAX_CONTEXT_BYTES));
    for ch in path.chars() {
        let mapped = if ch.is_ascii_graphic() || ch == ' ' {
            if ch == '[' || ch == ']' {
                '_'
            } else {
                ch
            }
        } else {
            '_'
        };
        if out.len() + mapped.len_utf8() > MAX_CONTEXT_BYTES {
            break;
        }
        out.push(mapped);
    }
    out.into_boxed_str()
}

fn format_sender_prefix(pid: usize, euid: Option<u32>, context: &str) -> String {
    match (euid, context.is_empty()) {
        (Some(uid), true) => format!("pid={pid} uid={uid}"),
        (None, true) => format!("pid={pid} uid=?"),
        (Some(uid), false) => format!("pid={pid} uid={uid} [{context}]"),
        (None, false) => format!("pid={pid} uid=? [{context}]"),
    }
}

impl LogSchemeData {
    pub fn new(socket: Rc<Socket>) -> Self {
        let kernel_debug = OpenOptions::new()
            .write(true)
            .open("/scheme/debug")
            .unwrap();

        let proc_creds_fd: usize = std::env::var("PROC_CREDS_CAP_FD")
            .ok()
            .and_then(|v| {
                unsafe { std::env::remove_var("PROC_CREDS_CAP_FD") };
                v.parse().ok()
            })
            .expect("logd: missing PROC_CREDS_CAP_FD");
        libredox::call::fcntl(
            proc_creds_fd,
            libredox::flag::F_SETFD as usize,
            libredox::flag::O_CLOEXEC as usize,
        )
        .expect("logd: failed to set FD_CLOEXEC on PROC_CREDS_CAP_FD");
        let proc_creds_cap = libredox::Fd::new(proc_creds_fd);

        let mut kernel_sys_log = std::fs::File::open("/scheme/sys/log").unwrap();

        let (output_tx, output_rx) = mpsc::sync_channel::<OutputCmd>(MAX_QUEUE_LINES);
        let sink_count = Arc::new(AtomicUsize::new(0));
        let dropped_lines = Arc::new(AtomicUsize::new(0));

        std::thread::spawn(move || {
            let mut files: Vec<File> = vec![];
            let mut logs = VecDeque::new();
            for cmd in output_rx {
                match cmd {
                    OutputCmd::Log(line) => {
                        for file in &mut files {
                            let _ = file.write(&line);
                            let _ = file.flush();
                        }
                        logs.push_back(line);
                        // Keep a limited amount of logs for backfilling to bound memory usage
                        while logs.len() > MAX_BACKFILL_LINES {
                            logs.pop_front();
                        }
                    }
                    OutputCmd::AddSink(log_fd) => {
                        let mut file = unsafe { File::from_raw_fd(log_fd as RawFd) };
                        for line in &logs {
                            let _ = file.write(line);
                            let _ = file.flush();
                        }

                        files.push(file)
                    }
                }
            }
        });

        let output_tx2 = output_tx.clone();
        let dropped_lines2 = dropped_lines.clone();
        std::thread::spawn(move || {
            let mut handle_buf = vec![];
            let mut buf = [0; 4096];
            buf[.."kernel: ".len()].copy_from_slice(b"kernel: ");
            loop {
                let n = kernel_sys_log.read(&mut buf["kernel: ".len()..]).unwrap();
                if n == 0 {
                    // FIXME currently possible as /scheme/log/kernel presents a snapshot of the log queue
                    break;
                }
                Self::write_logs(
                    &output_tx2,
                    &dropped_lines2,
                    &mut handle_buf,
                    "kernel",
                    &buf[.."kernel: ".len() + n],
                    None,
                );
            }
        });

        LogSchemeData {
            socket,
            kernel_debug,
            output_tx,
            proc_creds_cap,
            sink_count,
            dropped_lines,
        }
    }

    fn send_log_line(
        output_tx: &SyncSender<OutputCmd>,
        dropped_lines: &AtomicUsize,
        line: Vec<u8>,
    ) {
        let dropped = dropped_lines.swap(0, Ordering::Relaxed);
        if dropped > 0 {
            let notice = format!("logd: dropped {dropped} lines\r\n").into_bytes();
            if output_tx.try_send(OutputCmd::Log(notice)).is_err() {
                dropped_lines.fetch_add(dropped.saturating_add(1), Ordering::Relaxed);
                return;
            }
        }
        if output_tx.try_send(OutputCmd::Log(line)).is_err() {
            dropped_lines.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn write_logs(
        output_tx: &SyncSender<OutputCmd>,
        dropped_lines: &AtomicUsize,
        handle_buf: &mut Vec<u8>,
        context: &str,
        buf: &[u8],
        mut kernel_debug: Option<&mut File>,
    ) {
        let mut i = 0;
        while i < buf.len() {
            let b = buf[i];

            if handle_buf.is_empty() && !context.is_empty() {
                handle_buf.extend_from_slice(context.as_bytes());
                handle_buf.extend_from_slice(b": ");
            }

            handle_buf.push(b);

            if b == b'\n' || handle_buf.len() >= MAX_LINE_BYTES {
                if b != b'\n' {
                    handle_buf.push(b'\n');
                }
                if let Some(kernel_debug) = kernel_debug.as_mut() {
                    // Writing to the kernel debug log never blocks
                    let _ = kernel_debug.write(handle_buf);
                    let _ = kernel_debug.flush();
                }

                // fbbootlogd requires \r\n
                handle_buf.pop();
                handle_buf.extend(b"\r\n");

                Self::send_log_line(output_tx, dropped_lines, mem::take(handle_buf));
            }

            i += 1;
        }
    }
}

#[derive(Debug)]
pub(crate) struct SchemeRoot;

impl ResourceSync for SchemeRoot {
    type ResourceEnum = LogResource;
    type SchemeData = LogSchemeData;

    fn openat<'a>(
        &mut self,
        scheme_data: &mut Self::SchemeData,
        path: &str,
        _flags: usize,
        _fcntl_flags: u32,
        ctx: &CallerCtx,
    ) -> Result<ResourceOpenResult<Self::ResourceEnum>> {
        if path == "add_sink" {
            return Err(Error::new(ENOENT));
        }

        let is_root = get_euid_from_pid(&scheme_data.proc_creds_cap, ctx.pid) == Some(0);
        let data = LogResource::Log(Log {
            context: sanitize_context(path),
            is_root,
            bufs: BTreeMap::new(),
        });

        Ok(ResourceOpenResult::ThisScheme {
            data,
            flags: NewFdFlags::empty(),
        })
    }
}

#[derive(Debug)]
pub(crate) struct AddSink;

impl ResourceSync for AddSink {
    type ResourceEnum = LogResource;
    type SchemeData = LogSchemeData;

    fn on_sendfd(
        &mut self,
        scheme_data: &mut Self::SchemeData,
        sendfd_request: &SendFdRequest,
    ) -> Result<usize> {
        let current = scheme_data.sink_count.load(Ordering::Relaxed);
        if current >= MAX_SINKS {
            return Err(Error::new(ENOSPC));
        }
        let mut new_fd = usize::MAX;
        if let Err(e) = sendfd_request.obtain_fd(
            &scheme_data.socket,
            syscall::FobtainFdFlags::CLOEXEC,
            std::slice::from_mut(&mut new_fd),
        ) {
            return Err(e);
        }
        if scheme_data
            .output_tx
            .send(OutputCmd::AddSink(new_fd))
            .is_err()
        {
            let _ = libredox::call::close(new_fd);
            return Err(Error::new(EPIPE));
        }
        scheme_data.sink_count.store(current + 1, Ordering::Relaxed);

        Ok(1)
    }

    fn fpath(&mut self, _scheme_data: &mut Self::SchemeData, w: &mut FpathWriter) -> Result<()> {
        w.push_str("log-sink-authority");
        Ok(())
    }
}

#[derive(Debug)]
struct Log {
    context: Box<str>,
    is_root: bool,
    bufs: BTreeMap<usize, Vec<u8>>,
}

impl ResourceSync for Log {
    type ResourceEnum = LogResource;
    type SchemeData = LogSchemeData;

    fn read(
        &mut self,
        _scheme_data: &mut Self::SchemeData,
        _buf: &mut [u8],
        _offset: u64,
        _fcntl_flags: u32,
    ) -> Result<usize> {
        Ok(0)
    }

    fn write_with_ctx(
        &mut self,
        scheme_data: &mut Self::SchemeData,
        buf: &[u8],
        _offset: u64,
        _fcntl_flags: u32,
        ctx_do_not_use: &CallerCtx,
    ) -> Result<usize> {
        // FIXME remove CallerCtx usage
        let pid = ctx_do_not_use.pid;
        if !self.bufs.contains_key(&pid) {
            if self.bufs.len() >= MAX_PENDING_PIDS {
                let _ = self.bufs.pop_first();
            }
            self.bufs.insert(pid, Vec::new());
        }
        let handle_buf = self.bufs.get_mut(&pid).expect("writer buf inserted");
        let euid = get_euid_from_pid(&scheme_data.proc_creds_cap, pid);
        let prefix = format_sender_prefix(pid, euid, &self.context);

        LogSchemeData::write_logs(
            &scheme_data.output_tx,
            &scheme_data.dropped_lines,
            handle_buf,
            &prefix,
            buf,
            Some(&mut scheme_data.kernel_debug),
        );

        Ok(buf.len())
    }

    fn fstat(&mut self, scheme_data: &mut Self::SchemeData, stat: &mut Stat) -> Result<()> {
        stat.st_mode = syscall::MODE_CHR | 0o622;
        stat.st_size = if self.is_root {
            scheme_data.sink_count.load(Ordering::Relaxed) as u64
        } else {
            0
        };
        Ok(())
    }

    fn fcntl(
        &mut self,
        _scheme_data: &mut Self::SchemeData,
        _cmd: usize,
        _arg: usize,
    ) -> Result<usize> {
        Ok(0)
    }

    fn fpath(&mut self, _scheme_data: &mut Self::SchemeData, w: &mut FpathWriter) -> Result<()> {
        w.push_str(&self.context);
        Ok(())
    }

    fn fsync(&mut self, _scheme_data: &mut Self::SchemeData) -> Result<()> {
        //TODO: flush remaining data?

        Ok(())
    }
}
