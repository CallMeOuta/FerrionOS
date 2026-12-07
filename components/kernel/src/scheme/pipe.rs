use alloc::{collections::VecDeque, sync::Arc, vec::Vec};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use syscall::{data::GlobalSchemes, CallFlags};

use hashbrown::{hash_map::DefaultHashBuilder, HashMap};

use crate::{
    context::{
        context::bulk_insert_fds_or_return,
        file::{close_items, CloseItem, FileDescriptor, InternalFlags, LockedFileDescription},
        memory::AddrSpace,
    },
    event,
    sync::{CleanLockToken, Mutex, RwLock, WaitCondition, L1},
    syscall::{
        data::Stat,
        error::{
            Error, Result, EAGAIN, EBADF, EINTR, EINVAL, EMFILE, ENFILE, ENOENT, ENOMEM, EPIPE,
        },
        flag::{EventFlags, EVENT_ERR, EVENT_HUP, EVENT_READ, EVENT_WRITE, MODE_FIFO, O_NONBLOCK},
        usercopy::{UserSliceRo, UserSliceRw, UserSliceWo},
    },
};

use super::{CallerCtx, KernelScheme, OpenResult, SchemeExt, StrOrBytes};

// TODO: Preallocate a number of scheme IDs, since there can only be *one* root namespace, and
// therefore only *one* pipe scheme.
static PIPE_NEXT_ID: AtomicUsize = AtomicUsize::new(0);

enum Handle {
    Pipe(Arc<Pipe>),
    SchemeRoot,
}

// TODO: SLOB?
static PIPES: RwLock<L1, HashMap<usize, Handle>> =
    RwLock::new(HashMap::with_hasher(DefaultHashBuilder::new()));

const MAX_QUEUE_SIZE: usize = 65536;
const MAX_PIPES_PER_PROCESS: usize = 1024;
const MAX_PIPES_TOTAL: usize = 16_384;

// In almost all places where Rust (and LLVM) uses pointers, they are limited to nonnegative isize,
// so this is fine.
const WRITE_NOT_READ_BIT: usize = 1;

fn from_raw_id(id: usize) -> (bool, usize) {
    (id & WRITE_NOT_READ_BIT != 0, id & !WRITE_NOT_READ_BIT)
}

struct PipeSlotGuard(Option<Arc<AtomicUsize>>);

impl PipeSlotGuard {
    fn acquire() -> Result<Self> {
        let Ok(addrsp) = AddrSpace::current() else {
            return Ok(Self(None));
        };
        let counter = Arc::clone(&addrsp.pipe_count);
        counter
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |n| {
                (n < MAX_PIPES_PER_PROCESS).then_some(n + 1)
            })
            .map_err(|_| Error::new(EMFILE))?;
        Ok(Self(Some(counter)))
    }
}

impl Drop for PipeSlotGuard {
    fn drop(&mut self) {
        if let Some(ref counter) = self.0 {
            counter.fetch_sub(1, Ordering::Release);
        }
    }
}

pub fn pipe(token: &mut CleanLockToken) -> Result<(usize, usize)> {
    let slot = PipeSlotGuard::acquire()?;

    let mut pipes = PIPES.write(token.token());
    if pipes.len() >= MAX_PIPES_TOTAL {
        return Err(Error::new(ENFILE));
    }
    crate::percpu::user_charged(|| pipes.try_reserve(1)).map_err(|_| Error::new(ENOMEM))?;

    let pipe_obj = crate::percpu::user_charged(|| {
        Arc::try_new(Pipe {
            queue: Mutex::new(VecDeque::new()),
            read_condition: WaitCondition::new(),
            write_condition: WaitCondition::new(),
            writer_is_alive: AtomicBool::new(true),
            reader_is_alive: AtomicBool::new(true),
            has_run_dup: AtomicBool::new(false),
            fd_queue: Mutex::new(PipeFdQueue {
                fds: VecDeque::new(),
                pending_reads: 0,
            }),
            _owner_slot: slot,
        })
    })
    .map_err(|_| Error::new(ENOMEM))?;

    // Bit 0 is used for WRITE_NOT_READ_BIT
    let id = PIPE_NEXT_ID.fetch_add(2, Ordering::Relaxed);
    pipes.insert(id, Handle::Pipe(pipe_obj));

    Ok((id, id | WRITE_NOT_READ_BIT))
}

pub fn get_pipe_stat(token: &mut CleanLockToken) -> usize {
    PIPES.read(token.token()).len()
}

