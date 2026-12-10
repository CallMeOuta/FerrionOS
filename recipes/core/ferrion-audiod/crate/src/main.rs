//! FerrionOS audio service. Device access is acquired before entering its namespace.
use daemon::SchemeDaemon;
use event::{EventFlags, EventQueue};
use ioslice::IoSlice;
use libredox::{flag, Fd};
use redox_scheme::Socket;
use scheme_utils::ReadinessBased;
use std::sync::{Arc, Mutex};

mod scheme;

const REQUEST_QUEUE_CAPACITY: usize = 16;
const WAKE_DRAIN_BUF_BYTES: usize = 64;
const MAX_WAKE_DRAIN_READS: usize = 64;
const MAX_SCHEME_READ_BATCHES: usize = 64;

event::user_data! {
    enum EventSource {
        Socket,
        Wake,
    }
}

fn open_wake_pipe() -> std::io::Result<(Fd, Fd)> {
    let mut fds = [-1 as libc::c_int; 2];
    if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_NONBLOCK | libc::O_CLOEXEC) } != 0 {
        return Err(std::io::Error::last_os_error());
    }
    assert!(fds[0] >= 0 && fds[1] >= 0);
    Ok((Fd::new(fds[0] as usize), Fd::new(fds[1] as usize)))
}

fn drain_wake(wake_read: &Fd) -> libredox::error::Result<bool> {
    let mut buf = [0u8; WAKE_DRAIN_BUF_BYTES];
    for _ in 0..MAX_WAKE_DRAIN_READS {
        match wake_read.read(&mut buf) {
            Ok(0) => return Err(libredox::error::Error::new(libredox::errno::EPIPE)),
            Ok(_) => {}
            Err(error)
                if error.errno() == libredox::errno::EAGAIN
                    || error.errno() == libredox::errno::EWOULDBLOCK =>
            {
                return Ok(true);
            }
            Err(error) => return Err(error),
        }
    }
    Ok(false)
}

fn drain_requests(
    requests: &mut ReadinessBased<Box<Socket>>,
    scheme: &mut scheme::AudioScheme,
) -> syscall::Result<bool> {
    for _ in 0..MAX_SCHEME_READ_BATCHES {
        let count = requests.read_and_process_requests_with_cancel(scheme, |_, _| {})?;
        if count == 0 {
            return Ok(true);
        }
    }
    Ok(false)
}

fn run(daemon: SchemeDaemon) -> anyhow::Result<()> {
    let event_queue = EventQueue::<EventSource>::new()?;
    let (wake_read, wake_write) = open_wake_pipe()?;
    let hardware = Fd::open("/scheme/audiohw", flag::O_WRONLY | flag::O_CLOEXEC, 0)?;
    let socket = Socket::nonblock()?;
    let test = match std::fs::read_to_string(scheme::TEST_CONFIG) {
        Ok(text) => Some(
            scheme::TestConfig::parse(&text)
                .map_err(|line| anyhow::anyhow!("{}: {line}", scheme::TEST_CONFIG))?,
        ),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
        Err(error) => return Err(anyhow::anyhow!("{}: {error}", scheme::TEST_CONFIG)),
    };
    if test.is_some() {
        eprintln!(
            "ferrion-audiod: test configuration {} applies",
            scheme::TEST_CONFIG
        );
    }
    let state = Arc::new(Mutex::new(scheme::State::new(test)));
    let mut scheme = scheme::AudioScheme(state.clone());
    daemon.ready_sync_scheme(&socket, &mut scheme)?;
    let namespace = libredox::call::mkns(&[IoSlice::new(b"memory"), IoSlice::new(b"rand")])?;
    let previous = libredox::call::setns(namespace)?;
    libredox::call::close(previous)?;
    event_queue.subscribe(socket.inner().raw(), EventSource::Socket, EventFlags::READ)?;
    event_queue.subscribe(wake_read.raw(), EventSource::Wake, EventFlags::READ)?;
    std::thread::spawn(move || {
        let result = (|| -> libredox::error::Result<()> {
            let wake_byte = [1u8; 1];
            loop {
                let samples = state.lock().unwrap().mix();
                match wake_write.write(&wake_byte) {
                    Ok(_) => {}
                    Err(error)
                        if error.errno() == libredox::errno::EAGAIN
                            || error.errno() == libredox::errno::EWOULDBLOCK => {}
                    Err(error) => return Err(error),
                }
                let bytes = unsafe {
                    std::slice::from_raw_parts(
                        samples.as_ptr().cast::<u8>(),
                        std::mem::size_of_val(&samples),
                    )
                };
                let mut offset = 0;
                while offset < bytes.len() {
                    let written = hardware.write(&bytes[offset..])?;
                    if written == 0 {
                        return Err(libredox::error::Error::new(libredox::errno::EIO));
                    }
                    offset += written;
                }
            }
        })();
        if let Err(error) = result {
            eprintln!("ferrion-audiod: device: {error}");
            std::process::exit(1);
        }
    });
    let mut requests = ReadinessBased::new(Box::new(socket), REQUEST_QUEUE_CAPACITY);
    let mut events = event_queue.into_iter();
    loop {
        let wake_drained = drain_wake(&wake_read)?;
        let requests_drained = drain_requests(&mut requests, &mut scheme)?;
        requests.poll_all_requests(&mut scheme)?;
        requests.write_responses()?;
        if !wake_drained || !requests_drained {
            continue;
        }
        match events.next() {
            Some(Ok(_)) => {}
            Some(Err(error)) => return Err(error.into()),
            None => return Ok(()),
        }
    }
}

fn main() {
    SchemeDaemon::new(|daemon| {
        if let Err(error) = run(daemon) {
            eprintln!("ferrion-audiod: {error}");
        }
        std::process::exit(1)
    });
}
