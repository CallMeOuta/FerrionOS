use super::{
    super::{
        PalEpoll,
        types::{c_int, c_uint},
    },
    Sys, poll,
};

use crate::{
    error::Errno,
    header::{bits_sigset_t::sigset_t, errno::*, fcntl::*, sys_epoll::*},
};
use alloc::vec::Vec;
use core::{
    mem, ptr, slice,
    sync::atomic::{AtomicU64, Ordering},
};
use syscall::{
    EventFlags, GlobalSchemes,
    data::{Event, TimeSpec},
    flag::EVENT_READ,
};

const SCHEME_CACHE_LEN: usize = 32;
const SCHEME_TAG_MASK: u64 = 0x3;
const SCHEME_TAG_KNOWN_LIVE_USER: u64 = 1;
const SCHEME_TAG_OTHER: u64 = 2;
const SCHEME_ID_SHIFT: u32 = 2;
const SCHEME_ID_MAX: usize = (u64::MAX >> SCHEME_ID_SHIFT) as usize;
const FPATH_BUF_LEN: usize = 256;
const INLINE_PROBE_CAP: usize = 32;
const MAX_STALE_WAIT_RETRIES: usize = 65_536;
const EVENT_NVAL_FLAG: EventFlags = EventFlags::from_bits_retain(16);

static SCHEME_CACHE: [AtomicU64; SCHEME_CACHE_LEN] =
    [const { AtomicU64::new(0) }; SCHEME_CACHE_LEN];

#[derive(Clone, Copy, PartialEq, Eq)]
enum SchemeKind {
    KnownLiveKernel,
    KnownLiveUser,
    Other,
}

fn scheme_name_from_fpath(path: &[u8]) -> Option<&[u8]> {
    if let Some(rest) = path.strip_prefix(b"/scheme/") {
        let end = rest.iter().position(|&b| b == b'/').unwrap_or(rest.len());
        return Some(&rest[..end]);
    }
    let colon = path.iter().position(|&b| b == b':')?;
    Some(&path[..colon])
}

fn is_known_live_user_scheme(name: &[u8]) -> bool {
    matches!(name, b"uds_stream" | b"uds_dgram" | b"eventfd" | b"timerfd")
}

fn classify_via_fpath(fd: usize) -> Option<SchemeKind> {
    let mut buf = [0u8; FPATH_BUF_LEN];
    let len = syscall::fpath(fd, &mut buf).ok()?;
    let path = buf.get(..len)?;
    let name = scheme_name_from_fpath(path)?;
    if is_known_live_user_scheme(name) {
        Some(SchemeKind::KnownLiveUser)
    } else {
        Some(SchemeKind::Other)
    }
}

fn cache_store(scheme_id: usize, kind: SchemeKind) {
    if scheme_id > SCHEME_ID_MAX {
        return;
    }
    let tag = match kind {
        SchemeKind::KnownLiveUser => SCHEME_TAG_KNOWN_LIVE_USER,
        SchemeKind::Other => SCHEME_TAG_OTHER,
        SchemeKind::KnownLiveKernel => return,
    };
    let packed = ((scheme_id as u64) << SCHEME_ID_SHIFT) | tag;
    SCHEME_CACHE[scheme_id % SCHEME_CACHE_LEN].store(packed, Ordering::Relaxed);
}

fn classify_fd(fd: usize) -> (Option<usize>, SchemeKind) {
    let Ok(scheme_id) =
        (unsafe { syscall::syscall3(syscall::SYS_FCNTL, fd, syscall::F_GET_SCHEMEID, 0) })
    else {
        return (None, SchemeKind::Other);
    };

    if scheme_id == GlobalSchemes::Pipe as usize {
        return (Some(scheme_id), SchemeKind::KnownLiveKernel);
    }

    if scheme_id <= SCHEME_ID_MAX {
        let packed = SCHEME_CACHE[scheme_id % SCHEME_CACHE_LEN].load(Ordering::Relaxed);
        let tag = packed & SCHEME_TAG_MASK;
        if tag != 0 && (packed >> SCHEME_ID_SHIFT) as usize == scheme_id {
            let kind = if tag == SCHEME_TAG_KNOWN_LIVE_USER {
                SchemeKind::KnownLiveUser
            } else {
                SchemeKind::Other
            };
            return (Some(scheme_id), kind);
        }
    }

    let Some(kind) = classify_via_fpath(fd) else {
        return (Some(scheme_id), SchemeKind::Other);
    };
    cache_store(scheme_id, kind);
    (Some(scheme_id), kind)
}

fn confirm_known_live_user(fd: usize, scheme_id: Option<usize>) -> bool {
    let Some(kind) = classify_via_fpath(fd) else {
        return false;
    };
    if let Some(id) = scheme_id {
        cache_store(id, kind);
    }
    kind == SchemeKind::KnownLiveUser
}

