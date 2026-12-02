// SPDX-License-Identifier: MIT
use std::time::Duration;

pub const MIN_PERIOD_NS: u64 = 1_000;
pub const MAX_PERIOD_NS: u64 = 999_999_999;
pub const COST_WINDOW: usize = 8;
pub const MAX_ANCHOR_FRAMES: u64 = 1_000_000;

#[derive(Debug)]
pub struct FrameScheduler {
    period_num_ns: u128,
    period_den: u128,
    period_ns: u64,
    margin_ns: u64,
    costs_ns: [u64; COST_WINDOW],
    cursor: usize,
    estimate_ns: u64,
    anchor_ns: Option<u64>,
    frame_index: u64,
}

impl FrameScheduler {
    pub fn from_timing(clock_khz: u32, htotal: u32, vtotal: u32, margin: Duration) -> Option<Self> {
        let den = u128::from(clock_khz);
        let h = u128::from(htotal);
        let v = u128::from(vtotal);
        if den == 0 || h == 0 || v == 0 {
            return None;
        }
        let num = h.checked_mul(v)?.checked_mul(1_000_000)?;
        let period = (num + den / 2) / den;
        let period_ns = u64::try_from(period).ok()?;
        if !(MIN_PERIOD_NS..=MAX_PERIOD_NS).contains(&period_ns) {
            return None;
        }
        Some(Self {
            period_num_ns: num,
            period_den: den,
            period_ns,
            margin_ns: nanos(margin),
            costs_ns: [0; COST_WINDOW],
            cursor: 0,
            estimate_ns: 0,
            anchor_ns: None,
            frame_index: 0,
        })
    }

    pub fn new(period: Duration, margin: Duration) -> Self {
        let period_ns = nanos(period);
        assert!(
            (MIN_PERIOD_NS..=MAX_PERIOD_NS).contains(&period_ns),
            "frame period must be within MIN_PERIOD_NS..=MAX_PERIOD_NS"
        );
        Self {
            period_num_ns: u128::from(period_ns),
            period_den: 1,
            period_ns,
            margin_ns: nanos(margin),
            costs_ns: [0; COST_WINDOW],
            cursor: 0,
            estimate_ns: 0,
            anchor_ns: None,
            frame_index: 0,
        }
    }

    pub fn period_ns(&self) -> u64 {
        self.period_ns
    }

    pub fn record_render(&mut self, elapsed: Duration) {
        self.costs_ns[self.cursor] = nanos(elapsed);
        self.cursor = (self.cursor + 1) % self.costs_ns.len();
        self.estimate_ns = self.costs_ns.iter().copied().max().unwrap_or(0);
        if self.anchor_ns.is_some() {
            self.frame_index = self.frame_index.saturating_add(1);
            self.rebase_if_needed();
        }
    }

    pub fn next_start_ns(&mut self, now_ns: u64) -> u64 {
        let anchor = match self.anchor_ns {
            Some(a) => a,
            None => {
                self.anchor_ns = Some(now_ns);
                self.frame_index = 1;
                now_ns
            }
        };
        let mut deadline = self.deadline_for(anchor, self.frame_index);
        if deadline <= now_ns {
            let elapsed = u128::from(now_ns.saturating_sub(anchor));
            let next_idx = elapsed
                .checked_mul(self.period_den)
                .map(|scaled| (scaled / self.period_num_ns).saturating_add(1));
            match next_idx {
                Some(idx) if idx <= u128::from(MAX_ANCHOR_FRAMES) => {
                    self.frame_index = idx as u64;
                    deadline = self.deadline_for(anchor, self.frame_index);
                    if deadline <= now_ns {
                        self.frame_index = self.frame_index.saturating_add(1);
                        self.rebase_if_needed();
                        let cur_anchor = self.anchor_ns.unwrap();
                        deadline = self.deadline_for(cur_anchor, self.frame_index);
                    }
                }
                _ => {
                    self.anchor_ns = Some(now_ns);
                    self.frame_index = 1;
                    deadline = self.deadline_for(now_ns, 1);
                }
            }
        }
        assert!(deadline > now_ns);
        let budget = self
            .estimate_ns
            .saturating_add(self.margin_ns)
            .min(self.period_ns);
        deadline.saturating_sub(budget).max(now_ns)
    }

    pub fn next_start(&mut self, now_us: u64) -> u64 {
        self.next_start_ns(now_us.saturating_mul(1_000)) / 1_000
    }

    fn deadline_for(&self, anchor: u64, index: u64) -> u64 {
        assert!(index <= MAX_ANCHOR_FRAMES);
        let num = u128::from(index)
            .checked_mul(self.period_num_ns)
            .expect("frame deadline numerator fits in u128");
        let offset = (num + self.period_den / 2) / self.period_den;
        anchor.saturating_add(u64::try_from(offset).unwrap_or(u64::MAX))
    }

    fn rebase_if_needed(&mut self) {
        if self.frame_index >= MAX_ANCHOR_FRAMES {
            if let Some(anchor) = self.anchor_ns {
                self.anchor_ns = Some(self.deadline_for(anchor, self.frame_index));
                self.frame_index = 0;
            }
        }
    }
}

fn nanos(duration: Duration) -> u64 {
    duration.as_nanos().min(u128::from(u64::MAX)) as u64
}
