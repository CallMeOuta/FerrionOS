use crate::{
    error::{Errno, Result},
    header::{bits_sigset_t::sigset_t, errno, poll},
    platform::{Sys, types::c_int},
};
use alloc::vec::Vec;
use core::{cell::Cell, mem::size_of};
use redox_protocols::protocol::O_CLOEXEC;
use syscall::{Event, EventFlags, O_NONBLOCK};

// TODO: close on thread exit?
#[thread_local]
static CACHED_EVENT_FD: Cell<Option<usize>> = Cell::new(None);

fn cached_event_fd() -> Result<usize> {
    match CACHED_EVENT_FD.get() {
        Some(fd) => Ok(fd),
        None => {
            let ep = redox_rt::sys::open_into_upper("/scheme/event", syscall::O_RDWR | O_CLOEXEC)?;
            CACHED_EVENT_FD.set(Some(ep));
            Ok(ep)
        }
    }
}

pub(crate) fn reset_after_fork() {
    if let Some(fd) = CACHED_EVENT_FD.take() {
        let _ = redox_rt::sys::close(fd);
    }
}

const INLINE_POLL_CAP: usize = 32;
const INLINE_EVENT_BUF_CAP: usize = (INLINE_POLL_CAP + 1) * 2;

enum DedupBatch {
    Inline {
        unique_len: usize,
        unique: [(usize, EventFlags); INLINE_POLL_CAP],
        pairs_len: usize,
        pairs: [(usize, usize); INLINE_POLL_CAP],
    },
    Heap {
        unique: Vec<(usize, EventFlags)>,
        pairs: Vec<(usize, usize)>,
    },
}

impl DedupBatch {
    fn build<I>(count: usize, iter: I) -> Result<Self>
    where
        I: Iterator<Item = (usize, usize, EventFlags)>,
    {
        if count <= INLINE_POLL_CAP {
            let mut unique_len = 0usize;
            let mut unique = [(0usize, EventFlags::empty()); INLINE_POLL_CAP];
            let mut pairs_len = 0usize;
            let mut pairs = [(0usize, 0usize); INLINE_POLL_CAP];

            for (caller_idx, fd, flags) in iter {
                let mut found = None;
                for (u, &(existing_fd, _)) in unique[..unique_len].iter().enumerate() {
                    if existing_fd == fd {
                        found = Some(u);
                        break;
                    }
                }
                let u = match found {
                    Some(u) => {
                        unique[u].1 |= flags;
                        u
                    }
                    None => {
                        assert!(unique_len < INLINE_POLL_CAP);
                        let u = unique_len;
                        unique[u] = (fd, flags);
                        unique_len += 1;
                        u
                    }
                };
                assert!(pairs_len < INLINE_POLL_CAP);
                pairs[pairs_len] = (caller_idx, u);
                pairs_len += 1;
            }

            assert_eq!(pairs_len, count);
            return Ok(Self::Inline {
                unique_len,
                unique,
                pairs_len,
                pairs,
            });
        }

        let mut items = Vec::new();
        items
            .try_reserve_exact(count)
            .map_err(|_| Errno(errno::ENOMEM))?;
        for (caller_idx, fd, flags) in iter {
            items.push((fd, caller_idx, flags));
        }
        assert_eq!(items.len(), count);
        items.sort_unstable_by_key(|&(fd, _, _)| fd);

        let mut unique_count = 0usize;
        let mut prev_fd = None;
        for &(fd, _, _) in &items {
            if prev_fd != Some(fd) {
                unique_count += 1;
                prev_fd = Some(fd);
            }
        }

        let mut unique: Vec<(usize, EventFlags)> = Vec::new();
        unique
            .try_reserve_exact(unique_count)
            .map_err(|_| Errno(errno::ENOMEM))?;
        let mut pairs = Vec::new();
        pairs
            .try_reserve_exact(count)
            .map_err(|_| Errno(errno::ENOMEM))?;

        for (fd, caller_idx, flags) in items {
            match unique.last_mut() {
                Some(last) if last.0 == fd => {
                    last.1 |= flags;
                }
                _ => {
                    unique.push((fd, flags));
                }
            }
            let u = unique.len() - 1;
            pairs.push((caller_idx, u));
        }

        Ok(Self::Heap { unique, pairs })
    }

