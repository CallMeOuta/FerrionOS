// SPDX-License-Identifier: MIT
use std::collections::VecDeque;
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

use crate::flip_drain::DrainOutcome;
use crate::{BackendEvent, CursorTiming, FlipCompletion, Input, MAX_IN_FLIGHT_FLIPS, MAX_OUTPUTS};

pub const MAX_INPUT_QUEUE_LEN: usize = 1024;
pub const MAX_READ_WIRE_EVENTS: usize = 64;
pub const MAX_ENTRIES_PER_WIRE: usize = 3;
pub const MAX_READ_BATCH_ENTRIES: usize = MAX_READ_WIRE_EVENTS * MAX_ENTRIES_PER_WIRE;
pub const INPUT_QUEUE_HIGH_WATER: usize = 768;
pub const INPUT_QUEUE_LOW_WATER: usize = 512;
pub const MAX_CURSOR_TIMINGS: usize = 32;
pub const MAX_FLIP_COMPLETIONS: usize = MAX_OUTPUTS * MAX_IN_FLIGHT_FLIPS;

const _: () = assert!(MAX_INPUT_QUEUE_LEN > 0);
const _: () = assert!(MAX_READ_WIRE_EVENTS > 0);
const _: () = assert!(MAX_ENTRIES_PER_WIRE >= 3);
const _: () = assert!(INPUT_QUEUE_LOW_WATER < INPUT_QUEUE_HIGH_WATER);
const _: () = assert!(INPUT_QUEUE_HIGH_WATER + MAX_READ_BATCH_ENTRIES <= MAX_INPUT_QUEUE_LEN);
const _: () = assert!(MAX_CURSOR_TIMINGS > 0);
const _: () = assert!(MAX_FLIP_COMPLETIONS > 0);

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct QueueStats {
    pub coalesced_motion: u64,
    pub coalesced_timing: u64,
    pub pauses: u64,
    pub resumes: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PopOutcome {
    pub event: Option<BackendEvent>,
    pub resume_reader: bool,
    pub log_summary: Option<QueueStats>,
}

struct QueueState {
    inputs: VecDeque<Input>,
    cursor_timings: VecDeque<CursorTiming>,
    flips: VecDeque<FlipCompletion>,
    display_changed: bool,
    input_paused: bool,
    closed: bool,
    stats: QueueStats,
    dirty_log: bool,
}

impl QueueState {
    fn new() -> Self {
        Self {
            inputs: VecDeque::with_capacity(MAX_INPUT_QUEUE_LEN),
            cursor_timings: VecDeque::with_capacity(MAX_CURSOR_TIMINGS),
            flips: VecDeque::with_capacity(MAX_FLIP_COMPLETIONS),
            display_changed: false,
            input_paused: false,
            closed: false,
            stats: QueueStats::default(),
            dirty_log: false,
        }
    }

    fn is_empty(&self) -> bool {
        !self.display_changed
            && self.flips.is_empty()
            && self.inputs.is_empty()
            && self.cursor_timings.is_empty()
    }

    fn update_high_water(&mut self) {
        if self.inputs.len() >= INPUT_QUEUE_HIGH_WATER && !self.input_paused {
            self.input_paused = true;
            self.stats.pauses = self.stats.pauses.saturating_add(1);
            self.dirty_log = true;
        }
    }
}

pub struct EventQueue {
    state: Mutex<QueueState>,
    changed: Condvar,
}

impl Default for EventQueue {
    fn default() -> Self {
        Self::new()
    }
}

impl EventQueue {
    pub fn new() -> Self {
        Self {
            state: Mutex::new(QueueState::new()),
            changed: Condvar::new(),
        }
    }

    pub fn can_read_input_batch(&self) -> bool {
        let state = self.state.lock().unwrap();
        if state.input_paused {
            return false;
        }
        assert!(state.inputs.len() < INPUT_QUEUE_HIGH_WATER);
        true
    }

    pub fn is_input_paused(&self) -> bool {
        self.state.lock().unwrap().input_paused
    }

    pub fn input_len(&self) -> usize {
        self.state.lock().unwrap().inputs.len()
    }

    pub fn stats(&self) -> QueueStats {
        self.state.lock().unwrap().stats
    }

    pub fn push_input(&self, input: Input) -> bool {
        let mut state = self.state.lock().unwrap();
        let was_empty = state.is_empty();
        if let Input::Motion(motion) = input {
            if let Some(Input::Motion(slot)) = state.inputs.back_mut() {
                *slot = motion;
                state.stats.coalesced_motion = state.stats.coalesced_motion.saturating_add(1);
                state.dirty_log = true;
                return was_empty;
            }
        }
        assert!(
            state.inputs.len() < MAX_INPUT_QUEUE_LEN,
            "input queue exceeded MAX_INPUT_QUEUE_LEN ({MAX_INPUT_QUEUE_LEN})"
        );
        state.inputs.push_back(input);
        state.update_high_water();
        was_empty
    }

    pub fn push_cursor_timing(&self, timing: CursorTiming) -> bool {
        let mut state = self.state.lock().unwrap();
        let was_empty = state.is_empty();
        if state.cursor_timings.len() >= MAX_CURSOR_TIMINGS {
            *state.cursor_timings.back_mut().unwrap() = timing;
            state.stats.coalesced_timing = state.stats.coalesced_timing.saturating_add(1);
            state.dirty_log = true;
            return was_empty;
        }
        state.cursor_timings.push_back(timing);
        assert!(state.cursor_timings.len() <= MAX_CURSOR_TIMINGS);
        was_empty
    }

    pub fn push_flip(&self, flip: FlipCompletion) -> bool {
        let mut state = self.state.lock().unwrap();
        let was_empty = state.is_empty();
        if state.flips.len() >= MAX_FLIP_COMPLETIONS {
            state.flips.pop_front();
        }
        state.flips.push_back(flip);
        assert!(state.flips.len() <= MAX_FLIP_COMPLETIONS);
        self.changed.notify_all();
        was_empty
    }

    pub fn push_display_changed(&self) -> bool {
        let mut state = self.state.lock().unwrap();
        let was_empty = state.is_empty();
        state.display_changed = true;
        self.changed.notify_all();
        was_empty
    }

    pub fn close(&self) {
        let mut state = self.state.lock().unwrap();
        state.closed = true;
        self.changed.notify_all();
    }

    pub fn pop_event(&self) -> Result<PopOutcome, ()> {
        let mut state = self.state.lock().unwrap();
        let event = if state.display_changed {
            state.display_changed = false;
            Some(BackendEvent::DisplayChanged)
        } else if let Some(flip) = state.flips.pop_front() {
            Some(BackendEvent::FlipComplete(flip))
        } else if let Some(input) = state.inputs.pop_front() {
            Some(BackendEvent::Input(input))
        } else if let Some(timing) = state.cursor_timings.pop_front() {
            Some(BackendEvent::CursorTiming(timing))
        } else if state.closed {
            return Err(());
        } else {
            None
        };

        let mut resume_reader = false;
        if state.input_paused && state.inputs.len() <= INPUT_QUEUE_LOW_WATER {
            state.input_paused = false;
            state.stats.resumes = state.stats.resumes.saturating_add(1);
            state.dirty_log = true;
            resume_reader = true;
        }
        let log_summary =
            if state.inputs.is_empty() && state.cursor_timings.is_empty() && state.dirty_log {
                state.dirty_log = false;
                Some(state.stats)
            } else {
                None
            };
        Ok(PopOutcome {
            event,
            resume_reader,
            log_summary,
        })
    }

    pub fn drain_flip(&self, crtc: u32, timeout: Duration) -> (DrainOutcome, bool) {
        let deadline = Instant::now() + timeout;
        let mut state = self.state.lock().unwrap();
        loop {
            if let Some(pos) = state.flips.iter().position(|flip| flip.crtc == crtc) {
                state.flips.remove(pos);
                return (DrainOutcome::Completed, !state.is_empty());
            }
            if state.display_changed {
                return (DrainOutcome::DisplayChanged, !state.is_empty());
            }
            if state.closed {
                return (DrainOutcome::Disconnected, !state.is_empty());
            }
            let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                return (DrainOutcome::TimedOut, !state.is_empty());
            };
            if remaining.is_zero() {
                return (DrainOutcome::TimedOut, !state.is_empty());
            }
            let (guard, wait_res) = self.changed.wait_timeout(state, remaining).unwrap();
            state = guard;
            if wait_res.timed_out() {
                if let Some(pos) = state.flips.iter().position(|flip| flip.crtc == crtc) {
                    state.flips.remove(pos);
                    return (DrainOutcome::Completed, !state.is_empty());
                }
                if state.display_changed {
                    return (DrainOutcome::DisplayChanged, !state.is_empty());
                }
                if state.closed {
                    return (DrainOutcome::Disconnected, !state.is_empty());
                }
                return (DrainOutcome::TimedOut, !state.is_empty());
            }
        }
    }
}
