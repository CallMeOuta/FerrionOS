// SPDX-License-Identifier: MIT
use std::cmp::Reverse;
use std::time::Duration;

pub const MAX_MODES_PER_OUTPUT: usize = 64;
pub const MAX_REDUCED_HBLANK: u32 = 160;
pub const EQUAL_REFRESH_TOLERANCE_MHZ: u32 = 500;
pub const MIN_PERIOD_NS: u64 = 1_000;
pub const MAX_PERIOD_NS: u64 = 999_999_999;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OutputMode {
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub clock_khz: u32,
    pub htotal: u32,
    pub vtotal: u32,
    pub is_preferred: bool,
    pub reduced_blanking: bool,
}

impl OutputMode {
    pub fn period_ns(self) -> Option<u64> {
        let clock_khz = u128::from(self.clock_khz);
        let htotal = u128::from(self.htotal);
        let vtotal = u128::from(self.vtotal);
        if clock_khz == 0 || htotal == 0 || vtotal == 0 {
            return None;
        }
        let num = htotal.checked_mul(vtotal)?.checked_mul(1_000_000)?;
        let period = (num + clock_khz / 2) / clock_khz;
        let period_u64 = u64::try_from(period).ok()?;
        if !(MIN_PERIOD_NS..=MAX_PERIOD_NS).contains(&period_u64) {
            return None;
        }
        Some(period_u64)
    }

    pub fn refresh_interval(self) -> Option<Duration> {
        self.period_ns().map(Duration::from_nanos)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ModeRequest {
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: Option<u32>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RequestedOutput {
    pub enabled: bool,
    pub mode: Option<ModeRequest>,
}

impl Default for RequestedOutput {
    fn default() -> Self {
        Self {
            enabled: true,
            mode: None,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ModeResolution {
    pub index: usize,
    pub fallback_from_request: bool,
}

pub fn is_reduced_blanking(width: u32, htotal: u32) -> bool {
    htotal > width && (htotal - width) <= MAX_REDUCED_HBLANK
}

fn pick_highest_refresh_for_size(modes: &[OutputMode], width: u32, height: u32) -> Option<usize> {
    assert!(modes.len() <= MAX_MODES_PER_OUTPUT);
    let max_mhz = modes
        .iter()
        .filter(|m| m.width == width && m.height == height)
        .map(|m| m.refresh_mhz)
        .max()?;
    modes
        .iter()
        .enumerate()
        .filter(|(_, m)| {
            m.width == width
                && m.height == height
                && max_mhz.saturating_sub(m.refresh_mhz) <= EQUAL_REFRESH_TOLERANCE_MHZ
        })
        .min_by_key(|&(idx, m)| (u8::from(m.reduced_blanking), Reverse(m.refresh_mhz), idx))
        .map(|(idx, _)| idx)
}

pub fn pick_default_mode(modes: &[OutputMode]) -> Option<usize> {
    assert!(modes.len() <= MAX_MODES_PER_OUTPUT);
    if modes.is_empty() {
        return None;
    }
    let preferred_idx = modes.iter().position(|m| m.is_preferred).unwrap_or(0);
    let preferred = modes[preferred_idx];
    pick_highest_refresh_for_size(modes, preferred.width, preferred.height)
}

pub fn pick_configured_mode(modes: &[OutputMode], request: ModeRequest) -> Option<usize> {
    assert!(modes.len() <= MAX_MODES_PER_OUTPUT);
    match request.refresh_mhz {
        None => pick_highest_refresh_for_size(modes, request.width, request.height),
        Some(target_mhz) => modes
            .iter()
            .enumerate()
            .filter(|(_, m)| {
                m.width == request.width
                    && m.height == request.height
                    && m.refresh_mhz.abs_diff(target_mhz) <= EQUAL_REFRESH_TOLERANCE_MHZ
            })
            .min_by_key(|&(idx, m)| {
                (
                    m.refresh_mhz.abs_diff(target_mhz),
                    u8::from(m.reduced_blanking),
                    idx,
                )
            })
            .map(|(idx, _)| idx),
    }
}

pub fn resolve_mode(modes: &[OutputMode], request: Option<ModeRequest>) -> Option<ModeResolution> {
    assert!(modes.len() <= MAX_MODES_PER_OUTPUT);
    if let Some(req) = request {
        if let Some(index) = pick_configured_mode(modes, req) {
            return Some(ModeResolution {
                index,
                fallback_from_request: false,
            });
        }
        return pick_default_mode(modes).map(|index| ModeResolution {
            index,
            fallback_from_request: true,
        });
    }
    pick_default_mode(modes).map(|index| ModeResolution {
        index,
        fallback_from_request: false,
    })
}
