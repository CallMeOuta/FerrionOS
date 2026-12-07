# ADR 0062: GPU per-handle and per-uid quotas and the Control-anchored compositor reserve

## Context

Before a non-root user session can reach `/scheme/gpu.*` (GP12c), a single client on the render scheme must not be able to exhaust the host-visible BAR window (`4096 MiB` on QEMU Venus), host blob memory, device contexts (`256`), open render handles, or the command submission queue (`256`), and must not starve the display compositor (`ferrion-wm`) even when the compositor and its Wayland clients share the same UID (test sessions under `uid=0` and user sessions under OrbitalExit O1a).

Per-handle caps alone do not bound a process: a client can open multiple render handles and multiply any per-handle limit. Meanwhile, tying a compositor reserve to any open `display.*` `DrmHandle` is spoofable today because `[user_schemes.user]` still grants `"display*"` (T23) and `SchemeRoot::openat` accepts direct opens from unprivileged users (relied on by `graphics-bounds-probe`).

## Decision

### 1. Measured baseline and named quota constants

Peaks were measured on QEMU Venus (`host_visible_window = 4096 MiB`) across `desktop-gpu` (`ferrion-wm`), `vkcube`, `wgpu-window` (`wgpu-hello-window`), and `firefox-gpu` (WebRender in the parent):

| Workload / Process | Role | Handles | Contexts | Blobs | Blob bytes | Mapped window | In-flight submits |
|---|---|---:|---:|---:|---:|---:|---:|
| `ferrion-wm` (`desktop-gpu`) | compositor | 2 | 1 | 20 | 44.64 MiB | 35.67 MiB | 8 |
| `vkcube --c 600` | client | 1 | 1 | 14 | 24.29 MiB | 17.39 MiB | 8 |
| `wgpu-hello-window` | client | 1 | 1 | 8 | 80.04 MiB | 73.13 MiB | 9 |
| `firefox` (WebRender parent) | client | 1 | 1 | 24 | 41.85 MiB | 26.23 MiB | 5 |
| Global peak (`ferrion-wm` + `wgpu-window`) | global | 3 | 2 | 21 | 112.04 MiB | 97.34 MiB | 9 |
| Global peak (`ferrion-wm` + `firefox-gpu`) | global | 3 | 2 | 38 | 79.75 MiB | 56.34 MiB | 5 |

Every limit is defined as a single named constant in `drivers/graphics/driver-graphics/src/quota.rs` in `ferrion-hardware`, sized as a multiple of these demo, Firefox, and compositor peaks. Larger workloads such as games (GP10, DXVK) will re-measure and may raise these constants in one line each:

- Display control holders: `MAX_CONTROL_DISPLAY_HOLDERS = 16` (`ENOMEM` at bound; never silently dropped).
- Mapped host-visible BAR window (`ENOMEM` at bound, charged by full `blob.size` on first map and refunded on last unmap or handle close): `MAX_MAPPED_BYTES_PER_HANDLE = 512 MiB`, `MAX_MAPPED_BYTES_PER_UID = 1024 MiB`, `COMPOSITOR_WINDOW_RESERVE_BYTES = 256 MiB` (clamped to `window_total / 4` on smaller BARs; non-compositor global pool is `window_total - reserve`).
- Live created blob bytes (`ENOMEM` at bound): `MAX_BLOB_BYTES_PER_HANDLE = 512 MiB`, `MAX_BLOB_BYTES_PER_UID = 1024 MiB`, `MAX_BLOB_BYTES_GLOBAL = 2048 MiB`, `COMPOSITOR_BLOB_BYTES_RESERVE = 256 MiB` (non-compositor global pool `1792 MiB`), `MAX_BLOBS_PER_UID = 4096`.
- Render handles and contexts (`ENOMEM` at bound): `MAX_RENDER_HANDLES_PER_UID = 64`, `MAX_RENDER_HANDLES_GLOBAL = 512`, `COMPOSITOR_HANDLES_RESERVE = 16`, `MAX_CONTEXTS_PER_UID = 32`, `MAX_CONTEXTS_GLOBAL = 256`, `COMPOSITOR_CONTEXTS_RESERVE = 8` (non-compositor global pools `496` handles and `248` contexts).
- In-flight submits: `MAX_IN_FLIGHT_SUBMITS_PER_HANDLE = 32`, `MAX_IN_FLIGHT_SUBMITS_PER_UID = 64`, `MAX_IN_FLIGHT_SUBMITS_GLOBAL = 256`, `COMPOSITOR_IN_FLIGHT_RESERVE = 32` (non-compositor global pool `224`), `MAX_PENDING_EXECBUF_WAITS_PER_HANDLE = 64`.