fn monotonic_now_ns() -> Option<i128> {
    let mut ts = TimeSpec::default();
    syscall::clock_gettime(syscall::CLOCK_MONOTONIC, &mut ts).ok()?;
    Some(i128::from(ts.tv_sec) * 1_000_000_000 + i128::from(ts.tv_nsec))
}

fn epoll_to_event_flags(epoll: c_uint) -> syscall::EventFlags {
    let mut event_flags = syscall::EventFlags::empty();

    if epoll & EPOLLIN != 0 {
        event_flags |= syscall::EventFlags::EVENT_READ;
    }

    if epoll & EPOLLOUT != 0 {
        event_flags |= syscall::EventFlags::EVENT_WRITE;
    }

    if epoll & EPOLLERR != 0 {
        event_flags |= syscall::EventFlags::EVENT_ERR;
    }

    if epoll & EPOLLHUP != 0 {
        event_flags |= syscall::EventFlags::EVENT_HUP;
    }

    /*TODO: support more EPOLL flags  */
    let unsupported = !(EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP);
    if epoll & unsupported != 0 {
        log::trace!("epoll unsupported flags 0x{:X}", epoll & unsupported);
    }

    event_flags
}

fn event_flags_to_epoll(flags: syscall::EventFlags) -> c_uint {
    let mut epoll = 0;

    if flags.contains(syscall::EventFlags::EVENT_READ) {
        epoll |= EPOLLIN;
    }

    if flags.contains(syscall::EventFlags::EVENT_WRITE) {
        epoll |= EPOLLOUT;
    }

    if flags.contains(syscall::EventFlags::EVENT_HUP) {
        epoll |= EPOLLHUP;
    }

    if flags.contains(syscall::EventFlags::EVENT_ERR) {
        epoll |= EPOLLERR;
    }

    epoll
}

impl Sys {
    pub(crate) fn redox_epoll_ctl(
        epfd: usize,
        op: c_int,
        fd: c_int,
        event: Option<&mut epoll_event>,
    ) -> Result<(), Errno> {
        match op {
            EPOLL_CTL_ADD | EPOLL_CTL_MOD => {
                let Some(event) = event else {
                    return Err(Errno(EINVAL));
                };
                redox_rt::sys::posix_write(
                    epfd,
                    &Event {
                        id: fd as usize,
                        flags: epoll_to_event_flags(event.events),
                        data: event.data.into(),
                    },
                )?;
            }
            EPOLL_CTL_DEL => {
                redox_rt::sys::posix_write(
                    epfd,
                    &Event {
                        id: fd as usize,
                        flags: syscall::EventFlags::empty(),
                        // data is not required
                        data: 0,
                    },
                )?;
            }
            _ => return Err(Errno(EINVAL)),
        }
        Ok(())
    }

