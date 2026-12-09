# Cryptography policy and post-quantum baseline

Status: accepted

## Context

FerrionOS had no single cryptography policy across its configs, recipes and owned components. Today's tree still carries end-of-life `openssl1` in three `ci.toml` configs, ships OpenSSL 3, OpenSSH and Firefox with upstream defaults that allow TLS 1.2 and AES-128, leaves `openssl1`, `redox-ssh` and `wpa_supplicant` unpinned, and uses AES-128-XTS for encrypted RedoxFS volumes.

On 2026-12-06 the maintainer set the project's cryptography policy across all layers:

- Post-quantum cryptography everywhere it applies, preferring Streamlined NTRU Prime (`sntrup761`, libntruprime) over ML-KEM and ChaCha20-Poly1305 / XChaCha20-Poly1305 over AES, following SimpleX's principle that post-quantum mechanisms always augment classical ones and never replace them.
- ML-KEM-768 and classical P-256 / P-384 are allowed where a peer or standard requires them.
- AES is allowed only as AES-256 and only on CPUs with hardware AES acceleration detected at run time, with named narrow exceptions where external peers or hardware leave no choice.
- TLS 1.3 and newer only, with a narrow WebRTC exception until Firefox supports better.
- No SLH-DSA release or boot-manifest key is generated or used until a hardware token supports holding one.

## Decision

### Policy rules

Each rule below states its status today. Nothing not proven on a built image is claimed as an active protection: every runtime enforcement is planned until its slice lands with a red-to-green check ([ADR 0025](0025-tests-without-unit-tests.md), [ADR 0026](0026-measured-targets.md)).