pub struct PipeScheme;

impl PipeScheme {
    fn get_pipe(key: usize, token: &mut CleanLockToken) -> Result<Arc<Pipe>> {
        PIPES
            .read(token.token())
            .get(&key)
            .and_then(|handle| match handle {
                Handle::Pipe(pipe) => Some(Arc::clone(pipe)),
                _ => None,
            })
            .ok_or(Error::new(EBADF))
    }
}

impl KernelScheme for PipeScheme {
    fn scheme_root(&self, token: &mut CleanLockToken) -> Result<usize> {
        let id = PIPE_NEXT_ID.fetch_add(2, Ordering::Relaxed);
        PIPES.write(token.token()).insert(id, Handle::SchemeRoot);
        Ok(id)
    }
    fn fevent(
        &self,
        id: usize,
        flags: EventFlags,
        token: &mut CleanLockToken,
    ) -> Result<EventFlags> {
        let (is_writer_not_reader, key) = from_raw_id(id);
        let pipe = Self::get_pipe(key, token)?;

        let mut ready = EventFlags::empty();

        if is_writer_not_reader {
            let reader_alive = pipe.reader_is_alive.load(Ordering::Acquire);
            if flags.contains(EVENT_WRITE)
                && (pipe.queue.lock(token.token()).len() < MAX_QUEUE_SIZE || !reader_alive)
            {
                ready |= EVENT_WRITE;
            }
            if !reader_alive {
                ready |= EVENT_ERR;
            }
        } else {
            let writer_alive = pipe.writer_is_alive.load(Ordering::Acquire);
            if flags.contains(EVENT_READ)
                && (!pipe.queue.lock(token.token()).is_empty() || !writer_alive)
            {
                ready |= EVENT_READ;
            }
            if !writer_alive {
                ready |= EVENT_HUP;
            }
        }

        Ok(ready)
    }

    fn close(&self, id: usize, token: &mut CleanLockToken) -> Result<()> {
        let (is_write_not_read, key) = from_raw_id(id);

        let pipe = Self::get_pipe(key, token)?;
        let scheme_id = GlobalSchemes::Pipe.scheme_id();

        let mut queued_fds = VecDeque::new();
        let can_remove = if is_write_not_read {
            pipe.writer_is_alive.store(false, Ordering::SeqCst);
            event::trigger(scheme_id, key, EVENT_READ | EVENT_HUP, token);
            pipe.read_condition.notify(token);

            !pipe.reader_is_alive.load(Ordering::SeqCst)
        } else {
            {
                let mut q = pipe.fd_queue.lock(token.token());
                pipe.reader_is_alive.store(false, Ordering::SeqCst);
                queued_fds = core::mem::take(&mut q.fds);
            }
            event::trigger(
                scheme_id,
                key | WRITE_NOT_READ_BIT,
                EVENT_WRITE | EVENT_ERR,
                token,
            );
            pipe.write_condition.notify(token);

            !pipe.writer_is_alive.load(Ordering::SeqCst)
        };

        if can_remove {
            let handle = PIPES.write(token.token()).remove(&key);
            if let Some(Handle::Pipe(pipe)) = handle
                && let Some(pipe) = Arc::into_inner(pipe)
            {
                let leftover = pipe.fd_queue.into_inner().fds;
                if queued_fds.is_empty() {
                    queued_fds = leftover;
                } else {
                    queued_fds.extend(leftover);
                }
                {
                    pipe.read_condition.into_drop(token);
                }
                {
                    pipe.write_condition.into_drop(token);
                }
            }
        }

        if let Some(pipe) = Arc::into_inner(pipe) {
            let leftover = pipe.fd_queue.into_inner().fds;
            if queued_fds.is_empty() {
                queued_fds = leftover;
            } else {
                queued_fds.extend(leftover);
            }
            {
                pipe.read_condition.into_drop(token);
            }
            {
                pipe.write_condition.into_drop(token);
            }
        }

        if !queued_fds.is_empty() {
            close_items(
                queued_fds
                    .into_iter()
                    .map(|description| CloseItem::Descriptor {
                        file: FileDescriptor { description },
                        detach: false,
                    }),
                token,
            );
        }

        Ok(())
    }