    pub(crate) fn redox_epoll_pwait(
        epfd: usize,
        events: &mut [epoll_event],
        timeout: c_int,
        sigmask: Option<&sigset_t>,
    ) -> Result<usize, Errno> {
        const { assert!(mem::size_of::<epoll_event>() == mem::size_of::<Event>()) }

        if timeout < -1 {
            return Err(Errno(EINVAL));
        }
        if events.is_empty() {
            return Ok(0);
        }

        let deadline_ns = if timeout > 0 {
            monotonic_now_ns().map(|now| now + i128::from(timeout) * 1_000_000)
        } else {
            None
        };

        for retry in 0..MAX_STALE_WAIT_RETRIES {
            let iter_timeout = if timeout <= 0 {
                timeout
            } else if retry == 0 {
                timeout
            } else {
                let (Some(deadline), Some(now)) = (deadline_ns, monotonic_now_ns()) else {
                    return Ok(0);
                };
                let rem_ns = deadline - now;
                if rem_ns <= 0 {
                    return Ok(0);
                }
                let rem_ms = (rem_ns + 999_999) / 1_000_000;
                rem_ms.min(i128::from(i32::MAX)) as c_int
            };

            if iter_timeout != -1 {
                register_timeout(epfd, iter_timeout)?;
            }
            let callback = || {
                syscall::read(
                    epfd,
                    // SAFETY: the const assert guarantees the same size
                    unsafe {
                        slice::from_raw_parts_mut(
                            events.as_mut_ptr().cast::<u8>(),
                            events.len() * mem::size_of::<syscall::Event>(),
                        )
                    },
                )
            };

            let bytes_read = if let Some(sigmask) = sigmask {
                // Allowset is inverse of sigset mask
                let allowset = !sigmask;
                redox_rt::signal::callback_or_signal_async(allowset, callback)
            } else {
                redox_rt::signal::call_or_deliver_signal(callback)
            }?;

            let read = bytes_read as usize / mem::size_of::<syscall::Event>();
            assert!(read <= events.len());
            if read == 0 {
                return Ok(0);
            }

            let events_ptr = events.as_mut_ptr();
            let mut saw_timeout = false;

            let mut stack_probes = [(0usize, EventFlags::empty()); INLINE_PROBE_CAP];
            let mut stack_live = [EventFlags::empty(); INLINE_PROBE_CAP];
            let mut stack_map = [(usize::MAX, None::<usize>, SchemeKind::Other); INLINE_PROBE_CAP];
            let mut heap_probes = Vec::new();
            let mut heap_live = Vec::new();
            let mut heap_map = Vec::new();

            let use_stack = read <= INLINE_PROBE_CAP;
            let mut probe_count = 0usize;

            for i in 0..read {
                let event = unsafe { ptr::read(events_ptr.add(i) as *const syscall::Event) };
                if event.id == syscall::EVENT_TIMEOUT_ID {
                    saw_timeout = true;
                    if !use_stack {
                        heap_map.push((usize::MAX, None, SchemeKind::Other));
                    }
                    continue;
                }
                if event.flags.is_empty() {
                    if !use_stack {
                        heap_map.push((usize::MAX, None, SchemeKind::Other));
                    }
                    continue;
                }
                let (scheme_id, kind) = classify_fd(event.id);
                if matches!(
                    kind,
                    SchemeKind::KnownLiveKernel | SchemeKind::KnownLiveUser
                ) {
                    let p_idx = probe_count;
                    probe_count += 1;
                    if use_stack {
                        stack_probes[p_idx] = (event.id, event.flags);
                        stack_map[i] = (p_idx, scheme_id, kind);
                    } else {
                        heap_probes.push((event.id, event.flags));
                        heap_map.push((p_idx, scheme_id, kind));
                    }
                } else if !use_stack {
                    heap_map.push((usize::MAX, scheme_id, kind));
                }
            }

            let probe_ok = if probe_count == 0 {
                false
            } else {
                let res = if use_stack {
                    poll::probe_readiness(
                        &stack_probes[..probe_count],
                        sigmask,
                        &mut stack_live[..probe_count],
                    )
                } else {
                    heap_live.resize(probe_count, EventFlags::empty());
                    poll::probe_readiness(&heap_probes, sigmask, &mut heap_live)
                };
                res.is_ok()
            };

            let mut count = 0;

            for i in 0..read {
                // SAFETY:
                // We already checked the size and it's aligned
                unsafe {
                    let event_ptr = events_ptr.add(i) as *const syscall::Event;
                    let event = ptr::read(event_ptr);

                    if event.id == syscall::EVENT_TIMEOUT_ID {
                        continue;
                    }

                    if probe_ok {
                        let (p_idx, scheme_id, kind) =
                            if use_stack { stack_map[i] } else { heap_map[i] };
                        if p_idx != usize::MAX {
                            let live = if use_stack {
                                stack_live[p_idx]
                            } else {
                                heap_live[p_idx]
                            };
                            let keep_mask = event.flags
                                | EventFlags::EVENT_HUP
                                | EventFlags::EVENT_ERR
                                | EVENT_NVAL_FLAG;
                            if (live & keep_mask).is_empty() {
                                let should_drop = match kind {
                                    SchemeKind::KnownLiveKernel => true,
                                    SchemeKind::KnownLiveUser => {
                                        confirm_known_live_user(event.id, scheme_id)
                                    }
                                    SchemeKind::Other => false,
                                };
                                if should_drop {
                                    continue;
                                }
                            }
                        }
                    }

                    let new_event =
                        epoll_event::new(event_flags_to_epoll(event.flags), event.data.into());
                    events_ptr.add(count).write(new_event);
                    count += 1;
                }
            }

            if count > 0 {
                return Ok(count);
            }
            if saw_timeout || timeout == 0 {
                return Ok(0);
            }
        }

        Ok(0)
    }
}

impl PalEpoll for Sys {
    fn epoll_create1(flags: c_int) -> Result<c_int, Errno> {
        match redox_rt::sys::open("/scheme/event", (O_RDWR | flags) as usize) {
            Ok(fd) => Ok(fd as c_int),
            Err(e) => Err(Errno::from(e)),
        }
    }

    fn epoll_ctl(
        epfd: c_int,
        op: c_int,
        fd: c_int,
        event: Option<&mut epoll_event>,
    ) -> Result<(), Errno> {
        let epfd = usize::try_from(epfd).map_err(|_| Errno(EBADFD))?;
        Self::redox_epoll_ctl(epfd, op, fd, event)
    }

    fn epoll_pwait(
        epfd: c_int,
        events: &mut [epoll_event],
        timeout: c_int,
        sigmask: Option<&sigset_t>,
    ) -> Result<usize, Errno> {
        let epfd = usize::try_from(epfd).map_err(|_| Errno(EBADFD))?;
        Self::redox_epoll_pwait(epfd, events, timeout, sigmask)
    }
}

fn register_timeout(epfd: usize, timeout: i32) -> Result<usize, Errno> {
    if timeout < 0 {
        return Err(Errno(EINVAL));
    }
    Ok(redox_rt::sys::posix_write(
        epfd,
        &Event {
            id: syscall::EVENT_TIMEOUT_ID,
            flags: EVENT_READ,
            data: timeout as usize,
        },
    )?)
}
