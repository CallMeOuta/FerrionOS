#!/usr/bin/env python3

import argparse
import json
import os
import re
import subprocess
import sys
import tomllib
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BASELINE = ROOT / "scripts" / "crypto-policy-check.baseline.jsonl"
FIXTURES_REL = Path("scripts/crypto-policy-fixtures")

MAX_FILES = 16384
MAX_FILE_BYTES = 1_048_576
MAX_FINDINGS = 4096
MAX_BASELINE_ENTRIES = 4096
GIT_LS_FILES_TIMEOUT_SECS = 30

RULES = (
    "config-package",
    "recipe-dep",
    "crypto-recipe-pin",
    "openssl-policy",
    "openssh-policy",
    "firefox-policy",
    "config-token",
    "rust-crypto-token",
)

FORBIDDEN_PACKAGES = frozenset({
    "openssl1",
    "redox-ssh",
})

CRYPTO_RECIPES = frozenset({
    "openssl1",
    "openssl3",
    "openssh",
    "redox-ssh",
    "libssh2",
    "libsodium",
    "libnettle",
    "wpa_supplicant",
})

GIT_REV_RE = re.compile(r"^[0-9a-fA-F]{40}$")
BLAKE3_RE = re.compile(r"^[0-9a-fA-F]{64}$")

ALLOWED_TLS13_SUITES = frozenset({
    "TLS_CHACHA20_POLY1305_SHA256",
    "TLS_AES_256_GCM_SHA384",
})

ALLOWED_TLS_GROUPS_AFTER_HYBRID = frozenset({
    "X25519",
    "secp256r1",
    "secp384r1",
})

SSH_REQUIRED_FIRST_KEX = "sntrup761x25519-sha512"
ALLOWED_SSH_KEX = frozenset({
    "sntrup761x25519-sha512",
    "sntrup761x25519-sha512@openssh.com",
    "mlkem768x25519-sha256",
    "curve25519-sha256",
    "curve25519-sha256@libssh.org",
})

ALLOWED_SSH_CIPHERS = frozenset({
    "chacha20-poly1305@openssh.com",
    "aes256-gcm@openssh.com",
})

ALLOWED_SSH_HOST_KEY_ALGOS = frozenset({
    "ssh-ed25519",
    "ssh-ed25519-cert-v01@openssh.com",
})

SSH_POLICY_KEYS = frozenset({
    "kexalgorithms",
    "ciphers",
    "hostkeyalgorithms",
    "hostkey",
    "rekeylimit",
})

WEBRTC_LINE_RE = re.compile(r"media\.peerconnection|\bsrtp\b", re.IGNORECASE)

CONFIG_TOKEN_PATTERNS = (
    ("TLSv1.2", re.compile(r"TLSv1\.2")),
    ("TLSv1.1", re.compile(r"TLSv1\.1")),
    ("SSLv3", re.compile(r"SSLv3")),
    ("-tls1_2", re.compile(r"-tls1_2\b")),
    ("TLS_AES_128_GCM_SHA256", re.compile(r"TLS_AES_128_GCM_SHA256")),
    ("TLS_AES_128_CCM", re.compile(r"TLS_AES_128_CCM")),
    ("AllowNoDHEKEX", re.compile(r"\bAllowNoDHEKEX\b", re.IGNORECASE)),
    ("aes128-", re.compile(r"aes128-", re.IGNORECASE)),
    ("aes192-", re.compile(r"aes192-", re.IGNORECASE)),
    ("3des", re.compile(r"\b3des\b|3des-", re.IGNORECASE)),
    ("arcfour", re.compile(r"\barcfour\b|arcfour", re.IGNORECASE)),
    ("rc4", re.compile(r"\brc4\b", re.IGNORECASE)),
    ("TKIP", re.compile(r"\bTKIP\b", re.IGNORECASE)),
    ("WEP", re.compile(r"\bWEP\b", re.IGNORECASE)),
    ("hmac-sha1", re.compile(r"hmac-sha1", re.IGNORECASE)),
    ("diffie-hellman-group1", re.compile(r"diffie-hellman-group1", re.IGNORECASE)),
    ("ssh-rsa", re.compile(r"ssh-rsa", re.IGNORECASE)),
)

