# FerrionOS's own programs use a capability interface; POSIX is the compatibility layer

Status: accepted

## Context

POSIX gives every process ambient authority and interrupts it asynchronously:

- Any process may name any path in one shared tree, and any process or process group by number.
- `fork` copies the whole process (its file table, its threads' state, its signal state), and `exec` must then decide what survives.
- A signal can arrive at any instruction, so any blocking call can end with `EINTR`, and every library has to restore its state around one.
- `setuid` raises privilege from a file bit, on the caller's own request.

FerrionOS keeps finding defects in exactly these places. These turned up in two days, 2026-11-27 and 2026-11-28:

- a stop and continue that makes a blocked wait return `EINTR` with no signal pending;
- the `SIGCONT` a shell sends to each job interrupting the job's first blocking call;
- blocked signals whose action is ignore being discarded instead of kept pending for `sigwait`;
- a dynamically linked program losing its inherited `SIG_IGN` and signal mask across `exec`;
- by reading the code, a forked child keeping its parent's thread identity, so a signal it sends itself may reach the parent.

Each is fixed to match Linux, because ported programs depend on the behavior, and each fix is subtle because the interface is.

The system underneath is already closer to a capability design than POSIX is:

- Resources are opened through named schemes and used through file descriptors, and each process has its own namespace of schemes. `ferrion-run` ([ADR 0014](0014-ferrion-run.md)) starts a program in a narrower namespace, and `ferrion-scope` serves a session's files from its grants.
- procmgr hands out process and process-group handles. A signal sent through one (`PidfdCall::SendSignal`) is checked against the creator's session and user ids.
- Privilege comes from the `sudo` daemon for named operations, and files are installed without setuid or setgid bits.
- Every app has a manifest, and what it may reach is the intersection of its manifest and the owner's grants ([ADR 0054](0054-app-manifests.md)).
- `posix_spawn` (`Sys::spawn` in `components/relibc/src/platform/redox/mod.rs`) already creates the child through procmgr rather than by `fork`. It still starts the child from a copy of the caller's file table with the close-on-exec descriptors removed ([ADR 0049](0049-fork-file-table-and-grants.md), [ADR 0050](0050-exec-runtime-handles.md)).

Fuchsia's Zircon kernel is the most complete existing design of this kind. Every resource is a handle with rights, a process starts by spawn with the handles it is given, there is no `fork` and no Unix signal, and services talk over typed channels. WASI 0.2 applies the same idea to sandboxed WebAssembly programs. FreeBSD's Capsicum lets a POSIX process give up ambient authority after it starts.

## Decision

FerrionOS has two interfaces: a native interface for its own programs, and POSIX for ported ones.

### The native interface

New code FerrionOS writes for its own programs and services uses a capability interface: the toolkit in `components/ferrion-ui`, FerrionOS's own daemons and tools, and every app whose manifest says `kind = "native"`. Existing code moves over as each slice reaches it. Its rules:

1. **Handles, not names.** A native process reaches a resource only through a handle it was given at start or received later. It doesn't look up processes by number, and it opens paths only inside the namespace it was started with.
2. **Spawn, not fork.** A native process starts a child from an executable and an explicit list of handles. The child's file table starts empty and holds exactly those handles. Nothing is inherited by default.
3. **No signals.** Stopping, continuing and ending a process are requests on its process handle. The events a program waits for (a child exiting, a timer, readiness, a request to quit) arrive on an event queue it reads. Native calls never return `EINTR`.
4. **Deadlines, not interruption.** Every native wait takes a deadline. It ends with its result, with the deadline, or with the end of the handle it waits on ([ADR 0024](0024-tigerstyle.md)).
5. **Privilege from a broker.** Rights beyond a program's own handles come from a broker that grants named operations, such as the `sudo` daemon or the manifest broker. Nothing raises privilege from a file bit.
6. **Attenuation.** A handle passed on may carry fewer rights than the one held, never more.

The interface is a Rust crate that the toolkit and FerrionOS's services use. App authors normally reach it through the toolkit. Slice N1's commit names the crate and its first calls.

### The compatibility layer

relibc's POSIX stays for ported programs: `bash`, `ion`, Firefox, the COSMIC apps, and the programs of the Linux and Windows layers. It keeps `fork`, signals, job control and sessions, and it behaves like Linux wherever a ported program depends on the behavior. It grants nothing of its own: a ported program reaches only what its namespace and its manifest's grants give it ([ADR 0054](0054-app-manifests.md)). Defects in it are fixed, not left in place to push programs towards the native interface.

### Slices

- **N1, spawn with an explicit handle list.** A native spawn whose child starts with an empty file table and only the listed handles. Its first user is the toolkit's launcher for the out-of-process file chooser (`components/ferrion-ui/crates/rune/src/file_dialog/chooser/process.rs`), which uses `std::process::Command` today. Red: the child's descriptor listing shows the parent's other descriptors. Green: it shows only the listed ones.
- **N2, process control on the handle.** Requests to end, stop and continue a process, and its exit event, on a process handle, with nothing delivered to the target's signal handlers.
- **N3, native waits.** Event-queue waits with deadlines and no `EINTR`, for the native crate's I/O.
- **N4, the check.** A host check, like `no-x11-check`, that fails when native code calls `fork`, `kill`, `signal`, `sigaction` or `setuid`, or opens a path outside its declared namespace roots. Existing uses go in a baseline that only shrinks.

Each slice is a measured target with its red first ([ADR 0026](0026-measured-targets.md)). Until a slice passes on a built image, its rule is planned.

## Consequences

- Native FerrionOS programs aren't source-portable to other systems through this interface. The toolkit hides most of it, and ported programs are unaffected.
- Rust's `std::process` and `std::os::unix` go through relibc's POSIX layer. FerrionOS's own code uses the native crate wherever the crate covers the call, and N4's baseline records the uses that remain.
- FerrionOS maintains both interfaces, and the POSIX one still follows Linux's behavior. New authority checks go into the native one.
- A ported program can't adopt the native rules after it starts. A Capsicum-like mode for ported programs is a later decision, not part of this record.
- Two related decisions stay with the maintainer: whether FerrionOS declares it never honours setuid bits, and whether a security default may break a ported program that then needs a per-app switch.

## Where

- The POSIX layer: `components/relibc`.
- Process creation: `Sys::spawn` in `components/relibc/src/platform/redox/mod.rs`; `fork_impl` and `fexec_impl` in `components/relibc/redox-rt/src/proc.rs`.
- Process and process-group handles: procmgr, in `components/base/bootstrap/src/procmgr.rs`.
- Namespaces and scopes: `ferrion-run` and `ferrion-scope` ([ADR 0014](0014-ferrion-run.md)).
- Manifests and grants: [ADR 0054](0054-app-manifests.md).