### 2. Two-bucket accounting and creator-charged blobs

Each request classifies the calling PID at request time against the live latched compositor-holder set into either `QuotaBucket::Compositor` or `QuotaBucket::Client(owner_uid)`, charges that bucket, and refunds to the exact same bucket on release. `owner_uid` is recorded from `RenderRoot::openat` because the kernel carries `CallerCtx.uid` on `Opcode::OpenAt` (`kopenat`) while `Opcode::Call` (`call_generic` in `components/kernel/src/scheme/user.rs`) carries `CallerCtx.pid` only and leaves `args[5]` for handle/metadata passing. Non-compositor per-UID caps charge only `Client(owner_uid)` handles so a hostile client sharing a UID with `ferrion-wm` cannot starve the compositor.

Every created `SharedBlob` carries a `Drop` guard (`BlobQuotaGuard`) inside `SharedBlobInner` so the creator's UID remains charged even after PRIME export and creator handle close until the last reference drops. Closing or killing a client (`SIGKILL`) drops its handles, unmaps its slots, and refunds 100% of its unshared charges.

### 3. Wait-based submit backpressure

Mesa Venus treats an `EXECBUFFER` error as device loss. When a non-compositor caller reaches `MAX_IN_FLIGHT_SUBMITS_PER_HANDLE`, `MAX_IN_FLIGHT_SUBMITS_PER_UID`, or the non-compositor global pool (`224`), `driver-graphics` parks the request in `PendingWait::Execbuffer` (`EWOULDBLOCK`, as in [ADR 0030](0030-gpu-submission-and-fences.md)) until any blocking submission's `FenceLeaf` signals and wakes the scheme loop. Only exceeding `MAX_PENDING_EXECBUF_WAITS_PER_HANDLE` (`ENOMEM`) or the device's global 256 queue (`EBUSY` in `virtio-gpud`) returns an error.

### 4. Control-anchored compositor reserve (independent of T23)

`GraphicsResource::Control` is created once at scheme startup and handed exclusively to `inputd`, whose scheme `"input"` is absent from `[user_schemes.user]`. `inputd` opens VT display handles via `Control::openat` and returns them immediately via `OpenResult::OtherScheme` (`components/base/inputd/src/main.rs`) with no intervening calls, and `ferrion-wm` scrubs `FERRION_INPUT_CONSUMER_FD` and non-`CLOEXEC` descriptors before spawning clients.

`DrmHandle` distinguishes `from_control` handles opened via `Control::openat` from direct `SchemeRoot::openat` opens. On the first `call()` from a PID other than the `Control::openat` opener (`inputd`), a `from_control` handle latches `holder_pid` once and never re-latches; `on_close` removes that entry. Display handoffs and compositor restarts open a new `Control` handle that latches the new PID cleanly. `SchemeRoot::openat` rules are not changed here (T23); the reserve does not depend on removing `"display*"` from user namespaces. `fbcon`'s `Control`-opened display handles also qualify for the reserve, which is harmless because `fbcon` opens no render handle.

## Consequences

- `gpu-quota` in `scripts/vm-test.py` (`scripts/gpu_quota.py`, `recipes/tests/gpu-probe-quota`) proves: a `user` process with a `SchemeRoot`-opened display handle gets no reserve, a `ferrion-wm`-spawned client has no display fd and no reserve, exhausting the 1792 MiB shared pool plus flooding 512 submits stalls the flooder without crashing while `ferrion-wm` keeps flipping on GBM with `copy_us=0`, restarting `ferrion-wm` onto a new `Control` handle under exhaustion re-anchors the reserve, and `SIGKILL` refunds 100% for the next client.
- GP10 (games/DXVK) must re-measure peak blob and window usage and adjust the named constants in `quota.rs` if needed.

## Where it lives

- `drivers/graphics/driver-graphics/src/quota.rs` and call sites in `lib.rs`, `handle.rs`, `blob.rs`, `render.rs`, `submit.rs`, `ioctl/virtgpu.rs` (`ferrion-hardware`).
- `drivers/graphics/virtio-gpud/src/{blob.rs,render.rs}` (`ferrion-hardware`).
- `recipes/tests/gpu-probe-quota/`, `scripts/gpu_quota.py`, `scripts/vm-test.py` (`gpu-quota`).