RUST_TOKEN_PATTERNS = (
    ("Aes128", re.compile(r"\bAes128\b")),
    ("Xts128", re.compile(r"\bXts128\b")),
    ("Aes128Gcm", re.compile(r"\bAes128Gcm\b")),
    ("TLS13_AES_128_GCM_SHA256", re.compile(r"\bTLS13_AES_128_GCM_SHA256\b")),
)

FORBIDDEN_RUST_CRATES = frozenset({
    "sha1",
    "sha-1",
    "md5",
    "md-5",
})

RUST_SCAN_ROOTS = ("src", "components", "recipes", "sim", "scripts")

SHIPPED_CONFIG_SUFFIXES = frozenset({
    ".cnf",
    ".conf",
    ".cfg",
    ".json",
    ".js",
})

SHIPPED_CONFIG_NAMES = frozenset({
    "sshd_config",
    "ssh_config",
    "gitconfig",
})

SKIP_TOP_DIRS = frozenset({
    ".git",
    ".scratch",
    "book",
    "build",
    "docs",
    "plans",
    "prefix",
    "repo",
    "target",
})

FIREFOX_PREF_MIN_RE = re.compile(
    r'(?:lockP|p)ref\(\s*"security\.tls\.version\.min"\s*,\s*4\s*\)'
)
FIREFOX_PREF_AES128_OFF_RE = re.compile(
    r'(?:lockP|p)ref\(\s*"security\.tls13\.aes_128_gcm_sha256"\s*,\s*false\s*\)'
)


class PolicyBoundError(RuntimeError):
    pass


def rel_posix(path, root):
    return path.relative_to(root).as_posix()


def is_excluded(rel_parts, scan_fixtures):
    if not rel_parts:
        return True
    if rel_parts[0] in SKIP_TOP_DIRS:
        return True
    if not scan_fixtures and tuple(rel_parts[:2]) == ("scripts", "crypto-policy-fixtures"):
        return True
    if len(rel_parts) >= 3 and rel_parts[:3] == ("components", "base", "vendor"):
        return True
    if rel_parts[0] == "recipes":
        if "source" in rel_parts or "target" in rel_parts:
            return True
    if "target" in rel_parts:
        return True
    if rel_parts[-1].endswith(".patch"):
        return True
    return False


def collect_files(root):
    root = root.resolve()
    scan_fixtures = root == (ROOT / FIXTURES_REL).resolve() or str(root).startswith(
        str((ROOT / FIXTURES_REL).resolve()) + os.sep
    )
    paths = []
    if (root / ".git").exists():
        try:
            out = subprocess.run(
                ["git", "ls-files", "--cached", "--others", "--exclude-standard"],
                cwd=root,
                capture_output=True,
                text=True,
                check=True,
                timeout=GIT_LS_FILES_TIMEOUT_SECS,
            )
        except subprocess.TimeoutExpired as err:
            raise PolicyBoundError(
                f"git ls-files exceeded GIT_LS_FILES_TIMEOUT_SECS ({GIT_LS_FILES_TIMEOUT_SECS}s)"
            ) from err
        for line in sorted(set(out.stdout.splitlines())):
            parts = tuple(Path(line).parts)
            if is_excluded(parts, scan_fixtures):
                continue
            full = root / line
            if full.is_symlink() or not full.is_file():
                continue
            paths.append(full)
            if len(paths) > MAX_FILES:
                raise PolicyBoundError(f"scanned file count exceeds MAX_FILES ({MAX_FILES})")
        return paths

    for dirpath, dirnames, filenames in os.walk(root):
        dir_rel = Path(dirpath).relative_to(root).parts
        kept_dirs = []
        for d in sorted(dirnames):
            cand = dir_rel + (d,)
            if is_excluded(cand + ("_",), scan_fixtures):
                continue
            if (Path(dirpath) / d).is_symlink():
                continue
            kept_dirs.append(d)
        dirnames[:] = kept_dirs
        for fname in sorted(filenames):
            cand = dir_rel + (fname,)
            if is_excluded(cand, scan_fixtures):
                continue
            full = Path(dirpath) / fname
            if full.is_symlink() or not full.is_file():
                continue
            paths.append(full)
            if len(paths) > MAX_FILES:
                raise PolicyBoundError(f"scanned file count exceeds MAX_FILES ({MAX_FILES})")
    return paths


