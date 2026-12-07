use alloc::sync::Arc;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use hashbrown::{
    hash_map::{DefaultHashBuilder, Entry},
    HashMap,
};
use smallvec::SmallVec;
use syscall::{data::GlobalSchemes, EAGAIN, EINTR};

use crate::{
    context,
    scheme::{self, FileHandle, SchemeExt, SchemeId},
    sync::{
        CleanLockToken, LockToken, Mutex, RwLock, RwLockReadGuard, RwLockWriteGuard, WaitQueue, L0,
        L1, L2,
    },
    syscall::{
        data::Event,
        error::{Error, Result, EBADF, ENOMEM},
        flag::EventFlags,
        usercopy::UserSliceWo,
    },
};

int_like!(EventQueueId, AtomicEventQueueId, usize, AtomicUsize);

const MAX_EVENT_REGISTRATIONS: usize = 65_536;
const MAX_EVENT: usize = 8;
const STAMP_FLAGS: [EventFlags; 4] = [
    EventFlags::EVENT_READ,
    EventFlags::EVENT_WRITE,
    EventFlags::EVENT_HUP,
    EventFlags::EVENT_ERR,
];
const TRIGGER_MASK: EventFlags = EventFlags::EVENT_READ
    .union(EventFlags::EVENT_WRITE)
    .union(EventFlags::EVENT_HUP)
    .union(EventFlags::EVENT_ERR);
const MAX_TRIGGER_PASSES: usize = (MAX_EVENT_REGISTRATIONS * STAMP_FLAGS.len()) / MAX_EVENT + 1;

static NEXT_TRIGGER_SEQ: AtomicU64 = AtomicU64::new(1);
static TRIGGER_BOUND_LOGGED: AtomicBool = AtomicBool::new(false);

fn next_trigger_seq() -> u64 {
    let seq = NEXT_TRIGGER_SEQ.fetch_add(1, Ordering::SeqCst);
    assert!(seq >= 1);
    seq
}

fn initial_trigger_stamp() -> u64 {
    let next_seq = NEXT_TRIGGER_SEQ.load(Ordering::SeqCst);
    assert!(next_seq >= 1);
    let init_seq = next_seq - 1;
    assert!(init_seq < next_seq);
    init_seq
}

pub struct EventQueueSlot(Option<Arc<AtomicUsize>>);

impl EventQueueSlot {
    pub fn new(counter: Option<Arc<AtomicUsize>>) -> Self {
        Self(counter)
    }
}

impl Drop for EventQueueSlot {
    fn drop(&mut self) {
        if let Some(ref counter) = self.0 {
            counter.fetch_sub(1, Ordering::Release);
        }
    }
}

pub struct EventQueue {
    id: EventQueueId,
    queue: WaitQueue<Event>,
    timeout_opt: Mutex<L1, Option<usize>>,
    _owner_slot: EventQueueSlot,
}

impl EventQueue {
    pub fn new(id: EventQueueId, owner_slot: EventQueueSlot) -> EventQueue {
        EventQueue {
            id,
            queue: WaitQueue::new(),
            timeout_opt: Mutex::new(None),
            _owner_slot: owner_slot,
        }
    }

    pub fn is_currently_empty(&self, token: &mut CleanLockToken) -> bool {
        self.queue.is_currently_empty(token)
    }

    pub fn clear(&self, token: &mut CleanLockToken) -> usize {
        self.queue.clear(token)
    }

    pub fn read(&self, buf: UserSliceWo, block: bool, token: &mut CleanLockToken) -> Result<usize> {
        if block {
            // timeout is one-time hit
            let timeout = self.timeout_opt.lock(token.token()).take();
            if let Some(timeout) = timeout {
                return self.read_with_timeout(buf, timeout, token);
            }
        }

        self.queue
            .receive_into_user(buf, block, "EventQueue::read", token)
    }

    pub fn read_with_timeout(
        &self,
        buf: UserSliceWo,
        timeout: usize,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        // if zero, instant timeout
        let block = timeout > 0;
        if block {
            let mut time = crate::time::monotonic(token);
            time += timeout as u128 * 1_000_000;
            context::current().write(token.token()).wake = Some(time);
        }
        let r = self
            .queue
            .receive_into_user(buf, block, "EventQueue::read_with_timeout", token);
        match (r, block) {
            (Ok(r), _) => {
                if block {
                    context::current().write(token.token()).wake = None;
                }
                return Ok(r);
            }
            (err @ Err(Error { errno: EINTR }), true) => {
                let old_wake = context::current().write(token.token()).wake.take();
                // The scheduler clears `wake` on timeout
                if !old_wake.is_none() {
                    return err;
                }
                // proceed writing timeout
            }
            (Err(Error { errno: EAGAIN }), false) => {
                // proceed writing timeout
            }
            (err, _) => {
                if block {
                    context::current().write(token.token()).wake = None;
                }
                return err;
            }
        };

        // TODO: let the scheduler write this for us?
        let event = Event {
            id: syscall::EVENT_TIMEOUT_ID,
            // TODO: it's undefined when flags is written to EVENT_TIMEOUT_ID
            flags: EventFlags::EVENT_READ,
            data: timeout,
        };

        let bytes_copied = buf.copy_common_bytes_from_slice(&event)?;
        Ok(bytes_copied)
    }