| Area | Rule | Status today |
|---|---|---|
| Key exchange | Always hybrid: a classical exchange plus a post-quantum KEM combined by a KDF over both secrets and the transcript; never a PQ KEM alone. Where FerrionOS chooses both ends: X25519 + sntrup761 (`sntrup761x25519-sha512`). Allowed exception: X25519 + ML-KEM-768 (`X25519MLKEM768` in TLS, `mlkem768x25519-sha256` in SSH) where a peer or standard offers no sntrup761. | Planned (PQ7 TLS, PQ8 SSH). Static config policy enforced by `scripts/crypto-policy-check.py` (baselined). |
| Fallback | Never classical-only when both sides offer a hybrid. Classical-only is allowed only when the peer offers no hybrid, ordered X25519, then P-256, then P-384. | Planned (PQ7 TLS, PQ8 SSH). |
| Symmetric | ChaCha20-Poly1305, or XChaCha20-Poly1305 where nonces are random or long. AES only as AES-256 (GCM), and only where the CPU has hardware AES and carry-less multiply detected at run time (`x86_64`: AES-NI and PCLMULQDQ; `aarch64`: FEAT_AES and FEAT_PMULL; `riscv64gc`: Zvkned and Zvkg). | Planned (PQ7 TLS, PQ8 SSH, PQ10 disk suites). Owned Rust/Cargo and shipped config token regressions enforced by `scripts/crypto-policy-check.py` (baselined). |
| TLS | TLS 1.3 only. Suites: `TLS_CHACHA20_POLY1305_SHA256` and `TLS_AES_256_GCM_SHA384` only, ChaCha first on a CPU without AES and AES-256 first with it. Never `TLS_AES_128_GCM_SHA256` or CCM suites. No PSK-only resumption (`psk_ke`); `psk_dhe_ke` only. | OpenSSL system profiles (`/usr/share/openssl/ferrion-{aes,chacha}.cnf`, with AES-first staged as `/etc/ssl/openssl.cnf` and selected atomically at boot by `/usr/libexec/openssl-select-profile` via `/usr/lib/init.d/05_openssl_policy.service` from `/scheme/sys/cpu` `aes` + `pclmulqdq`) and client floor preservation in `curl` and `wget` are enforced and proven on x86_64 KVM (AES-NI on and `-global host-x86_64-cpu.aes=off`) by `scripts/vm-test.py tls-policy` across `openssl s_client`, `curl`, and `wget`. Limits: a package upgrade restores AES-first until the next boot; `OPENSSL_CONF` and applications that override OpenSSL protocol or cipher settings bypass it; the `/etc` write will meet a read-only system tree under UP3/S16. Planned: `rustls` (`pkgutils` and installer, PQ7b), Firefox (PQ7c), and HTTPS-only update mirrors (PQ11). Shipped policy checks and `AllowNoDHEKEX` token checks enforced by `scripts/crypto-policy-check.py` (baselined). |
| Signatures | Ed25519 for everything. Long-lived trust roots (release root and snapshot indexes, boot manifest, later app-bundle author keys) are designed for Ed25519 and SLH-DSA (FIPS 205), with a verifier accepting only when both verify (AND, never OR). Once a key's SLH-DSA public half is installed in an image or bootloader slot, that verifier requires both signatures for good; an empty SLH-DSA slot never turns a filled one off. | Planned (PQ2 release format 2, PQ3 boot manifest format 2). Development boot, Secure Boot and release signing keys live outside the checkout under `FERRION_DEV_KEYS` (`mk/config.mk`, mode `0700`/`0600`, never mounted into cook containers), enforced by `scripts/security-audit.py --check keys`; `build/id_ed25519.toml` stays local to package cooks (baselined; images built here install `build/id_ed25519.pub.toml` as `/etc/pkg/id_ed25519.pub.toml` until RB8 isolates package signing and S15 limits shipped images to release keys). Today only Ed25519 is signed; **release authenticity is not post-quantum yet**. |
| Hashes and KDF | BLAKE3 (256-bit) for content addresses, keyed MACs (`keyed_hash`) and key derivation (`derive_key` with a distinct context string per purpose). SHA-512 where a standard fixes it (Ed25519, OpenSSH `sntrup761x25519-sha512`, boot manifest file hashes). SHA-256 only where something outside FerrionOS fixes it (TPM PCR bank, Authenticode, download `sha256sum` pins, git SHA-256 object format). SHA-1 and MD5 nowhere FerrionOS chooses (git commit pins remain SHA-1 today). | Planned where existing formats change; new `sha1`/`md5` Rust dependencies enforced by `scripts/crypto-policy-check.py` (baselined). |
| Passphrases | Argon2id with costs measured per machine and stored beside each hash or slot, and 128-bit salts. With one password per account, the login hash costs at least what the disk slot of the same password costs. | Login hashes enforced by `scripts/vm-test.py passwd-hash` across host installer builds (`m=65536` KiB, `t=3`, `p=1`, 16-byte raw salt, 32-byte hash) and on-target `passwd`/`sudo` (`m=65536` KiB, calibrated `t` in `3..=10`, `p=1`, 16-byte raw salt, 32-byte hash); config-supplied weak `password_hash` values are refused by `redox_installer`. Today's fixed 4 MiB / `t=3` disk slot is below this floor; DE4 must keep login hash cost at or above disk slot cost when slots move to measured costs. |
| Randomness | One kernel-independent source, `randd`, seeded from every hardware source and reporting `seeded: yes/no` and a reseed count; long-term keys are refused while unseeded. Its generator follows the fast-key-erasure RNG design (cr.yp.to, 2017-07-23) and reseeds on a schedule from hardware sources. | `randd` fast-key-erasure ChaCha20, hardware/firmware seeding, scheduled reseeds and `/scheme/rand/status` are enforced and proven by `sim/randd` and `scripts/vm-test.py rand-seed`. x86_64 guests started through `make qemu`, with and without KVM, are seeded from the host through `virtio-rng` and the firmware by default (`rng` in `mk/qemu.mk`, [ADR 0009](0009-emulators-and-host-networking.md), proven by `scripts/vm-test.py tcg-seed`; seeding on `aarch64` and `riscv64gc` is not shown). Refusal of long-term key and stored-secret creation while `/scheme/rand/status` is not `seeded: yes` is enforced for `ssh-keygen` (keygen and `-A`) and OpenSSL CLI key/secret makers (`genpkey` without `-genparam`, `genrsa`, `gendsa`, `ecparam -genkey`, `dsaparam -genkey`, `req` when generating a key, `skeyutl -genkey`, and `rand`), proven by `scripts/vm-test.py seeded-keys`. `redoxfs-key`, `redoxfs-mkfs` and `redox_installer` encrypted-disk creation are checked in code, not yet shown on a built image (DE5's check). Not covered (kept ungated): per-message randomness in the same class as TLS (`libcrypto` seed source, `openssl enc`, `cms`, `smime`, `pkeyutl -encrypt`/`-encap`, `passwd` salts, `dhparam` and `-genparam` public parameters), plain `getrandom` users, `wpa_supplicant` (planned under PQ12), and `relibc` `GRND_RANDOM` / `/dev/random` blocking semantics. |
| Key sizes | 256-bit symmetric keys everywhere a key is chosen. 128-bit random identifiers and names are allowed where the threat is online guessing. | Planned (PQ10 disk encryption). |
| Recipes and configs | No `openssl1` or `redox-ssh` installed in configs or depended on by recipes. Every crypto recipe pins its source by a 40-hex git `rev` or a 64-hex tar `blake3`. | Enforced for regressions by `scripts/crypto-policy-check.py` against `scripts/crypto-policy-check.baseline.jsonl`; existing entries removed in PQ9. |

### Named exceptions

Four exceptions are allowed, each strictly confined to its own case:

1. **Wi-Fi:** CCMP-128 is allowed only when the access point or driver offers no GCMP-256 (planned under PQ12; TKIP and WEP remain forbidden).
2. **WebRTC:** DTLS 1.2 and SRTP AES-128 are allowed for browser WebRTC calls only, until Firefox supports DTLS 1.3 and AES-256 SRTP.
3. **Forced AES:** An AES-256-GCM disk volume moved to a CPU without AES instructions opens with constant-time software AES, warns once, and offers a live re-suite to XChaCha20-Poly1305 (planned under PQ10). A TPM encrypted session uses AES-256 when the TPM lists it and falls back to AES-128 for that session only when the TPM lists no AES-256.
4. **Peers that need it:** X25519 + ML-KEM-768 is allowed where a peer or protocol offers no sntrup761, and classical P-256 or P-384 fallback is allowed only when a peer offers neither a hybrid group nor X25519.

### Release authenticity limit

No SLH-DSA release or boot-manifest key exists until a hardware token supports holding one. Format 2 (planned under PQ2 and PQ3) reserves the SLH-DSA key and signature slots and carries the verification path, so enabling SLH-DSA later is a key ceremony rather than a format change. Until that hardware token exists and signs releases, releases and boot manifests are signed with Ed25519 alone, and **release authenticity is not post-quantum yet**.

UEFI Secure Boot (RSA-2048 Authenticode, [ADR 0010](0010-boot-signing.md)) and TPM attestation keys (ECC P-256, [ADR 0013](0013-tpm-attestation.md)) also remain classical because current firmware and TPM hardware require those algorithms.

### Host check and shrinking baseline

`scripts/crypto-policy-check.py` (Python standard library and `tomllib` only) enforces the static half of this policy across configs, recipes and FerrionOS-owned Rust crates:

- Scans every `config/**/*.toml` package table directly (without reimplementing include resolution) for `openssl1` and `redox-ssh`, and scans `[[files]]` data and recipe-owned shipped config files for disallowed TLS, SSH and Wi-Fi tokens while respecting the WebRTC and Wi-Fi CCMP exceptions.
- Scans every `recipes/**/recipe.toml` (including `wip`) for dependencies on `openssl1` or `redox-ssh`, and checks that every crypto recipe (`openssl1`, `openssl3`, `openssh`, `redox-ssh`, `libssh2`, `libsodium`, `libnettle`, `wpa_supplicant`) pins its source by 40-hex `rev` or 64-hex `blake3`. This pin check intentionally overlaps `scripts/security-audit.py`'s `sources` check because `crypto-policy-check.py` also covers `wip` and non-closure crypto recipes.
- Checks the shipped OpenSSL system policy (`MinProtocol = TLSv1.3`, `Ciphersuites` equal to `TLS_CHACHA20_POLY1305_SHA256` and `TLS_AES_256_GCM_SHA384` in either order, `Groups` starting with `X25519MLKEM768` followed only by `X25519`, `secp256r1` or `secp384r1`), OpenSSH policy in both `sshd_config` and `ssh_config` (`KexAlgorithms` starting with `sntrup761x25519-sha512` and limited to the allowed set, `Ciphers` within `{chacha20-poly1305@openssh.com, aes256-gcm@openssh.com}`, Ed25519-only `HostKey`/`HostKeyAlgorithms`, `RekeyLimit`), and Firefox TLS policy (`SSLVersionMin` `"tls1.3"` or `security.tls.version.min` `4`, and `TLS_AES_128_GCM_SHA256` disabled).
- Scans FerrionOS-owned Rust files and `Cargo.toml` manifests (excluding fetched recipe `source/` trees, `target/`, `*.patch`, `components/base/vendor`, `docs/` and the script's own fixtures directory) for `Aes128`, `Xts128`, `Aes128Gcm`, `TLS13_AES_128_GCM_SHA256`, and `sha1`/`md5` crates.

Existing violations live in `scripts/crypto-policy-check.baseline.jsonl`, whose counts only go down. Running `python3 scripts/crypto-policy-check.py` exits 0 when no finding exceeds the baseline and 1 on any new finding or increased count; `--update` lowers baseline counts after violations are fixed and refuses to raise them. `scripts/crypto-policy-fixtures/` holds negative fixtures covering every rule so `--root scripts/crypto-policy-fixtures` proves each rule fails when violated.

## Consequences

- Every lane's rung-1 check stays green on `master` while new policy regressions fail immediately; PQ7, PQ8, PQ9 and PQ10 shrink `scripts/crypto-policy-check.baseline.jsonl` toward empty using `--update`.
- Adding a new crypto recipe requires adding it to `CRYPTO_RECIPES` in `scripts/crypto-policy-check.py` and pinning its source.
- TLS 1.3-only clients refuse TLS 1.2-only servers, and OpenSSH refuses peers that offer only AES-128 ciphers; both trade-offs are accepted under the maintainer's decisions.
- Release authenticity remains classical Ed25519 until hardware-token SLH-DSA support arrives; no documentation may claim post-quantum release signing before then.

## Where

- `scripts/crypto-policy-check.py`: host policy checker.
- `scripts/crypto-policy-check.baseline.jsonl`: shrinking baseline of existing violations.
- `scripts/crypto-policy-fixtures/`: negative fixture tree proving each rule catches violations.
- `docs/adr/0012-repository-checks-and-conventions.md` and `docs/testing.md`: rung-1 check documentation.