def read_bounded_text(path):
    size = path.stat().st_size
    if size > MAX_FILE_BYTES:
        raise PolicyBoundError(f"{path}: size {size} exceeds MAX_FILE_BYTES ({MAX_FILE_BYTES})")
    return path.read_text(encoding="utf-8", errors="replace")


def add_finding(counts, rule, subject, detail, amount=1):
    key = (rule, subject, detail)
    counts[key] += amount
    if len(counts) > MAX_FINDINGS:
        raise PolicyBoundError(f"finding count exceeds MAX_FINDINGS ({MAX_FINDINGS})")


def scan_config_text_tokens(counts, subject, text, is_json=False, skip_disabled_ciphers_aes128=False):
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if not is_json and (stripped.startswith("#") or stripped.startswith("//")):
            continue
        if WEBRTC_LINE_RE.search(line):
            continue
        for token_name, pat in CONFIG_TOKEN_PATTERNS:
            if (
                skip_disabled_ciphers_aes128
                and token_name == "TLS_AES_128_GCM_SHA256"
            ):
                continue
            if pat.search(line):
                add_finding(counts, "config-token", subject, f"disallowed token {token_name}")


def is_recipe_shipped_config(rel_parts):
    if len(rel_parts) < 3 or rel_parts[0] != "recipes":
        return False
    if rel_parts[1] == "tests":
        return False
    name = rel_parts[-1]
    if name in SHIPPED_CONFIG_NAMES:
        return True
    if name.startswith(("sshd_config", "ssh_config", "openssl", "wpa_supplicant")):
        if not name.endswith((".toml", ".patch", ".c", ".h", ".rs", ".sh")):
            return True
    return Path(name).suffix in SHIPPED_CONFIG_SUFFIXES


def recipe_declared_deps(data):
    deps = []
    build = data.get("build", {})
    package = data.get("package", {})
    for section, key in (
        (build, "dependencies"),
        (build, "dev-dependencies"),
        (package, "dependencies"),
        (package, "optional-dependencies"),
    ):
        vals = section.get(key, [])
        if isinstance(vals, list):
            deps.extend(v for v in vals if isinstance(v, str))
    for opt in data.get("optional-packages", []):
        if isinstance(opt, dict):
            vals = opt.get("dependencies", [])
            if isinstance(vals, list):
                deps.extend(v for v in vals if isinstance(v, str))
    return deps


def dep_base_name(dep):
    return dep.removeprefix("host:").split(".")[0]


def parse_openssl_sections(text):
    sections = {"": {}}
    current = ""
    for raw_line in text.splitlines():
        line = raw_line.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            current = line[1:-1].strip()
            sections.setdefault(current, {})
            continue
        if "=" not in line:
            continue
        key, val = (part.strip() for part in line.split("=", 1))
        sections.setdefault(current, {})[key.lower()] = val
    return sections


