# Scheme caller uid/gid allow-list and vendored `redox-scheme` decoder

Status: accepted

## Context

The kernel supplies the caller's effective `uid` and `gid` on the requests it sends through `UserInner::call`, `UserInner::call_with_fds`, and `UserInner::fmap_inner` (`components/kernel/src/scheme/user.rs`), which `sqe_caller` lists, and on no others. Scheme services receive a `CallerCtx { pid, uid, gid, id }` from `redox-scheme`, so both the decoder and every scheme handler follow a capability-based rule: permission is checked where the kernel supplies the caller's ids (`openat` and the other kernel-supplied requests), and the open handle is the capability after that.

## Decision

- Access is decided at open, where the kernel supplies the caller's `uid` and `gid`, and the handle is the capability from then on: reads, writes, and other data requests on it need no caller identity. Caller-dependent operations (mode, owner, times, names in a directory, passing credentials) use the caller's current ids: from the request where the kernel supplies them (`sqe_caller`), otherwise looked up by `ctx.pid` via `libredox::call::get_proc_credentials` on `/scheme/proc/proc-creds-capability` (as `components/redoxfs` and `virtio-fsd` do). Ids are never taken from a request where the kernel does not supply them.
- Vendor `redox-scheme` `0.13.0` (upstream commit `3514d5696fb8cbbe7d517d37d3074d7cd5cfdded`) once in FerrionOS (`components/base/vendor/redox-scheme`, recorded in `components/upstream.toml`) and once in `ferrion-hardware` (`vendor/redox-scheme`), and wire every workspace that depends on `redox-scheme` `0.13` to the vendored path copy via `[patch.crates-io]`.
- In both vendored copies, `sqe_caller` (`src/scheme.rs`, shared by `CallRequest::caller`, `SendFdRequest::caller`, and `RecvFdRequest::caller`) decodes `(uid, gid)` only for the allow-list of kernel-supplied opcodes and returns `(u32::MAX, u32::MAX)` for every other opcode.
- `components/kernel/src/scheme/user.rs` is the single source of truth for the allow-list: every opcode dispatched through `UserInner::call`, `UserInner::call_with_fds`, or `UserInner::fmap_inner` belongs in `sqe_caller`, and every opcode dispatched through `UserInner::call_generic` or with no caller context stays off it. Any kernel change that adds or removes a kernel-supplied opcode must update `sqe_caller` in both vendored copies together.
- The vendored `0.13.0` decoder does not yet cover the five workspaces still on registry `redox-scheme` `0.12` (`components/base/bootstrap` [procmgr and initfs], `components/redoxfs` [and `components/redoxfs/fuzz`], `recipes/core/ferrion-run`, `recipes/core/ferrion-scope`, and `recipes/wip/core/linux-sessiond`) or `recipes/gui/orbital` (`0.11.2`). Those workspaces have been audited and currently follow the rule; any new handler for a non-allow-listed request there must look up caller credentials by `ctx.pid` until each workspace moves onto the vendored `0.13` copy (dependencies issue 04).

## Consequences

- Every workspace that depends on `redox-scheme` `0.13` receives `(u32::MAX, u32::MAX)` for `CallerCtx.uid` and `CallerCtx.gid` on every request where the kernel does not supply caller ids, failing closed if a handler checks `ctx.uid` or `ctx.gid` there.
- `scripts/redox-scheme-vendor-check.py` enforces that the vendored trees in FerrionOS and `ferrion-hardware` have identical hashes and that no `Cargo.lock` resolves `redox-scheme` from git, or `0.13` from a registry.
- No committed host check yet compares the opcodes dispatched through `call`, `call_with_fds`, and `fmap_inner` in `components/kernel/src/scheme/user.rs` against `sqe_caller`; adding that check is tracked in dependencies issue 05.
- The five registry-`0.12` workspaces and `orbital` (`0.11.2`) rely on the audit and the rule until they move onto the vendored `0.13` copy (dependencies issue 04).

## Where

- `components/kernel/src/scheme/user.rs` (single source of truth for which opcodes supply caller ids)
- `components/base/vendor/redox-scheme/src/scheme.rs` (`sqe_caller`)
- `ferrion-hardware` `vendor/redox-scheme/src/scheme.rs` (`sqe_caller`, kept tree-identical to the FerrionOS copy)
- `components/upstream.toml` (vendored revision and license digest)
- `scripts/redox-scheme-vendor-check.py` (enforces tree equality and that no `Cargo.lock` resolves `redox-scheme` from git, or `0.13` from a registry)
