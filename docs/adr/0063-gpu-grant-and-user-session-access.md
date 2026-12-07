# ADR 0063: GPU grant for user sessions and ferrion-run narrowing

## Context

Until GP12c, `/etc/login_schemes.toml` omitted `"gpu*"` from `[user_schemes.user]`, so only `root` could open `/scheme/gpu.*` render handles. That blocked unprivileged desktop sessions (`ferrion-wm`, browsers, media players, and Vulkan or OpenGL tools) from reaching the Venus GPU path.

Granting `/scheme/gpu.*` to `user` widens what an unprivileged guest process can ask the GPU driver and QEMU's host Venus render server to decode. That widening therefore waited until GP12b (host-buildable wire decoder simulation plus in-VM hostile request testing) and GP12a ([ADR 0062](0062-gpu-quotas-and-compositor-reserve.md), per-handle and per-UID quotas with a `Control`-anchored compositor reserve) had landed.

## Decision

1. **Every `user` login session receives `"gpu*"` (maintainer decision, Option 1).** `config/base.toml` adds `"gpu*"` to `[user_schemes.user]` in `/etc/login_schemes.toml`, alongside `"display*"` and `"audio"`. `config/login-namespace.toml` adds `"gpu*"` to `[user_schemes.user]` and `[user_schemes.netless]` to keep `netless` defined as `user`'s scheme list minus the network schemes ([ADR 0019](0019-filesystem-configs.md)).
2. **`ferrion-run` withholds `gpu.*` by default.** `SCOPED_SCHEMES` in `recipes/core/ferrion-run/crate/src/lib.rs` does not include `gpu.*`. Ad-hoc `ferrion-run` invocations without `--gpu`, legacy profiles, and agent sessions (`ferrion-run --files ...`, `ferrion-run --clone ...`) receive no `gpu.*` scheme; Mesa's Vulkan loader and EGL platform detect the absence of `/scheme/gpu.*` and fall back to CPU rendering (`lavapipe` and `llvmpipe`) without error.
3. **Explicit opt-in via `--gpu` or manifest `[capabilities.gpu]`.**
   - Ad-hoc sessions may pass `--gpu` to forward the caller's `gpu.*` schemes (`is_gpu_scheme`, matching `gpu.<driver>` with non-empty driver suffix) while still withholding `display*`, `sudo`, `file-scope`, `pty`, and `audio`.
   - Under a manifest ([ADR 0054](0054-app-manifests.md)), `--gpu` is refused with exit status `125` (`grants for <id> come from the grant record, not command-line flags`). Instead, `manifest_policy` computes `allow_gpu = effective_grant(manifest, grants, "gpu")` against `ferrion-manifest`'s catalog (`gpu`, class `Automatic`), so an app declaring `[capabilities.gpu]` receives `gpu.*` unless `/var/lib/ferrion/grants/<uid>.toml` sets `gpu = false`.
   - In nested sessions (`prepare_nested_session`), requesting `--gpu` or launching a manifest with `allow_gpu` when the parent namespace holds no `gpu.*` scheme is refused with exit status `125` (`wider-than-parent: gpu`). A nested session started without `--gpu` from a parent that has `gpu.*` drops `gpu.*`.
4. **What bounds the widening.** Access to `/scheme/gpu.*` in user sessions is bounded by GP12a's per-handle and per-UID memory, window, handle, context, and submission quotas and `Control`-anchored compositor reserve ([ADR 0062](0062-gpu-quotas-and-compositor-reserve.md)) and GP12b's request validation. It is not a security isolation boundary.

## Consequences

- Widening: every `user` login session now reaches `/scheme/gpu.*` when a 3D GPU device is present (maintainer Option 1 decision). `make qemu` keeps `gpu=venus` opt-in until the desktop default is decided separately.
- Verified claim (exact GP12 wording): "A program started without the GPU grant drew on the CPU, and a program with it could not exhaust the driver or stop it with the requests tried." This does not claim isolation, sandboxing, security, or host protection.
- `scripts/vm-test.py gpu-grant` (`scripts/gpu_grant.py` + `gpu-probe grant-exact` on `mesa-cpu` with `gpu=venus`) proves plain `user` GPU access, CPU fallback with zero Venus submits and zero errors under default `ferrion-run` and agent sessions, opt-in `--gpu`, nested anti-widening, and manifest `[capabilities.gpu]` grant and revocation.

## Where it lives

- `config/base.toml`, `config/login-namespace.toml`
- `recipes/core/ferrion-run/crate/src/{lib.rs,launch.rs}`
- `recipes/tests/gpu-probe/{grant_exact.c,main.c,recipe.toml}`, `scripts/gpu_grant.py`, `scripts/vm-test.py` (`gpu-grant`)