def check_openssl_cnf(counts, subject, text):
    sections = parse_openssl_sections(text)
    init_name = sections.get("", {}).get("openssl_conf") or sections.get("default", {}).get("openssl_conf")
    if not init_name or init_name not in sections:
        add_finding(counts, "openssl-policy", subject, "missing openssl_conf section reference")
        return
    ssl_name = sections[init_name].get("ssl_conf")
    if not ssl_name or ssl_name not in sections:
        add_finding(counts, "openssl-policy", subject, f"missing ssl_conf reference in [{init_name}]")
        return
    sys_name = sections[ssl_name].get("system_default")
    if not sys_name or sys_name not in sections:
        add_finding(counts, "openssl-policy", subject, f"missing system_default reference in [{ssl_name}]")
        return
    sys_sec = sections[sys_name]
    min_proto = sys_sec.get("minprotocol")
    ciphersuites = sys_sec.get("ciphersuites")
    groups = sys_sec.get("groups")
    if min_proto != "TLSv1.3":
        add_finding(counts, "openssl-policy", subject, "MinProtocol must be TLSv1.3")
    if ciphersuites is None:
        add_finding(counts, "openssl-policy", subject, "missing Ciphersuites directive")
    else:
        suites = [s.strip() for s in ciphersuites.split(":") if s.strip()]
        if set(suites) != ALLOWED_TLS13_SUITES or len(suites) != len(ALLOWED_TLS13_SUITES):
            add_finding(
                counts,
                "openssl-policy",
                subject,
                "Ciphersuites must be TLS_CHACHA20_POLY1305_SHA256 and TLS_AES_256_GCM_SHA384 only",
            )
    if groups is None:
        add_finding(counts, "openssl-policy", subject, "missing Groups directive")
    else:
        parsed = [g.strip().lstrip("?*") for g in re.split(r"[:/]+", groups) if g.strip()]
        if not parsed or parsed[0] != "X25519MLKEM768":
            add_finding(counts, "openssl-policy", subject, "Groups must start with X25519MLKEM768")
        else:
            extra = [g for g in parsed[1:] if g not in ALLOWED_TLS_GROUPS_AFTER_HYBRID]
            if extra:
                add_finding(
                    counts,
                    "openssl-policy",
                    subject,
                    f"Groups contains disallowed entry: {','.join(sorted(set(extra)))}",
                )


def check_ssh_config_text(counts, kind, subject, text):
    kex = None
    ciphers = None
    host_key_algos = None
    host_keys = []
    rekey_limit = None
    in_global = True
    for raw_line in text.splitlines():
        line = raw_line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = re.split(r"[\s=]+", line, maxsplit=1)
        if len(parts) < 2:
            continue
        key, val = parts[0].lower(), parts[1].strip()
        if kind == "sshd_config" and key == "match":
            in_global = False
            continue
        if kind == "ssh_config":
            if key == "host":
                in_global = val == "*"
                continue
            if key == "match":
                in_global = False
                continue
        if not in_global:
            if key in SSH_POLICY_KEYS:
                add_finding(
                    counts,
                    "openssh-policy",
                    subject,
                    f"{kind} policy directive {key} inside conditional block",
                )
            continue
        if key == "kexalgorithms" and kex is None:
            kex = val
        elif key == "ciphers" and ciphers is None:
            ciphers = val
        elif key == "hostkeyalgorithms" and host_key_algos is None:
            host_key_algos = val
        elif key == "hostkey":
            host_keys.append(val)
        elif key == "rekeylimit" and rekey_limit is None:
            rekey_limit = val

    if kex is None:
        add_finding(counts, "openssh-policy", subject, f"{kind} missing KexAlgorithms")
    else:
        entries = [e.strip() for e in kex.split(",") if e.strip()]
        if not entries or entries[0] != SSH_REQUIRED_FIRST_KEX:
            add_finding(
                counts,
                "openssh-policy",
                subject,
                f"{kind} KexAlgorithms must start with {SSH_REQUIRED_FIRST_KEX}",
            )
        extra = [e for e in entries if e not in ALLOWED_SSH_KEX]
        if extra:
            add_finding(
                counts,
                "openssh-policy",
                subject,
                f"{kind} KexAlgorithms has disallowed entry: {','.join(sorted(set(extra)))}",
            )

    if ciphers is None:
        add_finding(counts, "openssh-policy", subject, f"{kind} missing Ciphers")
    else:
        entries = [e.strip() for e in ciphers.split(",") if e.strip()]
        if not entries or not set(entries).issubset(ALLOWED_SSH_CIPHERS):
            add_finding(
                counts,
                "openssh-policy",
                subject,
                f"{kind} Ciphers must be subset of chacha20-poly1305@openssh.com and aes256-gcm@openssh.com",
            )

    if kind == "sshd_config":
        if not host_keys and host_key_algos is None:
            add_finding(counts, "openssh-policy", subject, "sshd_config missing Ed25519 HostKey or HostKeyAlgorithms")
        for hk in host_keys:
            if "ed25519" not in hk.lower():
                add_finding(counts, "openssh-policy", subject, f"sshd_config HostKey must be Ed25519 only: {hk}")
        if host_key_algos is not None:
            entries = [e.strip() for e in host_key_algos.split(",") if e.strip()]
            if not entries or not set(entries).issubset(ALLOWED_SSH_HOST_KEY_ALGOS):
                add_finding(counts, "openssh-policy", subject, "sshd_config HostKeyAlgorithms must be Ed25519 only")
    else:
        if host_key_algos is None:
            add_finding(counts, "openssh-policy", subject, "ssh_config missing HostKeyAlgorithms")
        else:
            entries = [e.strip() for e in host_key_algos.split(",") if e.strip()]
            if not entries or not set(entries).issubset(ALLOWED_SSH_HOST_KEY_ALGOS):
                add_finding(counts, "openssh-policy", subject, "ssh_config HostKeyAlgorithms must be Ed25519 only")

    if not rekey_limit:
        add_finding(counts, "openssh-policy", subject, f"{kind} missing RekeyLimit")


