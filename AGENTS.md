# FerrionOS

This repository cross-compiles FerrionOS and assembles its bootable images. The kernel, relibc, base and RedoxFS are edited here, under `components/`. The drivers live in a second repository, `ferrion-hardware`, pinned by `recipes/core/drivers/recipe.toml` ([ADR 0047](docs/adr/0047-drivers-in-ferrion-hardware.md)). Most other components (bootloader, installer, ports) are fetched at build time.

# Task Guides

Read the matching guide before starting:

- Writing or changing a `recipe.toml` or its patches: [`agents/skills/recipes.md`](agents/skills/recipes.md)
- Changing what an image contains, `config/**/*.toml`: [`agents/skills/filesystem-configs.md`](agents/skills/filesystem-configs.md)
- Changing code in `components/`, in `ferrion-hardware` drivers, or inside a fetched recipe's `source/`: [`agents/skills/component-sources.md`](agents/skills/component-sources.md)
- Changing the cookbook, the Rust build tool under `src/`: [`agents/skills/cookbook.md`](agents/skills/cookbook.md)
- Changing `Makefile`, `mk/*.mk`, the bootstrap scripts, `scripts/` or `podman/`: [`agents/skills/build-scripts.md`](agents/skills/build-scripts.md)
- Building an image or booting one in QEMU: [`agents/skills/images-and-qemu.md`](agents/skills/images-and-qemu.md)

# Reference

- Choosing the check that proves a change, or about to start a build: [`docs/testing.md`](docs/testing.md)
- Relying on something you remember about the system's components, or a port, test or boot failing in hardware, networking, terminals and PTYs, the filesystem or POSIX and relibc: [`docs/platform-state.md`](docs/platform-state.md)
- How a `make` run becomes an image, where a setting comes from, what a target name means: [`docs/build-system.md`](docs/build-system.md)
- What still comes from upstream's servers and repositories: [`docs/upstream.md`](docs/upstream.md)
- Writing a commit message, or any text a user or reader sees, or reusing work linked from an issue: [`docs/code-policy.md`](docs/code-policy.md)
- Why the code is the way it is, before changing an area or reversing a choice: the decision records in [`docs/adr/`](docs/adr/README.md)
- Roadmaps, when `plans/` exists on this machine (it is kept out of git, so a clone has none): `plans/kernel-roadmap.md` before setting up hosting or forks or starting kernel, relibc or RedoxFS work; `plans/product-roadmap.md` before deciding what to build next for users; `plans/linux-driver-compat.md` before porting a Linux driver; `plans/performance-roadmap.md` before changing a build flag, a hot path or a hardening default; `plans/security-roadmap.md` as Security says.

New documentation goes where its genre lives: task procedure in `agents/skills/`, reference in `docs/`, user documentation in the FerrionOS Book, `book/`.

# Agent skills

- Issue tracker: local Markdown files under `.scratch/`, kept out of git. Read `docs/agents/issue-tracker.md` before creating or updating an issue, or raising a decision for the maintainer.
- Triage: a role is written as an issue's `Status:` line; `docs/agents/triage-labels.md` lists the values.
- Domain docs: single-context, with ADRs in `docs/adr/` and an optional `GLOSSARY.md` at the root. `docs/agents/domain.md` says how to use them.

# Rules

