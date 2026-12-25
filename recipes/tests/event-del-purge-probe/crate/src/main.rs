use std::io;
use std::mem;
use std::process::exit;
use std::ptr;

use redox_scheme::scheme::{SchemeState, SchemeSync};
use redox_scheme::{CallerCtx, OpenResult, RequestKind, Response, SignalBehavior, Socket};
use syscall::error::{Error, Result, EACCES, EIO, ENODEV, ENOENT};
use syscall::flag::EventFlags;
use syscall::schemev2::NewFdFlags;

const ROOT_ID: usize = 1;
const DEL_FAIL_ID: usize = 2;
const MOD_FAIL_ID: usize = 3;
const GONE_ID: usize = 4;
const ROUNDS: usize = 10;
const MAX_DRAIN: usize = 8;
const MAX_SERVER_REQUESTS: usize = 4096;
const S1_TAG: u64 = 0x1111;
const S3_ADD_TAG: u64 = 0x3333;
const S3_MOD_TAG: u64 = 0x4444;

enum ServeEnd {
    Closed,
    BoundReached,
    Failed(Error),
}

enum Outcome {
    Exited(i32),
    Signaled(i32),
    ServerFailed,
}

struct ProbeScheme {
    post_after_call: Option<usize>,
}

impl SchemeSync for ProbeScheme {
    fn scheme_root(&mut self) -> Result<usize> {
        Ok(ROOT_ID)
    }