def check_firefox(counts, root):
    ff_dir = root / "recipes" / "wip" / "web" / "firefox"
    policies_path = ff_dir / "policies.json"
    prefs_path = ff_dir / "ferrion.js"
    if not policies_path.is_file() and not prefs_path.is_file():
        return

    tls13_min = False
    aes128_disabled = False

    if policies_path.is_file():
        try:
            doc = json.loads(read_bounded_text(policies_path))
        except (OSError, json.JSONDecodeError) as err:
            add_finding(counts, "firefox-policy", "recipes/wip/web/firefox/policies.json", f"parse error: {err}")
            doc = {}
        policies = doc.get("policies", {}) if isinstance(doc, dict) else {}
        if isinstance(policies, dict):
            if policies.get("SSLVersionMin") == "tls1.3":
                tls13_min = True
            prefs = policies.get("Preferences", {})
            if isinstance(prefs, dict):
                v_min = prefs.get("security.tls.version.min")
                if v_min == 4 or (isinstance(v_min, dict) and v_min.get("Value") == 4):
                    tls13_min = True
                v_aes = prefs.get("security.tls13.aes_128_gcm_sha256")
                if v_aes is False or (isinstance(v_aes, dict) and v_aes.get("Value") is False):
                    aes128_disabled = True
            disabled = policies.get("DisabledCiphers")
            if isinstance(disabled, dict) and disabled.get("TLS_AES_128_GCM_SHA256") is True:
                aes128_disabled = True
            elif isinstance(disabled, list) and "TLS_AES_128_GCM_SHA256" in disabled:
                aes128_disabled = True

    if prefs_path.is_file():
        js_text = read_bounded_text(prefs_path)
        if FIREFOX_PREF_MIN_RE.search(js_text):
            tls13_min = True
        if FIREFOX_PREF_AES128_OFF_RE.search(js_text):
            aes128_disabled = True

    if not tls13_min:
        add_finding(
            counts,
            "firefox-policy",
            "recipes/wip/web/firefox",
            "missing TLS 1.3 minimum (SSLVersionMin or security.tls.version.min = 4)",
        )
    if not aes128_disabled:
        add_finding(
            counts,
            "firefox-policy",
            "recipes/wip/web/firefox",
            "missing TLS_AES_128_GCM_SHA256 disable in policies.json or ferrion.js",
        )


