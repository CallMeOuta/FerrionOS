use std::collections::VecDeque;
use std::sync::mpsc;
use std::time::{Duration, Instant};

pub const MAX_PENDING_EVENTS: usize = 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FlipEventKind {
    TargetFlip,
    DisplayChanged,
    Other,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DrainOutcome {
    Completed,
    DisplayChanged,
    PendingFull,
    TimedOut,
    Disconnected,
}

pub fn drain_flip_channel<E, F>(
    pending: &mut VecDeque<E>,
    receiver: &mpsc::Receiver<E>,
    timeout: Duration,
    max_pending: usize,
    mut classify: F,
) -> DrainOutcome
where
    F: FnMut(&E) -> FlipEventKind,
{
    assert!(max_pending > 0);
    assert!(pending.len() <= max_pending);
    if let Some(pos) = pending
        .iter()
        .position(|event| classify(event) == FlipEventKind::TargetFlip)
    {
        pending.remove(pos);
        return DrainOutcome::Completed;
    }
    let deadline = Instant::now() + timeout;
    loop {
        let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
            return DrainOutcome::TimedOut;
        };
        if remaining.is_zero() {
            return DrainOutcome::TimedOut;
        }
        match receiver.recv_timeout(remaining) {
            Ok(event) => match classify(&event) {
                FlipEventKind::TargetFlip => return DrainOutcome::Completed,
                FlipEventKind::DisplayChanged => {
                    if pending.len() >= max_pending {
                        pending.pop_front();
                    }
                    pending.push_back(event);
                    assert!(pending.len() <= max_pending);
                    return DrainOutcome::DisplayChanged;
                }
                FlipEventKind::Other => {
                    if pending.len() >= max_pending {
                        return DrainOutcome::PendingFull;
                    }
                    pending.push_back(event);
                    assert!(pending.len() <= max_pending);
                }
            },
            Err(mpsc::RecvTimeoutError::Timeout) => return DrainOutcome::TimedOut,
            Err(mpsc::RecvTimeoutError::Disconnected) => return DrainOutcome::Disconnected,
        }
    }
}