- The code in this repository is the source of truth. The book in `book/` lags behind it: where they disagree, follow the code.
- A failure that also happens without your change is pre-existing. Report it with its log and move on.
- Code brought in from another project keeps its license notice and names its source.
- Code carries no comments ([ADR 0001](docs/adr/0001-no-code-comments.md)). A decision goes into an ADR in `docs/adr/`, and a hack or an unfinished state into an issue. What stays: license, copyright and source notices, directives a tool reads, the documentation of make targets, build variables and emulator options in `Makefile` and `mk/*.mk`, and the reason for a setuid, setgid or world-write `mode`. After deleting comments, run `python3 scripts/comment-check.py --update`.
- Code brought in byte-exact (patches, fetched `source/`) and imported lines under `components/` keep their comments; new code there carries none. In the kernel, relibc, base and RedoxFS trees, only an upstream merge or the port of a patch written before the trees moved here may run `scripts/components-check.py --rebaseline <name>`; [ADR 0027](docs/adr/0027-monorepo.md) has the rules for the other trees.
- Code FerrionOS owns follows TigerStyle ([ADR 0024](docs/adr/0024-tigerstyle.md)): every loop, queue, buffer and retry has a named upper bound with a defined error at it, invariants are asserted where they are relied on, and services allocate from bounded pools.
- Agents write no unit tests ([ADR 0025](docs/adr/0025-tests-without-unit-tests.md)). A change is proven by a VM check in `scripts/vm-test.py`, a differential test against a reference system, or a deterministic simulation test, red before the change and green after.
- A task names its measure and target, or the check whose red-to-green defines done, and the numbers before and after go into the commit message ([ADR 0026](docs/adr/0026-measured-targets.md)).
- A single source of truth stays in code, and documents point at it instead of copying it: make targets in the comments of `Makefile` and `mk/*.mk`, build variables in `mk/config.mk`, emulator options in `mk/qemu.mk`, cookbook commands and `COOKBOOK_*` variables in `REPO_HELP_STR` (`src/bin/repo/main.rs`), recipe keys in `src/recipe.rs`, and upstream tree revisions and license digests in `components/upstream.toml`. Update those when behavior changes.

# Security

FerrionOS is unhardened today. Before changing accounts, file modes, scheme lists, compiler or linker flags, a recipe's `[source]`, or a download in `mk/` or `podman/`, and before writing that FerrionOS protects against something, apply the rules below, and read `plans/security-roadmap.md` when it exists on this machine: its "FerrionOS today" table is the wording to use, and its items say where each change belongs.

- Claim a protection only with evidence that shows it on a built image, such as a boot test. Without it, write "planned" and name the roadmap item (for example, signed drivers are planned under S13, [ADR 0047](docs/adr/0047-drivers-in-ferrion-hardware.md)).
- The accounts in `config/dev-accounts.toml` (`root` with the password `password`, `user` with an empty password in group `sudo`) are dev credentials. A config has them only when it includes that file, directly or through another config such as `config/minimal.toml`. An image that leaves the build machine carries its own accounts.
- A new input arrives pinned: a tree under `components/` is pinned by this repository's history and recorded in `components/upstream.toml`, a git recipe (including `recipes/core/drivers/recipe.toml`) has `rev`, a tar recipe has `blake3`, and a download in a makefile or script is checked against a sha256 the way `ch_download` in `mk/ch.mk` does. Before moving an existing pin, read [ADR 0002](docs/adr/0002-pinned-versions.md), which lists the ones held back on purpose.
- Privilege comes from the `sudo` daemon. Files are installed without setuid or setgid bits, and a new `mode` with a setuid, setgid or world-write bit carries a comment saying why.
- Cryptography follows [ADR 0061](docs/adr/0061-cryptography-policy.md). Read it before choosing an algorithm, a TLS, SSH or Wi-Fi setting, or a crypto dependency, because it is stricter than common defaults: hybrid X25519+sntrup761, ChaCha20-Poly1305 or XChaCha20-Poly1305, AES-256 only on AES hardware, TLS 1.3 only, and four named exceptions. `python3 -I scripts/crypto-policy-check.py` checks it.
- A change that widens access is named in your report with its reason: a scheme added to `/etc/login_schemes.toml` or `/etc/contain.toml`, an account or group membership, a service started at boot, a hardening flag turned off for a recipe, an option added to `PODMAN_OPTIONS`.
- A hardening default ships with its toggle, its note and its check, as "How a hardening change ships" in the roadmap describes.
- A weakness found in a fetched component goes to the maintainer privately, with the file and commit, and stays out of public trackers.
- Personal information stays out of the repository and its history: no names, account handles, e-mail addresses, home-directory paths or details of anyone's machine, in files or in commit messages. Write "the maintainer" for the person who decides. Evidence names the build machine only by QEMU's version or the instruction sets a measurement needs, never by its GPU, CPU model, driver, clock or kernel version.