def check_cargo_toml(counts, rel, text):
    try:
        data = tomllib.loads(text)
    except tomllib.TOMLDecodeError as err:
        add_finding(counts, "rust-crypto-token", rel, f"failed to parse Cargo.toml: {err}")
        return
    dep_tables = []
    for key in ("dependencies", "dev-dependencies", "build-dependencies"):
        tbl = data.get(key)
        if isinstance(tbl, dict):
            dep_tables.append(tbl)
    ws = data.get("workspace")
    if isinstance(ws, dict):
        tbl = ws.get("dependencies")
        if isinstance(tbl, dict):
            dep_tables.append(tbl)
    targets = data.get("target")
    if isinstance(targets, dict):
        for target_cfg in targets.values():
            if isinstance(target_cfg, dict):
                for key in ("dependencies", "dev-dependencies", "build-dependencies"):
                    tbl = target_cfg.get(key)
                    if isinstance(tbl, dict):
                        dep_tables.append(tbl)

    for tbl in dep_tables:
        for dep_name, spec in tbl.items():
            pkg_name = dep_name
            if isinstance(spec, dict) and isinstance(spec.get("package"), str):
                pkg_name = spec["package"]
            if dep_name in FORBIDDEN_RUST_CRATES or pkg_name in FORBIDDEN_RUST_CRATES:
                hit = pkg_name if pkg_name in FORBIDDEN_RUST_CRATES else dep_name
                add_finding(counts, "rust-crypto-token", rel, f"crate {hit}")


