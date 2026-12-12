use alloc::{collections::VecDeque, sync::Arc};
use arrayvec::ArrayVec;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use hashbrown::{
    hash_map::{DefaultHashBuilder, Entry},
    HashMap,
};
use syscall::{data::GlobalSchemes, EAGAIN, EINTR, EINVAL};

use crate::{
    context,
    scheme::{self, FileHandle, SchemeExt, SchemeId},
    sync::{
        CleanLockToken, LockToken, Mutex, RwLock, RwLockReadGuard, RwLockWriteGuard,
        WaitCondition, L0, L1, L2,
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
const RECEIVE_BATCH_CAP: usize = 16;
const MAX_PENDING_REPEATS: u32 = 4096;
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
const MAX_TRIGGER_DEPTH: usize = 8;
const MAX_TRIGGER_DONE: usize = 64;
const MAX_NESTED_TRIGGERS: usize = MAX_EVENT_REGISTRATIONS * STAMP_FLAGS.len();

static NEXT_TRIGGER_SEQ: AtomicU64 = AtomicU64::new(1);
static TRIGGER_BOUND_LOGGED: AtomicBool = AtomicBool::new(false);
static TRIGGER_DEPTH_BOUND_LOGGED: AtomicBool = AtomicBool::new(false);
static TRIGGER_NESTED_BOUND_LOGGED: AtomicBool = AtomicBool::new(false);
static EVENT_QUEUE_OVERFLOW_LOGGED: AtomicBool = AtomicBool::new(false);
static EVENT_REPEAT_CAP_LOGGED: AtomicBool = AtomicBool::new(false);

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

struct EventRegSlot(Arc<AtomicUsize>);

impl EventRegSlot {
    fn acquire(counter: &Arc<AtomicUsize>) -> Result<Self> {
        counter
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |n| {
                (n < MAX_EVENT_REGISTRATIONS).then_some(n + 1)
            })
            .map_err(|_| Error::new(ENOMEM))?;
        Ok(Self(Arc::clone(counter)))
    }
}

impl Drop for EventRegSlot {
    fn drop(&mut self) {
        let prev = self.0.fetch_sub(1, Ordering::Release);
        assert!(prev > 0);
    }
}

#[derive(Clone, Copy)]
struct PendingEvent {
    event: Event,
    repeats: u32,
}

struct PendingEvents {
    order: VecDeque<usize>,
    by_id: HashMap<usize, PendingEvent>,
}

impl PendingEvents {
    fn new() -> Self {
        Self {
            order: VecDeque::new(),
            by_id: HashMap::with_hasher(DefaultHashBuilder::new()),
        }
    }
}

struct PendingEventQueue {
    inner: Mutex<L2, PendingEvents>,
    condition: WaitCondition,
}

impl PendingEventQueue {
    fn new() -> Self {
        Self {
            inner: Mutex::new(PendingEvents::new()),
            condition: WaitCondition::new(),
        }
    }

    fn is_currently_empty(&self, token: &mut CleanLockToken) -> bool {
        let inner = self.inner.lock(token.token());
        assert_eq!(inner.order.len(), inner.by_id.len());
        inner.order.is_empty()
    }

    fn clear(&self, token: &mut CleanLockToken) -> usize {
        let mut inner = self.inner.lock(token.token());
        assert_eq!(inner.order.len(), inner.by_id.len());
        let count = inner.order.len();
        inner.order.clear();
        inner.by_id.clear();
        count
    }

    fn purge_id(&self, id: usize, token: &mut CleanLockToken) {
        let mut inner = self.inner.lock(token.token());
        assert_eq!(inner.order.len(), inner.by_id.len());
        if inner.by_id.remove(&id).is_some() {
            inner.order.retain(|&queued_id| queued_id != id);
        }
        assert_eq!(inner.order.len(), inner.by_id.len());
    }

    fn reserve_for_registration(
        &self,
        reg_count: usize,
        token: &mut CleanLockToken,
    ) -> Result<()> {
        let mut inner = self.inner.lock(token.token());
        assert_eq!(inner.order.len(), inner.by_id.len());
        let target = inner
            .by_id
            .len()
            .saturating_add(reg_count)
            .saturating_add(1)
            .min(MAX_EVENT_REGISTRATIONS);
        let by_id_add = target.saturating_sub(inner.by_id.len());
        let order_add = target.saturating_sub(inner.order.len());
        crate::percpu::user_charged(|| inner.by_id.try_reserve(by_id_add))
            .map_err(|_| Error::new(ENOMEM))?;
        crate::percpu::user_charged(|| inner.order.try_reserve(order_add))
            .map_err(|_| Error::new(ENOMEM))?;
        assert!(inner.by_id.capacity() >= target);
        assert!(inner.order.capacity() >= target);
        Ok(())
    }

    fn send_coalesced_locked(&self, event: Event, mut token: LockToken<'_, L1>) -> (bool, bool) {
        let (should_notify, new_or_flags, repeat_incremented) = {
            let mut inner = self.inner.lock(token.token());
            assert_eq!(inner.order.len(), inner.by_id.len());
            if let Some(existing) = inner.by_id.get_mut(&event.id) {
                let prev_flags = existing.event.flags;
                existing.event.flags |= event.flags;
                existing.event.data = event.data;
                let repeat_incremented = if existing.repeats < MAX_PENDING_REPEATS {
                    existing.repeats += 1;
                    true
                } else {
                    if !EVENT_REPEAT_CAP_LOGGED.swap(true, Ordering::Relaxed) {
                        warn!(
                            "event::PendingEventQueue repeat cap reached: id={} cap={}",
                            event.id, MAX_PENDING_REPEATS
                        );
                    }
                    false
                };
                (true, existing.event.flags != prev_flags, repeat_incremented)
            } else if inner.by_id.len() < inner.by_id.capacity()
                && inner.order.len() < inner.order.capacity()
            {
                inner
                    .by_id
                    .insert(event.id, PendingEvent { event, repeats: 0 });
                inner.order.push_back(event.id);
                assert_eq!(inner.order.len(), inner.by_id.len());
                (true, true, false)
            } else {
                if !EVENT_QUEUE_OVERFLOW_LOGGED.swap(true, Ordering::Relaxed) {
                    warn!(
                        "event::PendingEventQueue capacity clamp reached: pending={} cap={}",
                        inner.by_id.len(),
                        inner.by_id.capacity()
                    );
                }
                (false, false, false)
            }
        };
        if should_notify {
            self.condition.notify_locked(token);
        }
        (new_or_flags, repeat_incremented)
    }

    fn receive_into_user(
        &self,
        buf: UserSliceWo,
        block: bool,
        reason: &'static str,
        token: &mut CleanLockToken,
    ) -> Result<usize> {
        loop {
            let inner = self.inner.lock(token.token());
            let (mut inner, mut token) = inner.into_split();
            assert_eq!(inner.order.len(), inner.by_id.len());

            if inner.order.is_empty() {
                if block {
                    if !self.condition.wait_inner(inner, reason, &mut token) {
                        return Err(Error::new(EINTR));
                    }
                    continue;
                } else if buf.is_empty() {
                    return Ok(0);
                } else if buf.len() < size_of::<Event>() {
                    return Err(Error::new(EINVAL));
                } else {
                    return Err(Error::new(EAGAIN));
                }
            }

            let mut total_bytes = 0usize;
            let mut rem = Some(buf);
            let zero_event = Event {
                id: 0,
                flags: EventFlags::empty(),
                data: 0,
            };

            while let Some(dst) = rem {
                let max_events = (dst.len() / size_of::<Event>()).min(RECEIVE_BATCH_CAP);
                if max_events == 0 || inner.order.is_empty() {
                    break;
                }
                let mut batch = [zero_event; RECEIVE_BATCH_CAP];
                let mut filled = 0usize;
                for &id in inner.order.iter() {
                    let pending = inner
                        .by_id
                        .get(&id)
                        .expect("pending event id missing from map");
                    let avail = (pending.repeats as usize) + 1;
                    let take = avail.min(max_events - filled);
                    for slot in &mut batch[filled..filled + take] {
                        *slot = pending.event;
                    }
                    filled += take;
                    if filled == max_events {
                        break;
                    }
                }
                assert!(filled > 0 && filled <= max_events);
                let byte_len = filled * size_of::<Event>();
                let batch_bytes = unsafe {
                    core::slice::from_raw_parts(batch.as_ptr().cast::<u8>(), byte_len)
                };
                let copied = match dst.copy_common_bytes_from_slice(batch_bytes) {
                    Ok(n) => n,
                    Err(err) => {
                        if total_bytes > 0 {
                            return Ok(total_bytes);
                        }
                        return Err(err);
                    }
                };
                let popped = copied / size_of::<Event>();
                let mut to_consume = popped;
                while to_consume > 0 {
                    let front_id = *inner
                        .order
                        .front()
                        .expect("pending event order underflow");
                    let avail = {
                        let pending = inner
                            .by_id
                            .get(&front_id)
                            .expect("pending event id missing from map");
                        (pending.repeats as usize) + 1
                    };
                    if to_consume >= avail {
                        to_consume -= avail;
                        let id = inner
                            .order
                            .pop_front()
                            .expect("pending event order underflow");
                        let removed = inner.by_id.remove(&id);
                        assert!(removed.is_some());
                    } else {
                        let pending = inner
                            .by_id
                            .get_mut(&front_id)
                            .expect("pending event id missing from map");
                        pending.repeats -= to_consume as u32;
                        to_consume = 0;
                    }
                }
                assert_eq!(inner.order.len(), inner.by_id.len());
                total_bytes += copied;
                if popped < filled {
                    break;
                }
                rem = dst.advance(copied);
            }

            return Ok(total_bytes);
        }
    }
}

pub struct EventQueue {
    id: EventQueueId,
    queue: PendingEventQueue,
    timeout_opt: Mutex<L1, Option<usize>>,
    reg_count: Arc<AtomicUsize>,
    _owner_slot: EventQueueSlot,
}

impl EventQueue {
    pub fn try_new(id: EventQueueId, owner_slot: EventQueueSlot) -> Result<Arc<EventQueue>> {
        let reg_count = crate::percpu::user_charged(|| Arc::try_new(AtomicUsize::new(0)))
            .map_err(|_| Error::new(ENOMEM))?;
        crate::percpu::user_charged(|| {
            Arc::try_new(EventQueue {
                id,
                queue: PendingEventQueue::new(),
                timeout_opt: Mutex::new(None),
                reg_count,
                _owner_slot: owner_slot,
            })
        })
        .map_err(|_| Error::new(ENOMEM))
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

            crate::context::file::FileDescLease::with_lease(file, token, |desc_arc, token| {
                let (scheme, number) = {
                    let description = desc_arc.read(token.token());
                    (
                        description.scheme_ref.upgrade()?.scheme_id(),
                        description.number,
                    )
                };

                if scheme == GlobalSchemes::Event.scheme_id() && number == self.id.into() {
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
                if !event.flags.is_empty() {
                    self.queue
                        .reserve_for_registration(self.reg_count.load(Ordering::Acquire), token)?;
                }
                let prev = register(
                    RegKey { scheme, number },
                    queue_key,
                    reg_val,
                    &self.reg_count,
                    token,
                )?;

                let flags = match sync(RegKey { scheme, number }, token) {
                    Ok(flags) => flags,
                    Err(err) => {
                        if event.flags.is_empty() {
                            self.queue.purge_id(event.id, token);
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
                    self.queue.purge_id(event.id, token);
                }
                if !event.flags.is_empty() {
                    let always_deliver = EventFlags::EVENT_HUP | EventFlags::EVENT_ERR;
                    let common_flags = flags & (event.flags | always_deliver);
                    if !common_flags.is_empty() {
                        let _ = self.queue.send_coalesced_locked(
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
                Ok(())
            })?;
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
    _reg_slot: EventRegSlot,
}

impl RegEntry {
    fn new(val: RegValue, init_seq: u64, reg_slot: EventRegSlot) -> Self {
        Self {
            flags: val.flags,
            data: val.data,
            stamps: [
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
                AtomicU64::new(init_seq),
            ],
            _reg_slot: reg_slot,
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
    reg_count: &Arc<AtomicUsize>,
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
                let reg_slot = EventRegSlot::acquire(reg_count)?;
                crate::percpu::user_charged(|| entry.try_reserve(1))
                    .map_err(|_| Error::new(ENOMEM))?;
                let init_seq = initial_trigger_stamp();
                entry.insert(queue_key, RegEntry::new(entry_val, init_seq, reg_slot));
                None
            }
        }
        Entry::Vacant(vac) => {
            let reg_slot = EventRegSlot::acquire(reg_count)?;
            let mut inner = HashMap::default();
            crate::percpu::user_charged(|| inner.try_reserve(1)).map_err(|_| Error::new(ENOMEM))?;
            let init_seq = initial_trigger_stamp();
            inner.insert(queue_key, RegEntry::new(entry_val, init_seq, reg_slot));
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

struct SweepFrame {
    scheme: SchemeId,
    number: usize,
    flags: EventFlags,
    seq: u64,
    hint: usize,
    passes: usize,
    last_count: usize,
    more: bool,
    pending_children: ArrayVec<EventQueueId, MAX_EVENT>,
}

#[must_use]
fn trigger_inner(
    scheme: SchemeId,
    number: usize,
    flags: EventFlags,
    seq: u64,
    done_full: bool,
    pending_children: &mut ArrayVec<EventQueueId, MAX_EVENT>,
    hint: &mut usize,
    mut token: LockToken<'_, L1>,
) -> (bool, usize) {
    let mut matching_keys: ArrayVec<(QueueKey, EventFlags, usize), MAX_EVENT> = ArrayVec::new();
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
                    if matching_keys.is_full() {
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

        let (new_or_flags, repeat_incremented) =
            queue.queue.send_coalesced_locked(event, token.token());
        let state_changed = new_or_flags || (repeat_incremented && !done_full);
        if state_changed {
            let watched = REGISTRY.read(token.token()).contains_key(&RegKey {
                scheme: GlobalSchemes::Event.scheme_id(),
                number: queue_key.queue.into(),
            });
            if watched && !pending_children.contains(&queue_key.queue) {
                pending_children.push(queue_key.queue);
            }
        }
        if let Some(queue) = Arc::into_inner(queue) {
            queue.into_drop(token.token());
        }
    }

    (full, entry_count)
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
    let mut frames: ArrayVec<SweepFrame, MAX_TRIGGER_DEPTH> = ArrayVec::new();
    let mut done: ArrayVec<EventQueueId, MAX_TRIGGER_DONE> = ArrayVec::new();
    let mut nested_triggers = 0usize;

    frames.push(SweepFrame {
        scheme,
        number,
        flags,
        seq: next_trigger_seq(),
        hint: 0,
        passes: 0,
        last_count: 0,
        more: true,
        pending_children: ArrayVec::new(),
    });

    while let Some(frame) = frames.last_mut() {
        if let Some(queue_id) = frame.pending_children.pop() {
            if done.binary_search(&queue_id).is_ok() {
                continue;
            }
            if nested_triggers >= MAX_NESTED_TRIGGERS {
                if !TRIGGER_NESTED_BOUND_LOGGED.swap(true, Ordering::Relaxed) {
                    warn!(
                        "event::trigger nested trigger bound reached: limit={}",
                        MAX_NESTED_TRIGGERS
                    );
                }
                frame.pending_children.clear();
                continue;
            }
            if frames.is_full() {
                if !TRIGGER_DEPTH_BOUND_LOGGED.swap(true, Ordering::Relaxed) {
                    warn!(
                        "event::trigger nesting depth bound reached: depth={}",
                        MAX_TRIGGER_DEPTH
                    );
                }
                continue;
            }
            if !done.is_full() {
                let insert_idx = done
                    .binary_search(&queue_id)
                    .expect_err("checked not in done");
                done.insert(insert_idx, queue_id);
            }
            nested_triggers += 1;
            assert!(nested_triggers <= MAX_NESTED_TRIGGERS);
            frames.push(SweepFrame {
                scheme: GlobalSchemes::Event.scheme_id(),
                number: queue_id.into(),
                flags: EventFlags::EVENT_READ,
                seq: next_trigger_seq(),
                hint: 0,
                passes: 0,
                last_count: 0,
                more: true,
                pending_children: ArrayVec::new(),
            });
            continue;
        }

        if !frame.more {
            frames.pop();
            continue;
        }

        if frame.passes >= MAX_TRIGGER_PASSES {
            if !TRIGGER_BOUND_LOGGED.swap(true, Ordering::Relaxed) {
                warn!(
                    "event::trigger pass bound reached: scheme={:?} number={} seq={} entries={}",
                    frame.scheme, frame.number, frame.seq, frame.last_count
                );
            }
            frames.pop();
            continue;
        }

        let (more, count) = trigger_inner(
            frame.scheme,
            frame.number,
            frame.flags,
            frame.seq,
            done.is_full(),
            &mut frame.pending_children,
            &mut frame.hint,
            token.token(),
        );
        frame.passes += 1;
        frame.last_count = count;
        frame.more = more;
        if !frame.more && frame.pending_children.is_empty() {
            frames.pop();
        }
    }
}
