use alloc::{
    sync::{Arc, Weak},
    vec::Vec,
};
use arrayvec::ArrayVec;
use core::{
    num::NonZeroUsize,
    sync::atomic::{AtomicBool, AtomicUsize, Ordering},
};
use spin::Mutex;
use syscall::{Error, Result, ENOENT, ENOMEM};

use super::memory::{handle_free_action, AddrSpaceWrapper, GenericFlusher, TlbShootdownActions};
use crate::{
    context,
    memory::{get_page_info, Frame},
    sync::CleanLockToken,
};

const MAX_PENDING_CLOSE_ACKS: usize = 32;
const MAX_QUARANTINED_CLOSES: usize = 256;
const MAX_ADDRSPACES_PER_CLOSE: usize = 32;
const MAX_DMA_FREE_ACTIONS: usize = 65_536;
static QUARANTINED_DMA_FRAMES: AtomicUsize = AtomicUsize::new(0);
static DMA_QUARANTINE_OVERFLOW_FRAMES: AtomicUsize = AtomicUsize::new(0);

pub(crate) fn quarantined_frames() -> usize {
    QUARANTINED_DMA_FRAMES.load(Ordering::Relaxed)
}

pub(crate) fn overflow_frames() -> usize {
    DMA_QUARANTINE_OVERFLOW_FRAMES.load(Ordering::Relaxed)
}

#[derive(Default)]
pub(crate) struct CloseAckState {
    abandoned: bool,
    holders: ArrayVec<Arc<QuarantinedFrames>, MAX_ADDRSPACES_PER_CLOSE>,
}

pub(crate) type CloseAck = Mutex<CloseAckState>;

struct Channel {
    id: usize,
    closing: bool,
    ack: Arc<CloseAck>,
}

struct QuarantineState {
    abandoned: bool,
    entries: Vec<Channel>,
}

pub(crate) struct QuarantineTable {
    state: Mutex<QuarantineState>,
}

fn abandon_channels(channels: Vec<Channel>) {
    for channel in channels {
        let holders = {
            let mut state = channel.ack.lock();
            state.abandoned = true;
            core::mem::take(&mut state.holders)
        };
        for frames in holders {
            frames.leak();
        }
        core::mem::forget(channel.ack);
    }
}

impl QuarantineTable {
    pub(crate) fn try_new() -> Result<Self> {
        let mut entries = Vec::new();
        entries
            .try_reserve_exact(MAX_QUARANTINED_CLOSES)
            .map_err(|_| Error::new(ENOMEM))?;
        Ok(Self {
            state: Mutex::new(QuarantineState {
                abandoned: false,
                entries,
            }),
        })
    }

    pub(crate) fn register(&self, id: usize, closing: bool) -> Option<Weak<CloseAck>> {
        let candidate = Arc::try_new(Mutex::new(CloseAckState::default()));
        let mut state = self.state.lock();
        if state.abandoned {
            return None;
        }
        if let Some(channel) = state.entries.iter_mut().find(|channel| channel.id == id) {
            channel.closing |= closing;
            return Some(Arc::downgrade(&channel.ack));
        }
        if state.entries.len() == MAX_QUARANTINED_CLOSES {
            return None;
        }
        let ack = candidate.ok()?;
        let pending = Arc::downgrade(&ack);
        state.entries.push(Channel { id, closing, ack });
        Some(pending)
    }

    pub(crate) fn acknowledge(&self, id: usize) -> Result<()> {
        let removed = {
            let mut state = self.state.lock();
            if state.abandoned {
                return Err(Error::new(ENOENT));
            }
            let index = state
                .entries
                .iter()
                .position(|channel| channel.id == id && channel.closing)
                .ok_or(Error::new(ENOENT))?;
            state.entries.swap_remove(index)
        };
        drop(removed);
        Ok(())
    }

    pub(crate) fn abandon(&self) {
        let drained = {
            let mut state = self.state.lock();
            state.abandoned = true;
            core::mem::take(&mut state.entries)
        };
        abandon_channels(drained);
    }
}

impl Drop for QuarantineTable {
    fn drop(&mut self) {
        let state = self.state.get_mut();
        state.abandoned = true;
        let drained = core::mem::take(&mut state.entries);
        abandon_channels(drained);
    }
}