def scan_tree(root):
    root = root.resolve()
    files = collect_files(root)
    counts = Counter()

    openssl_configs = []
    sshd_configs = []
    ssh_configs = []
    has_openssl3_recipe = False
    has_openssh_recipe = False

    for path in files:
        rel = rel_posix(path, root)
        parts = path.relative_to(root).parts

        if parts[0] == "config" and path.suffix == ".toml":
            text = read_bounded_text(path)
            try:
                data = tomllib.loads(text)
            except tomllib.TOMLDecodeError as err:
                add_finding(counts, "config-package", rel, f"failed to parse config TOML: {err}")
                continue
            packages = data.get("packages", {})
            if isinstance(packages, dict):
                for pkg, rule in sorted(packages.items()):
                    if pkg in FORBIDDEN_PACKAGES and rule != "ignore":
                        add_finding(counts, "config-package", rel, f"installs {pkg}")
            for file_entry in data.get("files", []):
                if not isinstance(file_entry, dict):
                    continue
                target_path = str(file_entry.get("path", ""))
                file_data = file_entry.get("data")
                if not isinstance(file_data, str):
                    continue
                entry_subject = f"{rel}:{target_path}"
                scan_config_text_tokens(counts, entry_subject, file_data)
                base_name = Path(target_path).name
                if base_name == "openssl.cnf" or (
                    base_name.startswith("openssl") and base_name.endswith(".cnf")
                ):
                    openssl_configs.append((entry_subject, file_data))
                elif base_name == "sshd_config" or target_path.startswith("/etc/ssh/sshd_config"):
                    sshd_configs.append((entry_subject, file_data))
                elif base_name == "ssh_config" or target_path.startswith("/etc/ssh/ssh_config"):
                    ssh_configs.append((entry_subject, file_data))

        if parts[0] == "recipes" and path.name == "recipe.toml":
            recipe_name = path.parent.name
            if rel == "recipes/libs/openssl3/recipe.toml":
                has_openssl3_recipe = True
            elif rel == "recipes/net/openssh/recipe.toml":
                has_openssh_recipe = True
            text = read_bounded_text(path)
            try:
                data = tomllib.loads(text)
            except tomllib.TOMLDecodeError as err:
                add_finding(counts, "recipe-dep", rel, f"failed to parse recipe TOML: {err}")
                continue
            for dep in recipe_declared_deps(data):
                if dep_base_name(dep) in FORBIDDEN_PACKAGES:
                    add_finding(counts, "recipe-dep", rel, f"depends on {dep}")
            if recipe_name in CRYPTO_RECIPES:
                source = data.get("source", {})
                if not isinstance(source, dict):
                    source = {}
                if "git" in source:
                    rev = source.get("rev", "")
                    if not isinstance(rev, str) or not GIT_REV_RE.match(rev):
                        add_finding(counts, "crypto-recipe-pin", rel, "git source missing 40-hex rev")
                elif "tar" in source:
                    b3 = source.get("blake3", "")
                    if not isinstance(b3, str) or not BLAKE3_RE.match(b3):
                        add_finding(counts, "crypto-recipe-pin", rel, "tar source missing 64-hex blake3")
                else:
                    add_finding(
                        counts,
                        "crypto-recipe-pin",
                        rel,
                        "source missing pinned git rev or tar blake3",
                    )

        if is_recipe_shipped_config(parts):
            text = read_bounded_text(path)
            is_json = path.suffix == ".json"
            skip_ff_disabled = rel == "recipes/wip/web/firefox/policies.json"
            if skip_ff_disabled:
                try:
                    doc = json.loads(text)
                    disabled = doc.get("policies", {}).get("DisabledCiphers")
                    skip_ff_disabled = (
                        (isinstance(disabled, dict) and disabled.get("TLS_AES_128_GCM_SHA256") is True)
                        or (isinstance(disabled, list) and "TLS_AES_128_GCM_SHA256" in disabled)
                    )
                except (ValueError, AttributeError):
                    skip_ff_disabled = False
            scan_config_text_tokens(
                counts,
                rel,
                text,
                is_json=is_json,
                skip_disabled_ciphers_aes128=skip_ff_disabled,
            )
            if rel.startswith("recipes/libs/openssl3/") and path.name.endswith(".cnf"):
                openssl_configs.append((rel, text))
            elif rel.startswith("recipes/net/openssh/"):
                if path.name.startswith("sshd_config"):
                    sshd_configs.append((rel, text))
                elif path.name.startswith("ssh_config"):
                    ssh_configs.append((rel, text))

        if parts[0] in RUST_SCAN_ROOTS:
            if path.suffix == ".rs":
                text = read_bounded_text(path)
                for token_name, pat in RUST_TOKEN_PATTERNS:
                    hits = len(pat.findall(text))
                    if hits:
                        add_finding(counts, "rust-crypto-token", rel, f"token {token_name}", hits)
            elif path.name == "Cargo.toml":
                text = read_bounded_text(path)
                check_cargo_toml(counts, rel, text)

    if has_openssl3_recipe and not openssl_configs:
        add_finding(
            counts,
            "openssl-policy",
            "recipes/libs/openssl3/recipe.toml",
            "missing shipped OpenSSL system TLS 1.3 policy",
        )
    for subject, text in openssl_configs:
        check_openssl_cnf(counts, subject, text)

    if has_openssh_recipe:
        if not sshd_configs:
            add_finding(
                counts,
                "openssh-policy",
                "recipes/net/openssh/recipe.toml",
                "missing shipped sshd_config policy",
            )
        if not ssh_configs:
            add_finding(
                counts,
                "openssh-policy",
                "recipes/net/openssh/recipe.toml",
                "missing shipped ssh_config policy",
            )
    for subject, text in sshd_configs:
        check_ssh_config_text(counts, "sshd_config", subject, text)
    for subject, text in ssh_configs:
        check_ssh_config_text(counts, "ssh_config", subject, text)

    check_firefox(counts, root)
    return counts