    fn slices(&self) -> (&[(usize, EventFlags)], &[(usize, usize)]) {
        match self {
            Self::Inline {
                unique_len,
                unique,
                pairs_len,
                pairs,
            } => (&unique[..*unique_len], &pairs[..*pairs_len]),
            Self::Heap { unique, pairs } => (&unique[..], &pairs[..]),
        }
    }
}

fn queue_kcall(
    ep_fd: usize,
    buf_slice: &mut [Event],
    write_len: usize,
    read_flags: u64,
    sigmask: Option<&sigset_t>,
) -> Result<usize> {
    let metadata = [0, write_len as u64, read_flags];
    let payload_ptr = buf_slice.as_mut_ptr().cast::<u8>();
    let payload_len = core::mem::size_of_val(buf_slice);

    let callback = || {
        redox_rt::sys::sys_call_rw(
            ep_fd,
            unsafe { core::slice::from_raw_parts_mut(payload_ptr, payload_len) },
            syscall::CallFlags::empty(),
            &metadata,
        )
    };

    match if let Some(sigmask) = sigmask {
        let allowset = !*sigmask;
        redox_rt::signal::callback_or_signal_async(allowset, callback)
    } else {
        redox_rt::signal::call_or_deliver_signal(callback)
    } {
        Ok(b) => Ok(b),
        Err(err) => {
            if err.errno == errno::EBADF {
                CACHED_EVENT_FD.set(None);
            }
            Err(Errno(err.errno))
        }
    }
}

pub(crate) fn probe_readiness(
    probes: &[(usize, EventFlags)],
    sigmask: Option<&sigset_t>,
    out_flags: &mut [EventFlags],
) -> Result<()> {
    assert_eq!(probes.len(), out_flags.len());
    out_flags.fill(EventFlags::empty());
    if probes.is_empty() {
        return Ok(());
    }

    let ep_fd = cached_event_fd()?;
    let batch = DedupBatch::build(
        probes.len(),
        probes
            .iter()
            .enumerate()
            .map(|(idx, &(fd, flags))| (idx, fd, flags)),
    )?;
    let (unique, pairs) = batch.slices();

    let input_len = unique.len();
    let total_capacity = input_len.checked_mul(2).ok_or(Errno(errno::ENOMEM))?;
    let mut stack_buf = [Event::default(); INLINE_EVENT_BUF_CAP];
    let mut heap_buf = Vec::new();
    let buf_slice = if total_capacity <= INLINE_EVENT_BUF_CAP {
        &mut stack_buf[..total_capacity]
    } else {
        heap_buf
            .try_reserve_exact(total_capacity)
            .map_err(|_| Errno(errno::ENOMEM))?;
        heap_buf.resize(total_capacity, Event::default());
        &mut heap_buf[..]
    };

    for (u, &(fd, flags)) in unique.iter().enumerate() {
        buf_slice[u] = Event {
            id: fd,
            flags,
            data: u,
        };
    }

    let write_len = input_len * size_of::<Event>();
    let bytes_read = queue_kcall(ep_fd, buf_slice, write_len, O_NONBLOCK as u64, sigmask)?;

    let mut stack_ready = [EventFlags::empty(); INLINE_POLL_CAP];
    let mut heap_ready = Vec::new();
    let unique_ready = if unique.len() <= INLINE_POLL_CAP {
        &mut stack_ready[..unique.len()]
    } else {
        heap_ready
            .try_reserve_exact(unique.len())
            .map_err(|_| Errno(errno::ENOMEM))?;
        heap_ready.resize(unique.len(), EventFlags::empty());
        &mut heap_ready[..]
    };

    let event_read = (bytes_read / size_of::<Event>()).min(buf_slice.len() - input_len);
    let event_buf = &buf_slice[input_len..input_len + event_read];
    for event in event_buf {
        if let Some(slot) = unique_ready.get_mut(event.data) {
            *slot |= event.flags;
        }
    }

    for &(caller_idx, u) in pairs {
        if let Some(dst) = out_flags.get_mut(caller_idx) {
            *dst = unique_ready[u];
        }
    }

    Ok(())
}

