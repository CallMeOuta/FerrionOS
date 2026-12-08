# Blocked kernel waits re-check pending signals under `ContextLock` and re-block on spurious wakes

Status: accepted

## Context

Every soft-blocked kernel wait (`WaitCondition::wait_inner`, `UserInner::call_inner`, `FUTEX_WAIT`/`FUTEX_WAIT64`, and `nanosleep`) previously assumed that any wake from `context::switch` while the thread was still registered on its wait structure (or with `context.wake` still set) meant a signal had arrived, and immediately returned `EINTR` (or sent `Opcode::Cancel` to a user-space scheme). Two classes of non-signal wakes broke that assumption:

- Job-control `SIGSTOP`/`SIGCONT` transitions a soft-blocked context to `Status::HardBlocked` and later back to `Status::Runnable` without setting any pending unmasked signal bit (kernel issue 31). On `SIGCONT`, the blocked thread woke from `context::switch` and returned spurious `EINTR`, forcing system daemons (`zerod`, `udsd`, `randd`, `nvmed`) onto retry paths and breaking blocking syscalls across stop-and-continue.
- A late `ContextVerb::Interrupt` from a coalesced signal or direct status-handle interrupt unblocks a soft-blocked context when `being_sigkilled` is false and `currently_pending_unblocked` is `0` (kernel issue 40).

In addition, when a timed wait (`EventQueue::read_with_timeout`, timed `futex`, or `nanosleep`) is stopped past its deadline, the scheduler's timer sweep in `components/kernel/src/context/switch.rs` drops the timer entry without clearing `context.wake` because `guard.status.is_soft_blocked()` is false while `HardBlocked`. Without a deadline re-check after `context::switch`, simply re-blocking on continue would either re-arm a past deadline or hang if `wake` were cleared prematurely.

## Decision

- Re-check pending signals after taking `ContextLock` on every non-notify wake across all four kernel blocking wait sites (`WaitCondition::wait_inner`, `UserInner::call_inner`, `FUTEX_WAIT`/`FUTEX_WAIT64`, and `nanosleep`). When neither `being_sigkilled` nor `currently_pending_unblocked` is set, re-block atomically while still holding the wait structure's lock (`WaitCondition.state` `L3`, `UserInner.states` `L1`, `FUTEXES` `L1`, or `ContextLock` `L4` for `nanosleep`) and keep `context.wake` intact so `switch.rs` re-inserts the timer on the next switch.
- On timed waits (`WaitCondition::wait_inner` when `context.wake.is_some()` on entry, timed `futex`, and `nanosleep`), read `crate::time::monotonic` right after `context::switch` before taking the wait lock. If `context.wake` is already `None` (normal timer expiry) or `now >= deadline` (stopped past the deadline while `HardBlocked`), clear `context.wake = None`, remove the waiter entry, and exit along the timeout path immediately instead of re-blocking or returning `EINTR`.
- Do not save and restore soft-block wait state across `SIGSTOP`/`SIGCONT`. A wait condition or futex can be notified and a timer deadline can expire while a context is `HardBlocked`; restoring pre-stop state on `SIGCONT` would either lose wake-ups that occurred while stopped or strand a thread whose timer entry `switch.rs` already dropped without clearing `context.wake`. Re-checking the live wait structure, signal bits, and monotonic clock after `context::switch` handles concurrent notifications, expired deadlines, and unexpired deadlines uniformly.
- Track teardown explicitly in `WaitCondition` via `WaitState { contexts, dropping: bool }` under the `L3` mutex. `inner_drop` sets `state.dropping = true` and drains and unblocks all remaining waiters; `wait_inner` checks `state.dropping` on entry and before re-blocking on wake so a waiter can never re-block on a dropping condition. Every existing `WaitCondition::into_drop` caller is already gated by `Arc::into_inner` while waiters hold cloned `Arc` references (`components/kernel/src/event.rs` and `components/kernel/src/scheme/event.rs` for `EventQueue`, `components/kernel/src/scheme/mod.rs` into `components/kernel/src/scheme/user.rs` for `UserInner`, `components/kernel/src/scheme/pipe.rs` for `Pipe`, and `Arc<Session>` in `components/kernel/src/ptrace.rs`); `dropping` ensures teardown remains fail-closed even if a drop path ever runs concurrently with a waiter.
- Keep `sigabi.rs` memory orderings unchanged. `unblock_context` releases `ContextLock`, and every wait re-check acquires `ContextLock` before reading `being_sigkilled` and `currently_pending_unblocked`, establishing happens-before visibility for signal bits across `x86_64`, `aarch64`, and `riscv64gc`.
- Each wait loop takes `context::current()` after `context::switch` and drops it, along with any guard borrowed from it, before the next switch, because the returned `Ref` borrows the per-CPU current-context `RefCell` that `set_current_context` borrows mutably during `context::switch`.

## Consequences

- The kernel guarantee is plain with no exceptions: a blocked wait returns only when its condition is signalled or a signal is pending. A timed wait's deadline counts as its condition.
- `UserInner::call_inner` no longer sends `Opcode::Cancel` to a user-space scheme on a spurious wake when no signal is pending.
- `blocked-wait` gates `CTRL-STOP` raw and libc `EINTR` at `0/10`, all five `CTRL-INTR` paths at `0/10` `EINTR`, all six `CTRL-TIMED-STOP` cases (short and past deadline across `nanosleep`, `futex`, and `event`) at `0/5` `EINTR` and `0` early returns, and `stale_eintr == 0` across every sweep part.
- `daemon-continue` gates `warnings == 0` for `zerod`, `nvmed`, `udsd`, and `randd` across stop-and-continue, and `sigcont-delivery` promotes its seven `*_stop_cont` rows from informational to gated.
- [ADR 0058](0058-sigcont-default-ignore.md) consequences are updated to reflect the gated `*_stop_cont` rows, `daemon-continue` `warnings == 0`, `ctrl_stop` measuring `0`, and the plain blocked-wait guarantee.

## Where

- `components/kernel/src/sync/wait_condition.rs` (`WaitState`, `WaitCondition::wait_inner`, `WaitCondition::inner_drop`)
- `components/kernel/src/scheme/user.rs` (`UserInner::call_inner`)
- `components/kernel/src/syscall/futex.rs` (`futex`)
- `components/kernel/src/syscall/time.rs` (`nanosleep`)
- `recipes/tests/blocked-wait-probe/blocked-wait-probe.c`, `recipes/tests/sigcont-probe/sigcont-probe.c`, `scripts/vm-test.py` (`test_blocked_wait`, `test_daemon_continue`, `test_sigcont_delivery`)