    fn kdup(
        &self,
        old_id: usize,
        user_buf: UserSliceRo,
        _ctx: CallerCtx,
        token: &mut CleanLockToken,
    ) -> Result<OpenResult> {
        let (is_writer_not_reader, key) = from_raw_id(old_id);

        if is_writer_not_reader {
            return Err(Error::new(EBADF));
        }

        let mut buf = [0_u8; 5];

        if user_buf.copy_common_bytes_to_slice(&mut buf)? < 5 || buf != *b"write" {
            return Err(Error::new(EINVAL));
        }

        let pipe = Self::get_pipe(key, token)?;

        if pipe.has_run_dup.swap(true, Ordering::SeqCst) {
            return Err(Error::new(EBADF));
        }

        Ok(OpenResult::SchemeLocal(
            key | WRITE_NOT_READ_BIT,
            InternalFlags::empty(),
        ))
    }
    fn kopenat(
        &self,
        id: usize,
        user_buf: StrOrBytes,
        _flags: usize,
        _fcntl_flags: u32,
        _ctx: CallerCtx,
        token: &mut CleanLockToken,
    ) -> Result<OpenResult> {
        let (_, key) = from_raw_id(id);

        {
            let guard = PIPES.read(token.token());
            if let Some(Handle::SchemeRoot) = guard.get(&key) {
            } else if let Some(Handle::Pipe(pipe_arc)) = guard.get(&key) {
                let pipe = Arc::clone(pipe_arc);
                drop(guard);

                if user_buf.as_bytes() != b"write" {
                    return Err(Error::new(EINVAL));
                }

                if pipe.has_run_dup.swap(true, Ordering::SeqCst) {
                    return Err(Error::new(EBADF));
                }

                return Ok(OpenResult::SchemeLocal(
                    key | WRITE_NOT_READ_BIT,
                    InternalFlags::empty(),
                ));
            } else {
                return Err(Error::new(EBADF));
            }
        }

        let path = user_buf.as_str().or(Err(Error::new(EINVAL)))?;
        match path.trim_start_matches('/') {
            "" => (),
            "scheme-root" => {
                let mut pipes = PIPES.write(token.token());
                if pipes.len() >= MAX_PIPES_TOTAL {
                    return Err(Error::new(ENFILE));
                }
                crate::percpu::user_charged(|| pipes.try_reserve(1))
                    .map_err(|_| Error::new(ENOMEM))?;
                let id = PIPE_NEXT_ID.fetch_add(2, Ordering::Relaxed);
                pipes.insert(id, Handle::SchemeRoot);
                return Ok(OpenResult::SchemeLocal(id, InternalFlags::empty()));
            }
            _ => return Err(Error::new(ENOENT)),
        };

        let (read_id, _) = pipe(token)?;

        Ok(OpenResult::SchemeLocal(read_id, InternalFlags::empty()))
    }

