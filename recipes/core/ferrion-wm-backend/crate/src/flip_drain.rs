// SPDX-License-Identifier: MIT
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DrainOutcome {
    Completed,
    DisplayChanged,
    TimedOut,
    Disconnected,
}
