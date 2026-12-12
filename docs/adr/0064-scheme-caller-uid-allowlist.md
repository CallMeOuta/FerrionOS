# Scheme caller uid/gid allow-list and vendored `redox-scheme` decoder

Status: accepted

## Context

The kernel supplies the caller's effective `uid` and `gid` on the requests it sends through `UserInner::call`, `UserInner::call_with_fds`, and `UserInner::fmap_inner` (`components/kernel/src/scheme/user.rs`), which `sqe_caller` lists, and on no others. Scheme services receive a `CallerCtx { pid, uid, gid, id }` from `redox-scheme`, so both the decoder and every scheme handler follow a capability-based rule: permission is checked where the kernel supplies the caller's ids (`openat` and the other kernel-supplied requests), and the open handle is the capability after that.

## Decision

- Access is decided at open, where the kernel supplies the caller's `uid` and `gid`, and the handle is the capability from then on: reads, writes, and other data requests on it need no caller identity. Caller-dependent operations (mode, owner, times, names in a directory, passing credentials) use the caller's current ids: from the request where the kernel supplies them (`sqe_caller`), otherwise looked up by `ctx.pid` via `libredox::call::get_proc_credentials` on `/scheme/proc/proc-creds-capability` (as `components/redoxfs` and `virtio-fsd` do). Ids are never taken from a request where the kernel does not supply them.
- Vendor `redox-scheme` `0.13.0` (upstream commit `3514d5696fb8cbbe7d517d37d3074d7cd5cfdded`) once in FerrionOS (`components/base/vendor/redox-scheme`, recorded in `components/upstream.toml`) and once in `ferrion-hardware` (`vendor/redox-scheme`), and wire every in-tree workspace in FerrionOS and `ferrion-hardware` that depends on `redox-scheme` to the vendored path copy via `[patch.crates-io]`.
- In both vendored copies, `sqe_caller` (`src/scheme.rs`, shared by `CallRequest::caller`, `SendFdRequest::caller`, and `RecvFdRequest::caller`) decodes `(uid, gid)` only for the allow-list of kernel-supplied opcodes and returns `(u32::MAX, u32::MAX)` for every other opcode.
- `components/kernel/src/scheme/user.rs` is the single source of truth for the allow-list: every opcode dispatched through `UserInner::call`, `UserInner::call_with_fds`, or `UserInner::fmap_inner` belongs in `sqe_caller`, and every opcode dispatched through `UserInner::call_generic` or with no caller context stays off it. Any kernel change that adds or removes a kernel-supplied opcode must update `sqe_caller` in both vendored copies together.
- All in-tree FerrionOS and `ferrion-hardware` workspaces now resolve `redox-scheme` to the vendored copy. Five fetched recipe source trees remain outside the vendored copy on a named allow-list in `scripts/redox-scheme-vendor-check.py`: `recipes/core/userutils` (tracked in dependencies issue 06; defence in depth because `sudo` reads caller ids only at open), `recipes/core/installer` and `recipes/gui/installer-gui` (the same pinned installer source, fetched once for each recipe; both tracked in `installer/02`), `recipes/gui/orbital` (retired in O5), and `recipes/wip/wayland/ferrion-wm` (client only, no scheme server; tracked in dependencies issue 06).

## Consequences

- Every in-tree FerrionOS and `ferrion-hardware` workspace that depends on `redox-scheme` receives `(u32::MAX, u32::MAX)` for `CallerCtx.uid` and `CallerCtx.gid` on every request where the kernel does not supply caller ids, failing closed if a handler checks `ctx.uid` or `ctx.gid` there.
- `scripts/redox-scheme-vendor-check.py` enforces that the vendored trees in FerrionOS and `ferrion-hardware` have identical hashes, that no in-tree `Cargo.lock` in `components/`, `recipes/`, `sim/`, or `ferrion-hardware` resolves `redox-scheme` from any registry or git source, and that any fetched `recipes/**/source/` `Cargo.lock` present on disk resolves non-vendored `redox-scheme` only for the named allow-list. The fetched scan reads `source/Cargo.lock` to two directories deep (`MAX_FETCHED_SOURCE_DEPTH`) and covers only recipes fetched on that machine; on a fresh clone where fetched `source/` trees are absent, the script explicitly reports each unfetched allow-listed recipe as not checked rather than passing silently.
- `scripts/redox-scheme-vendor-check.py` enforces exact set equality between the packed opcodes dispatched through `call`, `call_with_fds`, and `fmap_inner` in `components/kernel/src/scheme/user.rs` and the allow-list in `sqe_caller` (`components/base/vendor/redox-scheme/src/scheme.rs`), failing closed on any unclassifiable `Opcode::` site in `user.rs`.
- The fetched scheme-server recipes on the allow-list (`userutils`, `installer`, `installer-gui`, and `orbital` until O5 retires it) rely on the audit and the rule until they move onto the vendored copy or are retired; `ferrion-wm` is a client only and its allow-list entry does not hold if it ever gains a scheme server.

## Where

- `components/kernel/src/scheme/user.rs` (single source of truth for which opcodes supply caller ids)
- `components/base/vendor/redox-scheme/src/scheme.rs` (`sqe_caller`)
- `ferrion-hardware` `vendor/redox-scheme/src/scheme.rs` (`sqe_caller`, kept tree-identical to the FerrionOS copy)
- `components/upstream.toml` (vendored revision and license digest)
- `scripts/redox-scheme-vendor-check.py` (enforces tree equality, rejects any non-vendored in-tree `redox-scheme` lockfile across `components/`, `recipes/`, `sim/`, and `ferrion-hardware`, and checks fetched `recipes/**/source/` lockfiles against the named allow-list while reporting unfetched allow-listed recipes as not checked)