    fn kread(
        &self,
        id: usize,
        user_buf: UserSliceWo,
        fcntl_flags: u32,
        _stored_flags: u32,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let (is_write_not_read, key) = from_raw_id(id);

        if is_write_not_read {
            return Err(Error::new(EBADF));
        }
        let pipe = Self::get_pipe(key, token)?;

        loop {
            let vec = pipe.queue.lock(token.token());
            let (mut vec, mut token) = vec.into_split();

            let (s1, s2) = vec.as_slices();
            let s1_count = core::cmp::min(user_buf.len(), s1.len());

            let (s1_dst, s2_buf) = user_buf
                .split_at(s1_count)
                .expect("s1_count <= user_buf.len()");
            s1_dst.copy_from_slice(&s1[..s1_count])?;

            let s2_count = core::cmp::min(s2_buf.len(), s2.len());
            s2_buf
                .limit(s2_count)
                .expect("s2_count <= s2_buf.len()")
                .copy_from_slice(&s2[..s2_count])?;

            let bytes_read = s1_count + s2_count;
            let _ = vec.drain(..bytes_read);

            if bytes_read > 0 {
                event::trigger_locked(
                    GlobalSchemes::Pipe.scheme_id(),
                    key | WRITE_NOT_READ_BIT,
                    EVENT_WRITE,
                    token.token(),
                );
                pipe.write_condition.notify_locked(token.token());

                return Ok(bytes_read);
            } else if user_buf.is_empty() {
                return Ok(0);
            }

            if !pipe.writer_is_alive.load(Ordering::SeqCst) {
                return Ok(0);
            } else if fcntl_flags & O_NONBLOCK as u32 != 0 {
                return Err(Error::new(EAGAIN));
            } else if !pipe.read_condition.wait(vec, "PipeRead::read", &mut token) {
                return Err(Error::new(EINTR));
            }
        }
    }
    fn kwrite(
        &self,
        id: usize,
        user_buf: UserSliceRo,
        fcntl_flags: u32,
        _stored_flags: u32,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let (is_write_not_read, key) = from_raw_id(id);

        if !is_write_not_read {
            return Err(Error::new(EBADF));
        }
        let pipe = Self::get_pipe(key, token)?;

        loop {
            let vec = pipe.queue.lock(token.token());
            let (mut vec, mut token) = vec.into_split();

            if !pipe.reader_is_alive.load(Ordering::Relaxed) {
                return Err(Error::new(EPIPE));
            }

            let bytes_left = MAX_QUEUE_SIZE.saturating_sub(vec.len());
            let bytes_to_write = core::cmp::min(bytes_left, user_buf.len());
            let src_buf = user_buf
                .limit(bytes_to_write)
                .expect("bytes_to_write <= user_buf.len()");

            const TMPBUF_SIZE: usize = 512;
            let mut tmp_buf = [0_u8; TMPBUF_SIZE];

            let mut bytes_written = 0;

            // TODO: Modify VecDeque so that the unwritten portions can be accessed directly?
            for (idx, chunk) in src_buf.in_variable_chunks(TMPBUF_SIZE).enumerate() {
                let chunk_byte_count = match chunk.copy_common_bytes_to_slice(&mut tmp_buf) {
                    Ok(c) => c,
                    Err(_) if idx > 0 => break,
                    Err(error) => return Err(error),
                };
                if crate::percpu::user_charged(|| vec.try_reserve(chunk_byte_count)).is_err() {
                    if bytes_written > 0 {
                        break;
                    }
                    return Err(Error::new(ENOMEM));
                }
                vec.extend(&tmp_buf[..chunk_byte_count]);
                bytes_written += chunk_byte_count;
            }

            if bytes_written > 0 {
                event::trigger_locked(
                    GlobalSchemes::Pipe.scheme_id(),
                    key,
                    EVENT_READ,
                    token.token(),
                );
                pipe.read_condition.notify_locked(token.token());

                return Ok(bytes_written);
            } else if user_buf.is_empty() {
                return Ok(0);
            }

            if fcntl_flags & O_NONBLOCK as u32 != 0 {
                return Err(Error::new(EAGAIN));
            } else if !pipe
                .write_condition
                .wait(vec, "PipeWrite::write", &mut token)
            {
                return Err(Error::new(EINTR));
            }
        }
    }
    fn kfpath(&self, _id: usize, buf: UserSliceWo, _token: &mut CleanLockToken) -> Result<usize> {
        //TODO: construct useful path?
        buf.copy_common_bytes_from_slice("/scheme/pipe/".as_bytes())
    }
    fn kfstat(&self, _id: usize, buf: UserSliceWo, _token: &mut CleanLockToken) -> Result<()> {
        buf.copy_exactly(&Stat {
            st_mode: MODE_FIFO | 0o666,
            ..Default::default()
        })?;

        Ok(())
    }
    fn kfdwrite(
        &self,
        id: usize,
        descs: &mut Vec<Arc<LockedFileDescription>>,
        _flags: CallFlags,
        _metadata: &[u64],
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let (is_write_not_read, key) = from_raw_id(id);

        if !is_write_not_read {
            return Err(Error::new(EBADF));
        }
        let pipe = match Self::get_pipe(key, token) {
            Ok(p) => p,
            Err(e) => {
                return Err(e);
            }
        };

        loop {
            let guard = pipe.fd_queue.lock(token.token());
            let (mut q, mut token) = guard.into_split();

            if !pipe.reader_is_alive.load(Ordering::Acquire) {
                return Err(Error::new(EPIPE));
            }
            if descs.is_empty() {
                return Ok(0);
            }

            let before_len = q.fds.len();
            let used = before_len.saturating_add(q.pending_reads);
            let space = crate::context::CONTEXT_MAX_FILES.saturating_sub(used);
            let to_push = descs.len().min(space);
            crate::percpu::user_charged(|| q.fds.try_reserve(to_push))
                .map_err(|_| Error::new(ENOMEM))?;

            for desc in descs.drain(..to_push) {
                q.fds.push_back(desc);
            }

            let fds_written = q.fds.len() - before_len;

            if fds_written > 0 {
                event::trigger_locked(
                    GlobalSchemes::Pipe.scheme_id(),
                    key,
                    EVENT_READ,
                    token.token(),
                );
                pipe.read_condition.notify_locked(token.token());

                return Ok(fds_written);
            }

            if !pipe.write_condition.wait(q, "PipeWrite::write", &mut token) {
                return Err(Error::new(EINTR));
            }
        }
    }
    fn kfdread(
        &self,
        id: usize,
        payload: UserSliceRw,
        flags: CallFlags,
        _metadata: &[u64],
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        let (is_write_not_read, key) = from_raw_id(id);

        if is_write_not_read {
            return Err(Error::new(EBADF));
        }
        let pipe = Self::get_pipe(key, token)?;

        if !flags.contains(CallFlags::FD_UPPER) || !payload.len().is_multiple_of(size_of::<usize>())
        {
            return Err(Error::new(EINVAL));
        }

        if payload.is_empty() {
            return Ok(0);
        }

        let max_fds_read = payload.len() / size_of::<usize>();

        loop {
            let fds_to_transfer = {
                let guard = pipe.fd_queue.lock(token.token());
                let (mut q, mut token) = guard.into_split();

                let fds_available = q.fds.len();
                let fds_to_read = core::cmp::min(fds_available, max_fds_read);
                if fds_to_read > 0 {
                    let mut fds = Vec::new();
                    crate::percpu::user_charged(|| fds.try_reserve_exact(fds_to_read))
                        .map_err(|_| Error::new(ENOMEM))?;
                    fds.extend(q.fds.drain(..fds_to_read));
                    q.pending_reads = q
                        .pending_reads
                        .checked_add(fds_to_read)
                        .expect("pipe pending_reads overflow");
                    Some(fds)
                } else if !pipe.writer_is_alive.load(Ordering::SeqCst) {
                    return Ok(0);
                } else if !pipe.read_condition.wait(q, "PipeRead::read", &mut token) {
                    return Err(Error::new(EINTR));
                } else {
                    None
                }
            };

            let Some(fds_to_transfer) = fds_to_transfer else {
                continue;
            };
            let fds_to_read = fds_to_transfer.len();
            let slice = payload
                .limit(fds_to_read * size_of::<usize>())
                .expect("fds_to_read <= max_fds_read");
            let insert_res =
                bulk_insert_fds_or_return(fds_to_transfer, slice, &mut token.downgrade());

            match insert_res {
                Ok(inserted) => {
                    let guard = pipe.fd_queue.lock(token.token());
                    let (mut q, mut token) = guard.into_split();
                    assert!(q.pending_reads >= fds_to_read);
                    q.pending_reads -= fds_to_read;
                    event::trigger_locked(
                        GlobalSchemes::Pipe.scheme_id(),
                        key | WRITE_NOT_READ_BIT,
                        EVENT_WRITE,
                        token.token(),
                    );
                    pipe.write_condition.notify_locked(token.token());
                    return Ok(inserted);
                }
                Err((err, fds_back)) => {
                    let to_close = {
                        let guard = pipe.fd_queue.lock(token.token());
                        let (mut q, mut token) = guard.into_split();
                        assert!(q.pending_reads >= fds_to_read);
                        q.pending_reads -= fds_to_read;
                        if pipe.reader_is_alive.load(Ordering::Acquire) {
                            let new_total = q
                                .fds
                                .len()
                                .checked_add(fds_back.len())
                                .expect("pipe fd_queue overflow");
                            assert!(new_total <= crate::context::CONTEXT_MAX_FILES);
                            for desc in fds_back.into_iter().rev() {
                                q.fds.push_front(desc);
                            }
                            pipe.read_condition.notify_locked(token.token());
                            None
                        } else {
                            Some(fds_back)
                        }
                    };
                    if let Some(to_close) = to_close {
                        close_items(
                            to_close
                                .into_iter()
                                .map(|description| CloseItem::Descriptor {
                                    file: FileDescriptor { description },
                                    detach: false,
                                }),
                            token,
                        );
                    }
                    return Err(err);
                }
            }
        }
    }
}

struct PipeFdQueue {
    fds: VecDeque<Arc<LockedFileDescription>>,
    pending_reads: usize,
}

pub struct Pipe {
    read_condition: WaitCondition, // signals whether there are available bytes to read
    write_condition: WaitCondition, // signals whether there is room for additional bytes
    queue: Mutex<L1, VecDeque<u8>>,
    reader_is_alive: AtomicBool, // starts set, unset when reader closes
    writer_is_alive: AtomicBool, // starts set, unset when writer closes
    has_run_dup: AtomicBool,
    fd_queue: Mutex<L1, PipeFdQueue>,
    _owner_slot: PipeSlotGuard,
}