    pub fn write(&self, events: &[Event], token: &mut CleanLockToken) -> Result<usize> {
        for event in events {
            if event.id == syscall::EVENT_TIMEOUT_ID {
                if event.flags.is_empty() {
                    self.timeout_opt.lock(token.token()).take();
                } else {
                    *self.timeout_opt.lock(token.token()) = Some(event.data);
                }

                continue;
            }
            assert!(event.id != syscall::EVENT_TIMEOUT_ID);
            let file = {
                let context_ref = context::current();
                let mut context = context_ref.read(token.token());
                let (context, mut token) = context.token_split();
                context
                    .get_file(FileHandle::new(event.id), &mut token)
                    .ok_or(Error::new(EBADF))?
            };

            let (scheme, number) = {
                let description = file.description.read(token.token());
                // TODO: possibly slower than needed
                (
                    description.scheme_ref.upgrade()?.scheme_id(),
                    description.number,
                )
            };

            if scheme == GlobalSchemes::Event.scheme_id() && number == self.id.into() {
                // Do not allow recursively registering the same event queue
                //TODO: should we also disallow event queues that contain this event queue?
                return Err(Error::new(EBADF));
            }

            let queue_key = QueueKey {
                queue: self.id,
                id: event.id,
            };
            let reg_val = RegValue {
                flags: event.flags,
                data: event.data,
            };
            let prev = register(RegKey { scheme, number }, queue_key, reg_val, token)?;

            let flags = match sync(RegKey { scheme, number }, token) {
                Ok(flags) => flags,
                Err(err) => {
                    if event.flags.is_empty() {
                        self.queue.retain(|queued| queued.id != event.id, token);
                    } else {
                        restore_registration(
                            &RegKey { scheme, number },
                            &queue_key,
                            reg_val,
                            prev,
                            token,
                        );
                    }
                    return Err(err);
                }
            };
            if event.flags.is_empty() || prev.is_some() {
                self.queue.retain(|queued| queued.id != event.id, token);
            }
            if !event.flags.is_empty() {
                let always_deliver = EventFlags::EVENT_HUP | EventFlags::EVENT_ERR;
                let common_flags = flags & (event.flags | always_deliver);
                if !common_flags.is_empty() {
                    self.queue.send_locked(
                        Event {
                            id: event.id,
                            flags: common_flags,
                            data: event.data,
                        },
                        token.token().downgrade(),
                    );
                    trigger(
                        GlobalSchemes::Event.scheme_id(),
                        self.id.into(),
                        EventFlags::EVENT_READ,
                        token,
                    );
                }
            }
        }

        Ok(events.len())
    }

    pub fn into_drop(self, token: LockToken<'_, L1>) {
        self.queue.condition.into_drop_locked(token);
    }
}

pub type EventQueueList = HashMap<EventQueueId, Arc<EventQueue>>;

// Next queue id
static NEXT_QUEUE_ID: AtomicUsize = AtomicUsize::new(0);

/// Get next queue id
pub fn next_queue_id() -> EventQueueId {
    EventQueueId::from(NEXT_QUEUE_ID.fetch_add(1, Ordering::SeqCst))
}

// Current event queues
static QUEUES: RwLock<L2, EventQueueList> =
    RwLock::new(EventQueueList::with_hasher(DefaultHashBuilder::new()));