# Naming

- Write `FerrionOS` wherever text names the OS or project this repository builds: prose, comments, messages, package descriptions, labels a user sees.
- The name of the upstream project is never written in FerrionOS's text, the book, docs and links included. Where the fact matters, write "upstream" ("the upstream project", "upstream's packages"). There are three exceptions:
  1. Legal notices: the copyright line in `LICENSE`, copyright and license headers in code and in `*.patch` files, and `authors` in `Cargo.toml` files.
  2. Identifiers and strings that other software matches, which would break if renamed: target triples such as `x86_64-unknown-redox`, crate, package, recipe, file and directory names (RedoxFS, relibc, `redox_syscall`, `redox.patch`), make and environment variables (`HOSTED_REDOX`), the `uname -s` value the kernel reports and code compares, `ID_LIKE` in os-release, and URLs that code or a recipe fetches. Prose may name a component by its identifier. Before renaming such a string, `rg` it across the repository, then rename every use together or keep it.
  3. Files applied byte-exact from upstream: `*.patch` files, anything under a fetched recipe's `source/`, and imported upstream lines under `components/` baselined in `scripts/naming-check.baseline.jsonl`.
- `README.md` and the book's introduction (`book/src/introduction.md`) each have one sentence saying FerrionOS began as a fork and is not affiliated with the upstream project; they are the only other places the name appears.
- The maintainer decided to rename every remaining upstream identifier, with no alias kept; legal notices stay. Until a name's rename lands as its own change, keep using the existing name under exception 2. New ports and new identifiers use FerrionOS names.

# Architectures

`ARCH` is exactly one of `x86_64`, `aarch64`, `riscv64gc`; FerrionOS has only 64-bit build targets and userland. Take derived names from `TARGET` and `GNU_TARGET` (`mk/config.mk`) and `QEMU_ARCH` (`mk/qemu.mk`) instead of typing them, because they differ: the GNU triple for RISC-V is `riscv64-unknown-redox`.

# Display

FerrionOS has no X11 support except one: Xwayland inside a game session's own compositor (the gamescope route in `plans/gamescope.md`, not built yet). Nothing else has an X server, Xwayland, an X11 client library, X11 protocol headers or X11 code compiled in, including the desktop's compositors. Ports use Wayland or Orbital.

`python3 scripts/no-x11-check.py` fails on an X11 dependency and on a flag or cargo feature that turns X11 on; only the game session's recipes may ever get an exemption. It cannot see a port whose X11 is on by default, so pass the flag that turns it off (meson `-Dx11=disabled`, cmake `-DWITH_X11=OFF`, configure `--without-x`).

# Running builds

- A cook or an image build is long and large. Start one when the task needs its result, and reach first for the cheapest check that can fail for your change: [`docs/testing.md`](docs/testing.md).
- Run make with `CI=1 COOKBOOK_LOGS=true` in the environment. Without `CI` the cookbook draws a terminal interface that needs a terminal and waits at a prompt when a recipe fails.
- Cook through `make`: it enters the container and puts the cross toolchain on `PATH`. Call `target/release/repo` directly only for its listing commands (`find`, `cook-list`).
- `source/` and `target/` under a recipe, and `build/`, `prefix/`, `repo/` and `target/` at the root, are fetched or generated. The cookbook resets and deletes a fetched `source/`, and your edits with it: before editing one, read [`agents/skills/component-sources.md`](agents/skills/component-sources.md). Where a recipe has `[source] path`, `source` is a symlink into `components/`, which the cookbook leaves alone.
- `make install` and the `i.` targets extract packages into `DESTDIR`, which defaults to `/`. Pass `DESTDIR=<directory>` on any host that is not running FerrionOS.
- Pass `-d` to the bootstrap scripts in this checkout. Without it they clone upstream's build system and delete themselves.

# Style

- Markdown: one line per paragraph or list item, without hard wrapping.
- `.editorconfig` sets indentation, line endings and final newlines. Rust is formatted with `cargo fmt`, and `components/relibc` with its own `./fmt.sh`.
