# Boot-minted capability handles sealed at startup

Status: accepted

## Context

Slice 1 is implemented; Slices 2 to 6 are planned.

Privileged scheme capabilities in FerrionOS are minted once at startup by their owning service, passed explicitly by file descriptor through `bootstrap` and `init` only to the units that require them, marked `FD_CLOEXEC` by every holder, closed by `init` once boot units have started, and refused with `ENOENT` on any scheme-root path. This generalizes the model established for `PtyAuthority` and `LogSinkAuthority`.

## Decision

### Sealing rule

1. A sealed boot capability has no openable name on its scheme root; attempts to open the retired path return `ENOENT` regardless of caller `uid`.
2. Each sealed capability has a distinct `fpath` reported by its owning scheme so `/scheme/sys/iostat` exposes every live holder.
3. `init` receives boot capabilities from `bootstrap` (or from a scheme provider at startup), sets `FD_CLOEXEC`, passes them only to unit files that explicitly declare the corresponding boolean key, and closes its own copies after `scheduler.step()` finishes booting units.
4. Every holder consumes its capability file descriptor from the environment, unsets the environment variable, sets `FD_CLOEXEC`, and never lets unrelated children inherit it.

### Slice 1 (implemented)

- **`procmgr` `InitCapability` and `init` process handle:** `procmgr` mints a one-shot `Handle::InitCapability` (`fpath` `/scheme/proc/init-capability`) once at startup and passes it to `bootstrap` (closed in `initnsmgr`). `bootstrap` hands it to `make_init`, which opens `"init"` once (`Handle::Init`, `fpath` `/scheme/proc/init`, converted in-place to `Handle::Proc(INIT_PID)` with `fpath` `/scheme/proc/init-proc`), and drops both `InitCapability` and `SchemeRoot` before execing `init`. `InitCapability` refuses any second open with `EEXIST` and asserts `INIT_PID` is not yet registered. `SchemeRoot` refuses `"init"` with `ENOENT`. After boot, `/scheme/proc/init-capability` and `/scheme/proc/init` have zero holders, and `/scheme/proc/init-proc` is held only by `init`.
- **`procmgr` `ProcCredsCapability` (`fpath` `/scheme/proc/proc-creds-capability`):** minted once at `procmgr` startup, handed through `bootstrap` (closed in `initnsmgr`) to `init` (`INIT_PROC_CREDS_CAP`), passed as `PROC_CREDS_CAP_FD` only to units declaring `proc_creds_capability = true`, and closed by `init` after boot. `SchemeRoot` refuses `"proc-creds-capability"` with `ENOENT`.
- **Named holders of `ProcCredsCapability`:**
  - `logd` (`00_logd.service`): stamps every log line with the caller's `uid` looked up by `pid`.
  - `udsd` (`00_udsd.service`): shares a single `Rc<Fd>` across `uds_stream` and `uds_dgram` for peer credential lookups.
  - `ramfs` (`ramfs@.service`): resolves caller credentials for metadata and link/unlink operations (one instance per instantiated template, `ramfs@logging.service` on `desktop`).
  - `redoxfs` (`50_rootfs.service`): resolves caller credentials for `unlinkat`, `fchmod`, `flink`, `frename`, `futimens`, `fchown`, `KEY_CALL`, and lock liveness. A manual post-boot `redoxfs` invocation without `PROC_CREDS_CAP_FD` logs once per mount and fails closed with `EPERM` on operations requiring pid credential lookup without falling back to `ctx.uid` (ADR 0064), while opens, reads, writes, and `mkdir` continue to work.
  - `linux-sessiond` (`10_linux-sessiond.service`): spawns `redoxfs` for `linux-root` and per-session `linux-mem`; keeps its descriptor `FD_CLOEXEC` and passes a `F_DUPFD` duplicate only to spawned `redoxfs` processes, never to `linux-run` or any Linux session program.
  - `pcid-spawner` (`40_pcid-spawner-initfs.service`, `00_pcid-spawner.service`, oneshot, exits after spawning): sets `FD_CLOEXEC` and forwards a `F_DUPFD` duplicate only to PCI drivers whose config sets `proc_creds_capability = true` (`virtio-fsd` in `ferrion-hardware`), closing the duplicate immediately after spawn and its own descriptor on exit.

### Planned slices (not yet implemented)

- **Slice 2 (planned):** Power and clock authorities (`sys/kstop`, `sys/update_time_offset`, `acpi/kstop`) minted by the kernel at boot into `bootstrap` and passed by `init` only to the power and time services.
- **Slice 3 (planned):** `acpi/msr` capability handed only to the unit requiring MSR access rather than every hardware-right unit.
- **Slice 4 (planned):** `inputd` `InputAuthority` split into producer capabilities for input drivers and per-VT consumer/control capabilities for compositors and `fbcond`.
- **Slice 5 (implemented separately):** `LogSinkAuthority` (`/scheme/log/log-sink-authority`, `add_sink` refused with `ENOENT`, `fbbootlogd` closes its handle after attaching).
- **Slice 6 (planned):** Raw audio hardware (`audiohw`) and `netcfg` write capabilities handed to `audiod`, `dhcpd`, and the network settings service.

## Verification

`scripts/vm-test.py boot-capabilities` scans `/scheme/sys/iostat` (with a live positive-control open file descriptor to prove visibility), verifies `pcid-spawner` has exited, verifies retired scheme-root paths return `ENOENT` from a root shell, checks exact `(pid, fd)` holder counts against the sealed-authority table, and starts a `linux-run` session to verify that only the session's `redoxfs` (and no session program) holds `/scheme/proc/proc-creds-capability`. Each later slice appends its authorities to the same table.