/// Get the event queues list, const
pub fn queues(token: LockToken<'_, L0>) -> RwLockReadGuard<'_, L2, EventQueueList> {
    QUEUES.read(token)
}

/// Get the event queues list, mutable
pub fn queues_mut(token: LockToken<'_, L0>) -> RwLockWriteGuard<'_, L2, EventQueueList> {
    QUEUES.write(token)
}

#[derive(Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct RegKey {
    pub scheme: SchemeId,
    pub number: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct QueueKey {
    pub queue: EventQueueId,
    pub id: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RegValue {
    pub flags: EventFlags,
    pub data: usize,
}

struct RegEntry {
    flags: EventFlags,
    data: usize,
    stamps: [AtomicU64; STAMP_FLAGS.len()],
}

impl RegEntry {
    fn new(val: RegValue, init_seq: u64) -> Self {
        Self {
            flags: val.flags,
            data: val.data,
            stamps: [
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
            ],
        }
    }

    fn value(&self) -> RegValue {
        RegValue {
            flags: self.flags,
            data: self.data,
        }
    }
}

type Registry = HashMap<RegKey, HashMap<QueueKey, RegEntry>>;

static REGISTRY: RwLock<L2, Registry> =
    RwLock::new(HashMap::with_hasher(DefaultHashBuilder::new()));

pub fn register(
    reg_key: RegKey,
    queue_key: QueueKey,
    entry_val: RegValue,
    token: &mut CleanLockToken,
) -> Result<Option<RegValue>> {
    let mut registry = REGISTRY.write(token.token());

    if entry_val.flags.is_empty() {
        let prev = if let Some(entry) = registry.get_mut(&reg_key) {
            let prev = entry.remove(&queue_key).map(|old| old.value());
            if entry.is_empty() {
                registry.remove(&reg_key);
            }
            prev
        } else {
            None
        };
        return Ok(prev);
    }

    if !registry.contains_key(&reg_key) {
        if registry.len() >= MAX_EVENT_REGISTRATIONS {
            return Err(Error::new(ENOMEM));
        }
        crate::percpu::user_charged(|| registry.try_reserve(1)).map_err(|_| Error::new(ENOMEM))?;
    }
    let prev = match registry.entry(reg_key) {
        Entry::Occupied(mut occ) => {
            let entry = occ.get_mut();
            if let Some(slot) = entry.get_mut(&queue_key) {
                let prev = slot.value();
                slot.flags = entry_val.flags;
                slot.data = entry_val.data;
                Some(prev)
            } else {
                if entry.len() >= MAX_EVENT_REGISTRATIONS {
                    return Err(Error::new(ENOMEM));
                }
                crate::percpu::user_charged(|| entry.try_reserve(1))
                    .map_err(|_| Error::new(ENOMEM))?;
                let init_seq = initial_trigger_stamp();
                entry.insert(queue_key, RegEntry::new(entry_val, init_seq));
                None
            }
        }
        Entry::Vacant(vac) => {
            let mut inner = HashMap::default();
            crate::percpu::user_charged(|| inner.try_reserve(1)).map_err(|_| Error::new(ENOMEM))?;
            let init_seq = initial_trigger_stamp();
            inner.insert(queue_key, RegEntry::new(entry_val, init_seq));
            vac.insert(inner);
            None
        }
    };
    Ok(prev)
}

pub fn restore_registration(
    reg_key: &RegKey,
    queue_key: &QueueKey,
    expected: RegValue,
    restore: Option<RegValue>,
    token: &mut CleanLockToken,
) {
    let mut registry = REGISTRY.write(token.token());
    let Some(entry) = registry.get_mut(reg_key) else {
        return;
    };
    let Some(slot) = entry.get_mut(queue_key) else {
        return;
    };
    if slot.flags != expected.flags || slot.data != expected.data {
        return;
    }
    match restore {
        Some(prev) => {
            slot.flags = prev.flags;
            slot.data = prev.data;
        }
        None => {
            entry.remove(queue_key);
            if entry.is_empty() {
                registry.remove(reg_key);
            }
        }
    }
}

pub fn sync(reg_key: RegKey, token: &mut CleanLockToken) -> Result<EventFlags> {
    let mut flags = EventFlags::empty();

    {
        let registry = REGISTRY.read(token.token());
        if let Some(queue_list) = registry.get(&reg_key) {
            for (_queue_key, reg_entry) in queue_list.iter() {
                flags |= reg_entry.flags;
            }
        }
    }

    let scheme = scheme::get_scheme(token.token(), reg_key.scheme)?;

    scheme.fevent(reg_key.number, flags, token)
}

pub fn unregister_file(scheme: SchemeId, number: usize, token: &mut CleanLockToken) {
    let mut registry = REGISTRY.write(token.token());
    registry.remove(&RegKey { scheme, number });
}

pub fn get_event_stat(token: &mut CleanLockToken) -> (usize, usize) {
    let mut regc = 0;
    let mut regl = 0;
    let registry = REGISTRY.read(token.token());
    for (_, v) in registry.iter() {
        regl += v.len();
        regc += 1;
    }
    (regc, regl)
}

pub fn unregister_queue(queue: EventQueueId, token: &mut CleanLockToken) {
    let mut registry = REGISTRY.write(token.token());

    for (_, queue_list) in registry.iter_mut() {
        queue_list.retain(|queue_key, _| queue_key.queue != queue);
    }

    registry.retain(|_, queue_list| !queue_list.is_empty());
}

#[must_use]
fn trigger_inner(
    scheme: SchemeId,
    number: usize,
    flags: EventFlags,
    seq: u64,
    todo: &mut SmallVec<[EventQueueId; MAX_EVENT]>,
    hint: &mut usize,
    mut token: LockToken<'_, L1>,
) -> (bool, usize) {
    let mut matching_keys: SmallVec<[(QueueKey, EventFlags, usize); MAX_EVENT]> = SmallVec::new();
    let mut full = false;
    let mut entry_count = 0;
    let trigger_flags = flags & TRIGGER_MASK;

    if !trigger_flags.is_empty() {
        let registry = REGISTRY.read(token.token());
        if let Some(queue_list) = registry.get(&RegKey { scheme, number }) {
            let len = queue_list.len();
            entry_count = len;
            if len > 0 {
                let start = if *hint < len { *hint } else { 0 };
                let always_deliver = EventFlags::EVENT_HUP | EventFlags::EVENT_ERR;
                for (visited, (&queue_key, reg_entry)) in queue_list
                    .iter()
                    .skip(start)
                    .chain(queue_list.iter().take(start))
                    .enumerate()
                {
                    let common_flags = trigger_flags & (reg_entry.flags | always_deliver);
                    if common_flags.is_empty() {
                        continue;
                    }
                    let pending =
                        STAMP_FLAGS
                            .iter()
                            .zip(reg_entry.stamps.iter())
                            .any(|(&bit, stamp)| {
                                common_flags.contains(bit) && stamp.load(Ordering::Acquire) < seq
                            });
                    if !pending {
                        continue;
                    }
                    if matching_keys.len() == matching_keys.inline_size() {
                        full = true;
                        *hint = (start + visited) % len;
                        break;
                    }
                    let mut deliver_flags = EventFlags::empty();
                    for (&bit, stamp) in STAMP_FLAGS.iter().zip(reg_entry.stamps.iter()) {
                        if common_flags.contains(bit)
                            && stamp.fetch_max(seq, Ordering::AcqRel) < seq
                        {
                            deliver_flags |= bit;
                        }
                    }
                    if !deliver_flags.is_empty() {
                        matching_keys.push((queue_key, deliver_flags, reg_entry.data));
                    }
                }
            }
        }
    }

    while let Some((queue_key, common_flags, data)) = matching_keys.pop() {
        let Some(queue) = QUEUES.read(token.token()).get(&queue_key.queue).cloned() else {
            continue;
        };

        let event = Event {
            id: queue_key.id,
            flags: common_flags,
            data,
        };

        todo.push(queue_key.queue);
        queue.queue.send_locked(event, token.token());
        if let Some(queue) = Arc::into_inner(queue) {
            queue.into_drop(token.token());
        }
    }

    (full, entry_count)
}

fn trigger_key(
    scheme: SchemeId,
    number: usize,
    flags: EventFlags,
    todo: &mut SmallVec<[EventQueueId; MAX_EVENT]>,
    mut token: LockToken<'_, L1>,
) {
    let seq = next_trigger_seq();
    let mut hint = 0;
    let mut last_count = 0;
    let mut full = false;
    for _ in 0..MAX_TRIGGER_PASSES {
        let (more, count) =
            trigger_inner(scheme, number, flags, seq, todo, &mut hint, token.token());
        last_count = count;
        full = more;
        if !full {
            break;
        }
    }
    if full && !TRIGGER_BOUND_LOGGED.swap(true, Ordering::Relaxed) {
        warn!(
            "event::trigger pass bound reached: scheme={:?} number={} seq={} entries={}",
            scheme, number, seq, last_count
        );
    }
}

pub fn trigger(scheme: SchemeId, number: usize, flags: EventFlags, token: &mut CleanLockToken) {
    trigger_locked(scheme, number, flags, token.token().downgrade());
}

pub fn trigger_locked(
    scheme: SchemeId,
    number: usize,
    flags: EventFlags,
    mut token: LockToken<'_, L1>,
) {
    let mut todo = SmallVec::<[EventQueueId; MAX_EVENT]>::new();
    let mut done = SmallVec::<[EventQueueId; MAX_EVENT]>::new();

    trigger_key(scheme, number, flags, &mut todo, token.token());

    while let Some(queue_id) = todo.pop() {
        if let Err(insert_idx) = done.binary_search(&queue_id) {
            done.insert(insert_idx, queue_id);
            trigger_key(
                GlobalSchemes::Event.scheme_id(),
                queue_id.into(),
                EventFlags::EVENT_READ,
                &mut todo,
                token.token(),
            );
        }
    }
}