def load_baseline(path):
    if not path.is_file():
        raise FileNotFoundError(f"baseline file not found: {path}")
    baseline = Counter()
    lines = path.read_text(encoding="utf-8").splitlines()
    if len(lines) > MAX_BASELINE_ENTRIES:
        raise PolicyBoundError(
            f"baseline entries ({len(lines)}) exceed MAX_BASELINE_ENTRIES ({MAX_BASELINE_ENTRIES})"
        )
    for idx, raw in enumerate(lines, 1):
        if not raw.strip():
            continue
        obj = json.loads(raw)
        if not isinstance(obj, dict):
            raise ValueError(f"{path}:{idx}: baseline line must be a JSON object")
        rule = obj.get("rule")
        subject = obj.get("subject")
        detail = obj.get("detail")
        count = obj.get("count")
        if (
            not isinstance(rule, str)
            or not isinstance(subject, str)
            or not isinstance(detail, str)
            or type(count) is not int
            or count <= 0
        ):
            raise ValueError(f"{path}:{idx}: invalid baseline record")
        key = (rule, subject, detail)
        if key in baseline:
            raise ValueError(f"{path}:{idx}: duplicate baseline key {key}")
        baseline[key] = count
    return baseline


def write_baseline(path, counts):
    lines = []
    for (rule, subject, detail), count in sorted(counts.items()):
        if count > 0:
            lines.append(
                json.dumps(
                    {"rule": rule, "subject": subject, "detail": detail, "count": count},
                    ensure_ascii=True,
                )
            )
    path.write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(
        description="Check FerrionOS configs, recipes and owned Rust code against ADR 0061 cryptography policy."
    )
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--baseline", type=Path, default=None)
    parser.add_argument("--no-baseline", action="store_true")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--update", action="store_true")
    args = parser.parse_args()

    target_root = args.root.resolve()
    use_default_root = target_root == ROOT.resolve()
    baseline_path = args.baseline
    if baseline_path is None and use_default_root and not args.no_baseline:
        baseline_path = DEFAULT_BASELINE

    try:
        counts = scan_tree(target_root)
    except (OSError, ValueError, PolicyBoundError, subprocess.CalledProcessError) as err:
        print(f"crypto-policy-check: {err}", file=sys.stderr)
        return 2

    if baseline_path is not None and not args.no_baseline:
        try:
            baseline = load_baseline(baseline_path)
        except (OSError, ValueError, PolicyBoundError) as err:
            print(f"crypto-policy-check: {err}", file=sys.stderr)
            return 2
    else:
        baseline = Counter()

    offenders = []
    for key, count in sorted(counts.items()):
        allowed = baseline.get(key, 0)
        if count > allowed:
            offenders.append((key, count, allowed))

    if args.json:
        for (rule, subject, detail), count, allowed in offenders:
            print(
                json.dumps(
                    {
                        "rule": rule,
                        "subject": subject,
                        "detail": detail,
                        "count": count,
                        "baseline": allowed,
                    },
                    ensure_ascii=True,
                )
            )
    else:
        for (rule, subject, detail), count, allowed in offenders:
            if allowed:
                print(f"[{rule}] {subject}: {detail} (count {count} > baseline {allowed})")
            else:
                print(f"[{rule}] {subject}: {detail} (count {count})")

    if offenders:
        print(
            f"{len(offenders)} crypto policy violation(s) exceed baseline ({sum(c - a for _, c, a in offenders)} excess hit(s) across {len(RULES)} rules)."
        )
        return 1

    if args.update:
        if baseline_path is None:
            print("crypto-policy-check: --update requires a baseline path", file=sys.stderr)
            return 2
        lowered = Counter()
        for key, prev in baseline.items():
            now = counts.get(key, 0)
            if now > 0:
                lowered[key] = min(prev, now)
        write_baseline(baseline_path, lowered)
        print(
            f"Updated {baseline_path}: {len(lowered)} entries ({sum(lowered.values())} baselined hits; was {len(baseline)} entries, {sum(baseline.values())} hits)."
        )
        return 0

    if not args.json:
        print(
            f"Crypto policy check passed ({len(RULES)} rules, {len(counts)} baselined entries, {sum(counts.values())} baselined hits)."
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
