use alloc::{
    sync::{Arc, Weak},
    vec::Vec,
};
use arrayvec::ArrayVec;
use core::{
    num::NonZeroUsize,
    sync::atomic::{AtomicBool, AtomicUsize, Ordering},
};
use syscall::{Error, Result, ENOENT, ENOMEM};

use super::memory::{handle_free_action, GenericFlusher, TlbShootdownActions};
use crate::{
    memory::{get_page_info, Frame},
    sync::{CleanLockToken, Mutex, L1},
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

type CloseAck = Mutex<L1, ArrayVec<Arc<QuarantinedFrames>, MAX_ADDRSPACES_PER_CLOSE>>;

struct Channel {
    id: usize,
    closing: bool,
    ack: Arc<CloseAck>,
}

pub(crate) struct QuarantineTable {
    entries: Mutex<L1, Vec<Channel>>,
}

impl QuarantineTable {
    pub(crate) fn try_new() -> Result<Self> {
        let mut entries = Vec::new();
        entries
            .try_reserve_exact(MAX_QUARANTINED_CLOSES)
            .map_err(|_| Error::new(ENOMEM))?;
        Ok(Self {
            entries: Mutex::new(entries),
        })
    }

    pub(crate) fn register(
        &self,
        id: usize,
        closing: bool,
        token: &mut CleanLockToken,
    ) -> Option<Weak<CloseAck>> {
        let candidate = Arc::try_new(Mutex::new(ArrayVec::new()));
        let mut entries = self.entries.lock(token.token());
        if let Some(channel) = entries.iter_mut().find(|channel| channel.id == id) {
            channel.closing |= closing;
            return Some(Arc::downgrade(&channel.ack));
        }
        if entries.len() == MAX_QUARANTINED_CLOSES {
            return None;
        }
        let ack = candidate.ok()?;
        let pending = Arc::downgrade(&ack);
        entries.push(Channel { id, closing, ack });
        Some(pending)
    }

    pub(crate) fn acknowledge(&self, id: usize, token: &mut CleanLockToken) -> Result<()> {
        let removed = {
            let mut entries = self.entries.lock(token.token());
            let index = entries
                .iter()
                .position(|channel| channel.id == id && channel.closing)
                .ok_or(Error::new(ENOENT))?;
            entries.swap_remove(index)
        };
        drop(removed);
        Ok(())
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

    pub(crate) fn hold(&self, frames: QuarantinedFrames, token: &mut CleanLockToken) {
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
            let mut holders = ack.lock(token.token());
            if holders.is_full() {
                shared.leak();
                return;
            }
            holders.push(Arc::clone(&shared));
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
        assert!(!self.leaked.swap(true, Ordering::Relaxed));
        DMA_QUARANTINE_OVERFLOW_FRAMES.fetch_add(self.count, Ordering::Relaxed);
        QUARANTINED_DMA_FRAMES.fetch_sub(self.count, Ordering::Relaxed);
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
        if self.leaked.load(Ordering::Relaxed) {
            return;
        }
        for (frame, contiguous) in self.actions.drain(..) {
            handle_free_action(frame, contiguous);
        }
        QUARANTINED_DMA_FRAMES.fetch_sub(self.count, Ordering::Relaxed);
    }
}