    fn openat(
        &mut self,
        dirfd: usize,
        path: &str,
        _flags: usize,
        _fcntl_flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<OpenResult> {
        if dirfd != ROOT_ID {
            return Err(Error::new(EACCES));
        }
        let number = match path {
            "del_fail" => DEL_FAIL_ID,
            "mod_fail" => MOD_FAIL_ID,
            "gone" => GONE_ID,
            _ => return Err(Error::new(ENOENT)),
        };
        Ok(OpenResult::ThisScheme {
            number,
            flags: NewFdFlags::empty(),
        })
    }

    fn fevent(&mut self, id: usize, flags: EventFlags, _ctx: &CallerCtx) -> Result<EventFlags> {
        match id {
            GONE_ID => Err(Error::new(ENODEV)),
            DEL_FAIL_ID => {
                if flags.is_empty() {
                    Err(Error::new(EIO))
                } else {
                    Ok(EventFlags::EVENT_READ)
                }
            }
            MOD_FAIL_ID => {
                if flags.is_empty() {
                    Ok(EventFlags::empty())
                } else if flags.contains(EventFlags::EVENT_WRITE) {
                    Err(Error::new(EIO))
                } else {
                    Ok(EventFlags::EVENT_READ)
                }
            }
            _ => Err(Error::new(ENOENT)),
        }
    }

    fn write(
        &mut self,
        id: usize,
        buf: &[u8],
        _offset: u64,
        _flags: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        match id {
            DEL_FAIL_ID | MOD_FAIL_ID => {
                self.post_after_call = Some(id);
                Ok(buf.len())
            }
            _ => Err(Error::new(ENOENT)),
        }
    }
}

fn serve(socket: Socket) -> ServeEnd {
    let mut scheme = ProbeScheme {
        post_after_call: None,
    };
    let mut state = SchemeState::new();
    for _ in 0..MAX_SERVER_REQUESTS {
        let request = match socket.next_request(SignalBehavior::Restart) {
            Ok(Some(request)) => request,
            Ok(None) => return ServeEnd::Closed,
            Err(err) => return ServeEnd::Failed(err),
        };
        match request.kind() {
            RequestKind::Call(call) => {
                let response = call.handle_sync(&mut scheme, &mut state);
                if let Some(id) = scheme.post_after_call.take() {
                    let fevent_response = Response::post_fevent(id, EventFlags::EVENT_READ.bits());
                    if let Err(err) =
                        socket.write_response(fevent_response, SignalBehavior::Restart)
                    {
                        return ServeEnd::Failed(err);
                    }
                }
                if let Err(err) = socket.write_response(response, SignalBehavior::Restart) {
                    return ServeEnd::Failed(err);
                }
            }
            RequestKind::OnClose { id } if id == ROOT_ID => {
                return ServeEnd::Closed;
            }
            _ => {}
        }
    }
    ServeEnd::BoundReached
}

fn make_epoll_event(events: u32, tag: u64) -> libc::epoll_event {
    let mut ev: libc::epoll_event = unsafe { mem::zeroed() };
    ev.events = events;
    ev.u64 = tag;
    ev
}

fn trigger_server_event(fd: i32) -> bool {
    let byte = [1u8; 1];
    let rc = unsafe { libc::write(fd, byte.as_ptr().cast(), byte.len()) };
    rc == 1
}

fn run_s1_round(cap: usize) -> (bool, bool) {
    let epfd = unsafe { libc::epoll_create1(0) };
    if epfd < 0 {
        return (false, false);
    }
    let fd = match libredox::call::openat(cap, "del_fail", libc::O_RDWR, 0) {
        Ok(fd) => fd as i32,
        Err(_) => {
            unsafe { libc::close(epfd) };
            return (false, false);
        }
    };

    let mut add_ev = make_epoll_event(libc::EPOLLIN as u32, S1_TAG);
    let add_rc = unsafe { libc::epoll_ctl(epfd, libc::EPOLL_CTL_ADD, fd, &mut add_ev) };
    if add_rc != 0 {
        unsafe {
            libc::close(fd);
            libc::close(epfd);
        }
        return (false, false);
    }

    let del_rc = unsafe { libc::epoll_ctl(epfd, libc::EPOLL_CTL_DEL, fd, ptr::null_mut()) };
    let del_err = io::Error::last_os_error().raw_os_error();
    if del_rc != -1 || del_err != Some(libc::EIO) {
        unsafe {
            libc::close(fd);
            libc::close(epfd);
        }
        return (false, false);
    }

    let mut got: libc::epoll_event = unsafe { mem::zeroed() };
    let n_after_del = unsafe { libc::epoll_wait(epfd, &mut got, 1, 0) };
    let stale_ok = n_after_del == 0;
    if n_after_del > 0 {
        for _ in 0..MAX_DRAIN {
            let mut drain: libc::epoll_event = unsafe { mem::zeroed() };
            let dn = unsafe { libc::epoll_wait(epfd, &mut drain, 1, 0) };
            if dn <= 0 {
                break;
            }
        }
    }

    let reg_ok = if trigger_server_event(fd) {
        let mut after_trigger: libc::epoll_event = unsafe { mem::zeroed() };
        let n_after_trigger = unsafe { libc::epoll_wait(epfd, &mut after_trigger, 1, 0) };
        n_after_trigger == 0
    } else {
        false
    };

    unsafe {
        libc::close(fd);
        libc::close(epfd);
    }
    (stale_ok, reg_ok)
}

fn run_s3_round(cap: usize) -> bool {
    let epfd = unsafe { libc::epoll_create1(0) };
    if epfd < 0 {
        return false;
    }
    let fd = match libredox::call::openat(cap, "mod_fail", libc::O_RDWR, 0) {
        Ok(fd) => fd as i32,
        Err(_) => {
            unsafe { libc::close(epfd) };
            return false;
        }
    };

    let mut add_ev = make_epoll_event(libc::EPOLLIN as u32, S3_ADD_TAG);
    let add_rc = unsafe { libc::epoll_ctl(epfd, libc::EPOLL_CTL_ADD, fd, &mut add_ev) };
    if add_rc != 0 {
        unsafe {
            libc::close(fd);
            libc::close(epfd);
        }
        return false;
    }

    let mut mod_ev = make_epoll_event(libc::EPOLLOUT as u32, S3_MOD_TAG);
    let mod_rc = unsafe { libc::epoll_ctl(epfd, libc::EPOLL_CTL_MOD, fd, &mut mod_ev) };
    let mod_err = io::Error::last_os_error().raw_os_error();
    if mod_rc != -1 || mod_err != Some(libc::EIO) {
        unsafe {
            libc::close(fd);
            libc::close(epfd);
        }
        return false;
    }

    let mut got: libc::epoll_event = unsafe { mem::zeroed() };
    let n_queued = unsafe { libc::epoll_wait(epfd, &mut got, 1, 0) };
    let queued_ok =
        n_queued == 1 && got.u64 == S3_ADD_TAG && (got.events & (libc::EPOLLIN as u32)) != 0;

    let restored_ok = if queued_ok && trigger_server_event(fd) {
        let mut got2: libc::epoll_event = unsafe { mem::zeroed() };
        let n2 = unsafe { libc::epoll_wait(epfd, &mut got2, 1, 0) };
        n2 == 1 && got2.u64 == S3_ADD_TAG && (got2.events & (libc::EPOLLIN as u32)) != 0
    } else {
        false
    };

    let _ = unsafe { libc::epoll_ctl(epfd, libc::EPOLL_CTL_DEL, fd, ptr::null_mut()) };
    unsafe {
        libc::close(fd);
        libc::close(epfd);
    }
    queued_ok && restored_ok
}

fn check_poll(cap: usize) -> libredox::error::Result<bool> {
    use libredox::Fd;
    use syscall::{CallFlags, Event};

    const SIZE: usize = mem::size_of::<Event>();
    const MAX_INPUT_EVENTS: usize = 3;
    const HUP_TIMEOUT_MS: i32 = 100;
    let open = |path: &str| libredox::call::openat(cap, path, libc::O_RDWR, 0).map(Fd::new);
    let gone = open("gone")?;
    let mut pfd = libc::pollfd {
        fd: gone.raw() as i32,
        events: 0,
        revents: 0,
    };
    let count = unsafe { libc::poll(&mut pfd, 1, HUP_TIMEOUT_MS) };
    let hup = count == 1 && pfd.revents == libc::POLLHUP;

    let queue = Fd::open("/scheme/event", libc::O_RDWR | libc::O_NONBLOCK, 0)?;
    let file = Fd::open("/etc/os-release", libc::O_RDONLY, 0)?;
    let live = open("del_fail")?;
    let fail = open("mod_fail")?;
    let regular = Event {
        id: file.raw(),
        flags: EventFlags::EVENT_READ,
        data: 1,
    };
    let subscribed = Event {
        id: live.raw(),
        flags: EventFlags::EVENT_READ,
        data: 2,
    };
    let fatal = Event {
        id: fail.raw(),
        flags: EventFlags::EVENT_WRITE,
        data: 3,
    };
    let poll = |input: &[Event]| {
        assert!(input.len() <= MAX_INPUT_EVENTS);
        let mut payload = [0u8; (MAX_INPUT_EVENTS + 1) * SIZE];
        let len = mem::size_of_val(input);
        for (slot, event) in payload.chunks_exact_mut(SIZE).zip(input) {
            slot.copy_from_slice(event);
        }
        let rc = syscall::call_rw(
            queue.raw(),
            &mut payload[..len + SIZE],
            CallFlags::empty(),
            &[0, len as u64, 0],
        );
        let mut output = Event::default();
        output.copy_from_slice(&payload[len..len + SIZE]);
        (rc, output)
    };
    let mut exact = true;
    for input in [&[regular][..], &[regular, subscribed]] {
        let (rc, output) = poll(input);
        exact &= rc == Ok(SIZE) && output[..] == regular[..];
    }
    let mut rollback = true;
    for flags in [EventFlags::EVENT_READ, EventFlags::empty()] {
        let (rc, _) = poll(&[Event { flags, ..regular }, subscribed, fatal]);
        rollback &= rc == Err(Error::new(EIO))
            && trigger_server_event(live.raw() as i32)
            && matches!(queue.read(&mut Event::default()), Err(e) if e.is_wouldblock());
    }
    println!("event-del-purge-probe: poll hup={hup} exact={exact} rollback={rollback}");
    Ok(hup && exact && rollback)
}

fn client(cap: usize) -> ! {
    let mut s1_stale_failed = 0usize;
    let mut s1_reg_failed = 0usize;
    let mut s3_failed = 0usize;

    for _ in 0..ROUNDS {
        let (stale_ok, reg_ok) = run_s1_round(cap);
        if !stale_ok {
            s1_stale_failed += 1;
        }
        if !reg_ok {
            s1_reg_failed += 1;
        }
    }

    for _ in 0..ROUNDS {
        if !run_s3_round(cap) {
            s3_failed += 1;
        }
    }

    let poll_ok = check_poll(cap).unwrap_or_else(|err| {
        println!("event-del-purge-probe: poll setup failed {err}");
        false
    });
    unsafe { libc::close(cap as i32) };

    println!(
        "event-del-purge-probe: s1_stale={s1_stale_failed}/{ROUNDS} s1_reg={s1_reg_failed}/{ROUNDS} s3={s3_failed}/{ROUNDS}"
    );
    if s1_stale_failed == 0 && s1_reg_failed == 0 && s3_failed == 0 && poll_ok {
        println!("event-del-purge-probe: PASS s1_stale=0/{ROUNDS} s1_reg=0/{ROUNDS} s3=0/{ROUNDS}");
        exit(0);
    }
    println!(
        "event-del-purge-probe: FAIL s1_stale={s1_stale_failed}/{ROUNDS} s1_reg={s1_reg_failed}/{ROUNDS} s3={s3_failed}/{ROUNDS}"
    );
    exit(1);
}

fn main() {
    let socket = match Socket::create() {
        Ok(socket) => socket,
        Err(err) => {
            println!("event-del-purge-probe: FAIL setup cannot create scheme: {err}");
            exit(2);
        }
    };
    let cap = match socket.create_this_scheme_fd(0, ROOT_ID, 0, 0) {
        Ok(cap) => cap,
        Err(err) => {
            println!("event-del-purge-probe: FAIL setup cannot create scheme root: {err}");
            exit(2);
        }
    };
    let child = unsafe { libc::fork() };
    if child < 0 {
        println!("event-del-purge-probe: FAIL setup fork");
        exit(2);
    }
    if child == 0 {
        drop(socket);
        client(cap);
    }
    unsafe { libc::close(cap as i32) };
    let server = std::thread::spawn(move || serve(socket));
    let mut status = 0;
    let waited = unsafe { libc::waitpid(child, &mut status, 0) };
    let client_outcome = if waited != child {
        Outcome::Signaled(-1)
    } else if libc::WIFEXITED(status) {
        Outcome::Exited(libc::WEXITSTATUS(status))
    } else if libc::WIFSIGNALED(status) {
        Outcome::Signaled(libc::WTERMSIG(status))
    } else {
        Outcome::Signaled(-1)
    };
    let serve_end = match server.join() {
        Ok(end) => end,
        Err(_) => ServeEnd::Failed(Error::new(EIO)),
    };
    let outcome = match (client_outcome, &serve_end) {
        (Outcome::Exited(0), ServeEnd::Failed(_) | ServeEnd::BoundReached) => Outcome::ServerFailed,
        (r, _) => r,
    };
    match outcome {
        Outcome::Exited(0) => exit(0),
        Outcome::Exited(code) => exit(code),
        Outcome::Signaled(sig) => {
            println!(
                "event-del-purge-probe: FAIL client did not exit normally (signal {sig}, status {status:#x})"
            );
            exit(2);
        }
        Outcome::ServerFailed => {
            match serve_end {
                ServeEnd::Failed(err) => {
                    println!("event-del-purge-probe: FAIL server exited with error: {err}");
                }
                ServeEnd::BoundReached => {
                    println!("event-del-purge-probe: FAIL server reached request bound");
                }
                ServeEnd::Closed => {}
            }
            exit(2);
        }
    }
}