pub(crate) enum DmaTrackTarget<'a> {
    Current,
    Pending(&'a mut PendingCloseAcks),
    Space(&'a Arc<AddrSpaceWrapper>),
}

pub(crate) fn track_dma_pending(
    pending: Option<Weak<CloseAck>>,
    target: DmaTrackTarget<'_>,
    token: &mut CleanLockToken,
) {
    match target {
        DmaTrackTarget::Pending(acks) => acks.track(pending),
        DmaTrackTarget::Space(space) => {
            space
                .acquire_write(token.downgrade())
                .pending_close_acks
                .track(pending);
        }
        DmaTrackTarget::Current => {
            let current = context::current();
            let mut guard = current.read(token.token());
            let (context, token) = guard.token_split();
            if let Some(space) = context
                .addr_space
                .as_ref()
                .or(context.exiting_addr_space.as_ref())
            {
                space.acquire_write(token).pending_close_acks.track(pending);
            }
        }
    }
}

#[derive(Debug, Default)]
pub(crate) struct PendingCloseAcks {
    entries: Vec<Weak<CloseAck>>,
    overflowed: bool,
}

impl PendingCloseAcks {
    pub(crate) fn track(&mut self, pending: Option<Weak<CloseAck>>) {
        let Some(ack) = pending else {
            self.overflowed = true;
            return;
        };
        self.entries.retain(|entry| entry.strong_count() != 0);
        if self.entries.iter().any(|entry| entry.ptr_eq(&ack)) {
            return;
        }
        if self.entries.len() == MAX_PENDING_CLOSE_ACKS || self.entries.try_reserve(1).is_err() {
            self.overflowed = true;
            return;
        }
        self.entries.push(ack);
    }

    pub(crate) fn is_pending(&self) -> bool {
        self.overflowed || self.entries.iter().any(|entry| entry.strong_count() != 0)
    }

    pub(crate) fn hold(&self, frames: QuarantinedFrames) {
        if frames.count == 0 || !self.is_pending() {
            return;
        }
        if self.overflowed {
            frames.leak();
            return;
        }
        let Ok(mut shared) = Arc::try_new(QuarantinedFrames::default()) else {
            frames.leak();
            return;
        };
        *Arc::get_mut(&mut shared).expect("new frame list is unique") = frames;
        for ack in self.entries.iter().filter_map(Weak::upgrade) {
            let mut state = ack.lock();
            if state.abandoned || state.holders.is_full() {
                drop(state);
                shared.leak();
                return;
            }
            state.holders.push(Arc::clone(&shared));
        }
    }
}

#[derive(Default)]
pub(crate) struct QuarantinedFrames {
    actions: Vec<(Frame, Option<NonZeroUsize>)>,
    count: usize,
    leaked: AtomicBool,
}

impl QuarantinedFrames {
    fn leak(&self) {
        if !self.leaked.swap(true, Ordering::AcqRel) {
            DMA_QUARANTINE_OVERFLOW_FRAMES.fetch_add(self.count, Ordering::Relaxed);
            QUARANTINED_DMA_FRAMES.fetch_sub(self.count, Ordering::Relaxed);
        }
    }
}

impl GenericFlusher for QuarantinedFrames {
    fn queue(
        &mut self,
        frame: Frame,
        contiguous: Option<NonZeroUsize>,
        actions: TlbShootdownActions,
    ) {
        assert!(actions.contains(TlbShootdownActions::FREE));
        if contiguous.is_none() && get_page_info(frame).is_none() {
            return;
        }
        let count = contiguous.map_or(1, NonZeroUsize::get);
        if self.actions.len() == MAX_DMA_FREE_ACTIONS || self.actions.try_reserve(1).is_err() {
            DMA_QUARANTINE_OVERFLOW_FRAMES.fetch_add(count, Ordering::Relaxed);
            return;
        }
        self.actions.push((frame, contiguous));
        self.count = self
            .count
            .checked_add(count)
            .expect("DMA frame count overflow");
        QUARANTINED_DMA_FRAMES.fetch_add(count, Ordering::Relaxed);
    }

    fn free_table(&mut self, frame: Frame) {
        handle_free_action(frame, None);
    }
}

impl Drop for QuarantinedFrames {
    fn drop(&mut self) {
        if self.leaked.load(Ordering::Acquire) {
            return;
        }
        for (frame, contiguous) in self.actions.drain(..) {
            handle_free_action(frame, contiguous);
        }
        QUARANTINED_DMA_FRAMES.fetch_sub(self.count, Ordering::Relaxed);
    }
}