impl Sys {
    /// Wrapper to use epoll for poll
    pub(crate) fn redox_poll(
        fds: &mut [poll::pollfd],
        timeout: c_int,
        sigmask: Option<&sigset_t>,
    ) -> Result<c_int> {
        let event_map = [
            (poll::POLLIN, EventFlags::EVENT_READ),
            (poll::POLLOUT, EventFlags::EVENT_WRITE),
            (poll::POLLERR, EventFlags::EVENT_ERR),
            (poll::POLLHUP, EventFlags::EVENT_HUP),
            // TODO: EventFlags::EVENT_NVAL
            (poll::POLLNVAL, EventFlags::from_bits_retain(16)),
            // TODO: 5 remaining poll flags...
        ];

        let ep_fd = cached_event_fd()?;

        let mut valid_count = 0usize;
        for pfd in fds.iter_mut() {
            pfd.revents = 0;
            if pfd.fd >= 0 {
                valid_count += 1;
            }
        }

        let batch = DedupBatch::build(
            valid_count,
            fds.iter()
                .enumerate()
                .filter(|(_, pfd)| pfd.fd >= 0)
                .map(|(original_idx, pfd)| {
                    let mut flags = EventFlags::empty();
                    for &(p, ep) in &event_map[..2] {
                        if pfd.events & p > 0 {
                            flags |= ep;
                        }
                    }
                    (original_idx, pfd.fd as usize, flags)
                }),
        )?;
        let (unique, pairs) = batch.slices();

        let total_capacity = unique
            .len()
            .checked_add(1)
            .and_then(|n| n.checked_mul(2))
            .ok_or(Errno(errno::ENOMEM))?;

        let mut stack_buf = [Event::default(); INLINE_EVENT_BUF_CAP];
        let mut heap_buf = Vec::new();
        let buf_slice = if total_capacity <= INLINE_EVENT_BUF_CAP {
            &mut stack_buf[..total_capacity]
        } else {
            heap_buf
                .try_reserve_exact(total_capacity)
                .map_err(|_| Errno(errno::ENOMEM))?;
            heap_buf.resize(total_capacity, Event::default());
            &mut heap_buf[..]
        };

        for (u, &(fd, flags)) in unique.iter().enumerate() {
            buf_slice[u] = Event {
                id: fd,
                flags,
                data: u,
            };
        }

        let mut input_idx = unique.len();
        if timeout >= 0 {
            buf_slice[input_idx] = Event {
                id: syscall::EVENT_TIMEOUT_ID,
                flags: EventFlags::EVENT_READ,
                data: timeout as usize,
            };
            input_idx += 1;
        }

        let read_flags = if timeout == 0 { O_NONBLOCK as u64 } else { 0 };
        let write_len = input_idx * size_of::<Event>();
        let bytes_read = queue_kcall(ep_fd, buf_slice, write_len, read_flags, sigmask)?;

        let mut stack_ready = [EventFlags::empty(); INLINE_POLL_CAP];
        let mut heap_ready = Vec::new();
        let unique_ready = if unique.len() <= INLINE_POLL_CAP {
            &mut stack_ready[..unique.len()]
        } else {
            heap_ready
                .try_reserve_exact(unique.len())
                .map_err(|_| Errno(errno::ENOMEM))?;
            heap_ready.resize(unique.len(), EventFlags::empty());
            &mut heap_ready[..]
        };

        let event_read = (bytes_read / size_of::<Event>()).min(buf_slice.len() - input_idx);
        let event_buf = &buf_slice[input_idx..input_idx + event_read];

        for event in event_buf {
            if event.id == syscall::EVENT_TIMEOUT_ID {
                continue;
            }
            if let Some(slot) = unique_ready.get_mut(event.data) {
                *slot |= event.flags;
            }
        }

        let always_report = poll::POLLERR | poll::POLLHUP | poll::POLLNVAL;
        let mut count = 0;

        for &(original_idx, u) in pairs {
            let ready = unique_ready[u];
            if ready.is_empty() {
                continue;
            }
            if let Some(pfd) = fds.get_mut(original_idx) {
                let mask = pfd.events | always_report;
                let was_ready = pfd.revents != 0;
                for &(p, ep) in &event_map {
                    if ready.contains(ep) && (mask & p) != 0 {
                        pfd.revents |= p;
                    }
                }
                if !was_ready && pfd.revents != 0 {
                    count += 1;
                }
            }
        }

        Ok(count as c_int)
    }
}
