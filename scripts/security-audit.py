#!/usr/bin/env python3
# Audits the tree for security findings without building anything:
#   accounts   users with an empty or written password, and sudo members, per filesystem config
#   sources    recipes outside recipes/wip: git without rev, tar without blake3, cargo without Cargo.lock
#   downloads  build inputs fetched with no pinned hash (a fixed list that shrinks as each is pinned)
# Prints one JSON object per line with --json, a summary otherwise. Exits 1 when a
# `fail` line is missing from scripts/security-audit.baseline.jsonl. Run from the repository root.
# Python standard library only.

import hashlib
import json
import os
import re
import stat
import struct
import subprocess
import sys
import tomllib
from collections import Counter, deque
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "scripts" / "security-audit.baseline.jsonl"
CHECKS = ("accounts", "sources", "downloads", "keys")
ALL_CHECKS = ("accounts", "sources", "downloads", "keys", "files")
MAX_KEY_SCAN_ENTRIES = 100_000
MAX_KEY_SCAN_BYTES = 16 * 1024
PEM_PRIVATE_KEY_RE = re.compile(rb"-----BEGIN " + rb"[A-Z0-9 ]*PRIVATE KEY-----")
PKGAR_SKEY_RE = re.compile(rb'(?m)^\s*skey\s*=\s*"[A-Za-z0-9+/=_-]{32,}"')
PKGAR_SALT_RE = re.compile(rb'(?m)^\s*salt\s*=\s*"')
PKGAR_NONCE_RE = re.compile(rb'(?m)^\s*nonce\s*=\s*"')
KEY_SCAN_SKIP_NAMES = frozenset({
    ".git",
    ".cargo",
    ".rustup",
    ".cache",
    ".mozbuild",
    "target",
    "prefix",
    "repo",
    "sccache-shared",
})
KEY_SCAN_SKIP_NESTED_CHECKOUT_DIRS = frozenset({
    "recipes",
    "components",
    "book",
    "docs",
    "branding",
    "sim",
})
KEY_SCAN_SKIP_BUILD_ARCHES = frozenset({"x86_64", "aarch64", "riscv64gc"})
SHIPPED_CONFIGS_REL = "scripts/shipped-configs.toml"
MAX_CARGO_LOCKED_EXCEPTIONS = 16
CARGO_LOCKED_EXCEPTIONS = {}
CARGO_BUILD_SUBCMDS = frozenset({"build", "rustc", "install", "run", "check", "test"})
CARGO_NONBUILD_SUBCMDS = frozenset({"clean", "clippy", "fmt", "metadata", "fetch", "doc", "tree"})
REDOXER_NONBUILD_SUBCMDS = frozenset({"exec", "env", "pkg", "toolchain", "bench", "clippy"})
CARGO_LINE_RE = re.compile(r"\b(?:cargo|redoxer|rustc)\b|\$\{?COOKBOOK_CARGO\}?|\$\(CARGO(?:_HOST)?\)")
CARGO_INVOC_RE = re.compile(
    r'(?:^|\s)"?(?:\b(?:cargo|redoxer)\b|\$\{?COOKBOOK_CARGO\}?|\$\(CARGO(?:_HOST)?\))"?\s+([a-zA-Z0-9_-]+)'
)
CLOSURE_CONFIGS = (
    "config/minimal.toml",
    "config/desktop-minimal.toml",
    "config/server.toml",
    "config/x86_64/desktop.toml",
    "config/x86_64/dev-parity.toml",
)
MAX_CLOSURE_RECIPES = 10_000
MAX_CARGO_LOCK_DEPTH = 3
MAX_CARGO_LOCK_ENTRIES = 2048
MAX_CARGO_LOCK_PARENTS = 16
CARGO_SCRIPT_RE = re.compile(
    r"(?:\bcookbook_cargo\b|\$\{?COOKBOOK_CARGO\}?|\bcargo\s+(?:build|install|rustc)\b)"
)
CARGO_SKIP_DIRS = frozenset({".git", "target", "vendor"})
GIT_REV_RE = re.compile(r"^[0-9a-fA-F]{40}$")
BLAKE3_RE = re.compile(r"^[0-9a-fA-F]{64}$")
MAX_IMAGE_ENTRIES = 200_000
MAX_ELF_PHDRS = 256
MAX_DYN_ENTRIES = 4096
MAX_STATIC_ELF_SCAN_BYTES = 64 * 1024 * 1024
RELIBC_START_MARKER = b"no thread fd present"
STACK_CHK_GUARD_INIT_64 = struct.pack("<Q", 0xD048C37519FCADFE)
PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3
PT_GNU_STACK = 0x6474E551
PT_GNU_RELRO = 0x6474E552
PF_X = 0x1
PF_W = 0x2
DT_NULL = 0
DT_BIND_NOW = 24
DT_FLAGS = 30
DT_FLAGS_1 = 0x6FFFFFFB
DF_BIND_NOW = 0x8
DF_1_NOW = 0x1
ELF_TYPES = {0: "ET_NONE", 1: "ET_REL", 2: "ET_EXEC", 3: "ET_DYN", 4: "ET_CORE"}
USAGE = f"""Audits FerrionOS's configs, recipes, build files and mounted images for security findings.

Usage: {sys.argv[0]} [--json] [--check <name>]... [--closure <config|all>]... [--repo-bin <path>] [--repo-root <dir>] [--root <dir>]
  --json               one JSON object per line: check, subject, status, note, fix
  --check <name>       run only this check ({", ".join(ALL_CHECKS)}); repeatable
  --closure <cfg|all>  check every source cooked for this config (or 'all' for the 5 release configs),
                       including wip, with zero baseline; repeatable; requires target/release/repo
  --repo-bin <path>    path to cookbook repo binary (default: target/release/repo)
  --repo-root <dir>    repository root to inspect read-only (default: this script's repository)
  --root <dir>         mounted image root for the `files` check
Exit code 1 for any unpinned or unreadable closure source, unclassified cargo-locked row, otherwise when a `fail` line is absent from {BASELINE.relative_to(ROOT)}."""


def line(check, subject, status, note, fix=""):
    return {"check": check, "subject": subject, "status": status, "note": note, "fix": fix}


def rel(path):
    return path.resolve().relative_to(ROOT).as_posix()


# accounts -------------------------------------------------------------------

def load_config(path, stack=()):
    """Users and groups of one config with its includes merged, as redox_installer does."""
    path = path.resolve()
    if path in stack:
        raise ValueError(f"include cycle at {rel(path)}")
    data = tomllib.loads(path.read_text())
    users, groups = {}, {}
    for inc in data.get("include", []):
        inc_users, inc_groups = load_config(path.parent / inc, stack + (path,))
        users.update(inc_users)
        groups.update(inc_groups)
    for name, table in data.get("users", {}).items():
        users[name] = dict(table, _from=rel(path))
    for name, table in data.get("groups", {}).items():
        groups[name] = dict(table, _from=rel(path))
    return users, groups


def check_accounts():
    out = []
    for path in sorted((ROOT / "config").rglob("*.toml")):
        subject = rel(path)
        try:
            users, groups = load_config(path)
        except (OSError, ValueError, tomllib.TOMLDecodeError) as err:
            out.append(line("accounts", subject, "unknown", f"cannot resolve config: {err}"))
            continue
        found = []
        for name in sorted(users):
            user = users[name]
            src = user["_from"]
            if "password" not in user:
                continue
            if user["password"] == "":
                found.append(line("accounts", f"{subject}: user {name}", "fail",
                                  f"empty password, so login needs none (set in {src})",
                                  f"remove [users.{name}] from {src} or give it no login"))
            else:
                found.append(line("accounts", f"{subject}: user {name}", "fail",
                                  f"password written in the config (set in {src})",
                                  f"remove the password from [users.{name}] in {src}"))
        sudo = groups.get("sudo")
        for member in sorted(sudo.get("members", []) if sudo else []):
            found.append(line("accounts", f"{subject}: sudo member {member}", "warn",
                              f"member of sudo (set in {sudo['_from']})",
                              f"drop {member} from [groups.sudo] in {sudo['_from']} unless it is the owner's account"))
        out += found or [line("accounts", subject, "pass", "no passwordless, password-in-file or sudo accounts")]
    return out


# sources --------------------------------------------------------------------

def recipe_runs_cargo(build):
    template = build.get("template", "")
    if template == "cargo":
        return True
    if template != "custom":
        return False
    script = build.get("script", "")
    if not isinstance(script, str):
        return False
    for raw in script.splitlines():
        if raw.lstrip().startswith("#"):
            continue
        if CARGO_SCRIPT_RE.search(raw):
            return True
    return False


def has_cargo_lock(manifest_dir, stop_dir):
    cur = manifest_dir.resolve()
    stop = stop_dir.resolve()
    for _ in range(MAX_CARGO_LOCK_PARENTS):
        if (cur / "Cargo.lock").is_file():
            return True
        if cur == stop or cur.parent == cur:
            return False
        cur = cur.parent
    return False


def find_cargo_manifests(base):
    if not base.is_dir():
        return []
    queue = deque([(base, 0)])
    visited = 0
    manifests = []
    while queue:
        cur, depth = queue.popleft()
        visited += 1
        if visited > MAX_CARGO_LOCK_ENTRIES:
            return None
        if (cur / "Cargo.toml").is_file():
            manifests.append(cur)
            continue
        if depth >= MAX_CARGO_LOCK_DEPTH:
            continue
        try:
            entries = sorted(cur.iterdir(), key=lambda entry: entry.name)
        except OSError:
            continue
        for entry in entries:
            if entry.is_symlink() or not entry.is_dir():
                continue
            name = entry.name
            if name in CARGO_SKIP_DIRS or name.startswith(("stage", "sysroot")):
                continue
            queue.append((entry, depth + 1))
    return manifests


def check_cargo_lock(path, subject, source, build):
    if not recipe_runs_cargo(build):
        return None
    lock_subject = f"{subject}: cargo-lock"
    recipe_dir = path.parent
    cpath = build.get("cargopath")
    if not isinstance(cpath, str):
        cpath = ""
    if "path" in source:
        base = (recipe_dir / source["path"]).resolve()
        if not base.is_dir() or not base.is_relative_to(ROOT):
            return None
        is_remote = False
    elif "git" in source or "tar" in source:
        if (recipe_dir / "Cargo.lock").is_file():
            return line("sources", lock_subject, "pass", "committed Cargo.lock in recipe")
        base = recipe_dir / "source"
        is_remote = True
    elif "same_as" in source:
        if (recipe_dir / "Cargo.lock").is_file():
            return line("sources", lock_subject, "pass", "committed Cargo.lock in recipe")
        base = (recipe_dir / source["same_as"] / "source").resolve()
        is_remote = True
    else:
        base = recipe_dir
        is_remote = False
    if is_remote and not base.is_dir():
        return line(
            "sources",
            lock_subject,
            "info",
            "remote source not fetched; Cargo.lock checked when fetched",
        )
    target_dir = (base / cpath) if cpath else base
    if (target_dir / "Cargo.toml").is_file():
        manifests = [target_dir]
    elif not cpath and (base / "crate" / "Cargo.toml").is_file():
        manifests = [base / "crate"]
    else:
        manifests = find_cargo_manifests(target_dir)
        if manifests is None:
            return line(
                "sources",
                lock_subject,
                "fail",
                f"directory walk exceeded bound {MAX_CARGO_LOCK_ENTRIES}",
                f"reduce directory depth or set cargopath in {rel(path)}",
            )
    if not manifests:
        if is_remote:
            return line("sources", lock_subject, "info", "no Cargo.toml found in fetched source")
        return line(
            "sources",
            lock_subject,
            "fail",
            "cargo recipe has no Cargo.toml or Cargo.lock",
            f"commit Cargo.lock beside Cargo.toml in {subject}",
        )
    missing = [m for m in manifests if not has_cargo_lock(m, base)]
    if missing:
        first = missing[0]
        try:
            where = first.resolve().relative_to(ROOT).as_posix()
        except ValueError:
            where = str(first)
        return line(
            "sources",
            lock_subject,
            "fail",
            f"cargo recipe missing committed Cargo.lock in {where}",
            f"generate and commit Cargo.lock in {where} and build with --locked",
        )
    return line("sources", lock_subject, "pass", "committed Cargo.lock present")


def check_sources(closures=(), repo_bin=None):
    out = []
    recipes = ROOT / "recipes"
    use_closure = bool(closures)
    if use_closure:
        binary = Path(repo_bin) if repo_bin else (ROOT / "target/release/repo")
        paths = set()
        for cfg in closures:
            try:
                result = subprocess.run(
                    [str(binary), "cook-list",
                     f"--filesystem={cfg}", "--with-package-deps", "--display=path"],
                    cwd=ROOT, text=True, capture_output=True, check=True)
                cfg_paths = {ROOT / p / "recipe.toml" for p in result.stdout.splitlines() if p.strip()}
                if not cfg_paths:
                    raise ValueError("cook-list returned no recipes")
                paths.update(cfg_paths)
            except (OSError, ValueError, subprocess.CalledProcessError) as err:
                detail = err.stderr.strip() if isinstance(err, subprocess.CalledProcessError) else str(err)
                out.append(line("sources", str(cfg), "fail", f"cannot resolve closure: {detail}",
                                "build the cookbook and check the filesystem config"))
    else:
        recipe_index, all_recipes = discover_recipe_index(include_all=True)
        paths = {p for p in all_recipes
                 if p.relative_to(recipes).parts[0] != "wip"}
        paths.update(discover_config_named_wip_recipes(recipe_index))
    seen = set()
    while paths:
        if len(seen) >= MAX_CLOSURE_RECIPES:
            out.append(line("sources", "recipes", "fail",
                            f"recipe count exceeded bound {MAX_CLOSURE_RECIPES}"))
            break
        path = min(paths)
        paths.remove(path)
        path = path.resolve()
        if path in seen:
            continue
        seen.add(path)
        try:
            path.relative_to(recipes)
            subject = rel(path.parent)
            data = tomllib.loads(path.read_text())
            source = data.get("source", {})
            build = data.get("build", {})
        except (OSError, ValueError) as err:
            try:
                err_subject = rel(path)
            except ValueError:
                err_subject = path.name
            out.append(line("sources", err_subject, "fail" if use_closure else "unknown",
                            f"cannot parse recipe.toml: {err}"))
            continue
        if "git" in source:
            rev = source.get("rev", "")
            if isinstance(rev, str) and GIT_REV_RE.match(rev):
                out.append(line("sources", subject, "pass", "git source pinned by rev"))
            elif isinstance(rev, str) and rev:
                out.append(line("sources", subject, "fail",
                                f"git source rev is not a full 40-hex commit: {rev}",
                                f'set rev = "<40-hex commit>" in [source] in {rel(path)}'))
            else:
                out.append(line("sources", subject, "fail", "git source without rev: it follows a branch",
                                f'add rev = "<40-hex commit>" to [source] in {rel(path)}'))
        elif "tar" in source:
            digest = source.get("blake3", "")
            if isinstance(digest, str) and BLAKE3_RE.match(digest):
                out.append(line("sources", subject, "pass", "tar source pinned by blake3"))
            elif isinstance(digest, str) and digest:
                out.append(line("sources", subject, "fail",
                                f"tar source blake3 is not a 64-hex hash: {digest}",
                                f'set blake3 = "<64-hex hash>" in [source] in {rel(path)}'))
            else:
                out.append(line("sources", subject, "fail", "tar source without blake3: any content is accepted",
                                f'add blake3 = "<64-hex hash>" to [source] in {rel(path)}'))
        elif "path" in source:
            target = (path.parent / source["path"]).resolve()
            if target.is_dir() and target.is_relative_to(ROOT):
                out.append(line("sources", subject, "pass", "path source inside repository"))
            else:
                out.append(line("sources", subject, "fail",
                                f"path source does not resolve to a directory inside this repository: {source['path']}",
                                f"point [source] path in {rel(path)} at a directory under this repository"))
        elif "same_as" in source:
            same_as_path = path.parent / source["same_as"] / "recipe.toml"
            if use_closure or path.relative_to(recipes).parts[0] == "wip":
                paths.add(same_as_path)
            if use_closure:
                out.append(line("sources", subject, "info", f"shared source {source['same_as']}"))
        elif use_closure:
            out.append(line("sources", subject, "info", "local source; no remote download"))
        raw_script = "\n".join(
            s for s in (source.get("script"), build.get("script")) if isinstance(s, str)
        )
        if re.search(r"wget\b.*gnu-config", raw_script):
            out.append(line("sources", f"{subject}: config.sub", "fail",
                            "recipe wgets config.sub directly instead of using GNU_CONFIG_GET",
                            f"replace wget with GNU_CONFIG_GET in {rel(path)}"))
        lock_row = check_cargo_lock(path, subject, source, build)
        if lock_row is not None:
            out.append(lock_row)
    if not use_closure:
        out.extend(check_shipped_cargo_locked())
    return sorted(out, key=lambda row: row["subject"])


def join_continued_lines(text):
    joined = []
    buf = ""
    start_line = 1
    for lineno, raw in enumerate(text.splitlines(), 1):
        if not buf:
            start_line = lineno
        if raw.endswith("\\"):
            buf += raw[:-1] + " "
        else:
            joined.append((start_line, buf + raw))
            buf = ""
    if buf:
        joined.append((start_line, buf))
    return joined


def discover_recipe_index(include_all=False):
    recipe_index = {}
    all_recipes = []
    recipes_root = ROOT / "recipes"
    if not recipes_root.is_dir():
        return ({}, []) if include_all else {}
    walk_q = deque([(recipes_root, 0)])
    walk_visited = 0
    while walk_q:
        cur, depth = walk_q.popleft()
        walk_visited += 1
        if walk_visited > MAX_CLOSURE_RECIPES:
            break
        rtoml = cur / "recipe.toml"
        if rtoml.is_file():
            recipe_index.setdefault(cur.name, []).append(rtoml)
            all_recipes.append(rtoml)
            continue
        if depth >= 6:
            continue
        try:
            dir_entries = sorted(cur.iterdir(), key=lambda e: e.name)
        except OSError:
            continue
        for entry in dir_entries:
            if entry.is_symlink() or not entry.is_dir():
                continue
            if entry.name in (".git", "source", "source.tmp", "source-new", "source-old", "target"):
                continue
            walk_q.append((entry, depth + 1))
    resolved = {}
    for name, paths in recipe_index.items():
        non_wip = [p for p in paths if p.relative_to(recipes_root).parts[0] != "wip"]
        resolved[name] = sorted(non_wip)[0] if non_wip else sorted(paths)[0]
    if include_all:
        return resolved, all_recipes
    return resolved


def discover_config_named_wip_recipes(recipe_index):
    cfg_root = ROOT / "config"
    recipes_root = ROOT / "recipes"
    if not cfg_root.is_dir():
        return set()
    wip_paths = set()
    walk_q = deque([(cfg_root, 0)])
    walk_visited = 0
    while walk_q:
        cur, depth = walk_q.popleft()
        walk_visited += 1
        if walk_visited > MAX_CLOSURE_RECIPES:
            break
        try:
            dir_entries = sorted(cur.iterdir(), key=lambda e: e.name)
        except OSError:
            continue
        for entry in dir_entries:
            if entry.is_symlink():
                continue
            if entry.is_dir():
                if depth < 6:
                    walk_q.append((entry, depth + 1))
                continue
            if entry.suffix != ".toml":
                continue
            try:
                cfg_data = tomllib.loads(entry.read_text())
            except (OSError, tomllib.TOMLDecodeError):
                continue
            for pkg, rule in (cfg_data.get("packages", {}) or {}).items():
                if rule == "ignore":
                    continue
                base = pkg.removeprefix("host:").split(".", 1)[0]
                target = recipe_index.get(base)
                if target is not None and target.relative_to(recipes_root).parts[0] == "wip":
                    wip_paths.add(target)
    return wip_paths


def load_shipped_closure_paths():
    shipped_path = ROOT / SHIPPED_CONFIGS_REL
    if not shipped_path.is_file():
        shipped_path = Path(__file__).resolve().parent / "shipped-configs.toml"
    data = tomllib.loads(shipped_path.read_text())
    configs = data.get("configs", [])
    recipe_index = discover_recipe_index()

    def load_pkgs(cfg_path, stack=()):
        resolved = cfg_path.resolve()
        if resolved in stack or len(stack) >= 64:
            return set()
        cfg_data = tomllib.loads(resolved.read_text())
        pkgs = {k for k, v in (cfg_data.get("packages", {}) or {}).items() if v != "ignore"}
        for inc in cfg_data.get("include", []) or []:
            pkgs |= load_pkgs(resolved.parent / inc, stack + (resolved,))
        return pkgs

    seen = set()
    queue = deque()
    for cfg_rel in configs:
        cfg_path = ROOT / cfg_rel
        if not cfg_path.is_file():
            continue
        for pkg in sorted(load_pkgs(cfg_path)):
            base = pkg.removeprefix("host:").split(".", 1)[0]
            if base in recipe_index:
                queue.append(recipe_index[base])
    while queue and len(seen) < MAX_CLOSURE_RECIPES:
        rtoml = queue.popleft().resolve()
        if rtoml in seen:
            continue
        seen.add(rtoml)
        try:
            rdata = tomllib.loads(rtoml.read_text())
        except (OSError, tomllib.TOMLDecodeError):
            continue
        src = rdata.get("source")
        if isinstance(src, dict) and "same_as" in src:
            canon = (rtoml.parent / src["same_as"] / "recipe.toml").resolve()
            if canon.is_file():
                queue.append(canon)
        bld = rdata.get("build", {}) or {}
        pkg_sec = rdata.get("package", {}) or {}
        deps = (
            list(bld.get("dependencies", []) or [])
            + list(bld.get("dev-dependencies", []) or [])
            + list(pkg_sec.get("dependencies", []) or [])
        )
        for dep in deps:
            base = dep.removeprefix("host:").split(".", 1)[0]
            if base in recipe_index:
                queue.append(recipe_index[base])
    return sorted(seen)


def classify_cargo_commands(subject_prefix, text, is_makefile=False):
    out = []
    locked_vars = set()
    if not is_makefile:
        locked_vars.add("COOKBOOK_CARGO_FLAGS")
    for _lineno, line_text in join_continued_lines(text):
        stripped = line_text.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if not is_makefile and re.search(r"\bCOOKBOOK_CARGO_FLAGS\s*=\s*\(\s*\)", stripped):
            locked_vars.discard("COOKBOOK_CARGO_FLAGS")
            continue
        m_var = re.match(r"^(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*(?:\+|:|\?)?=\s*(.*)$", stripped)
        if m_var:
            var_name, rhs = m_var.group(1), m_var.group(2)
            if "--locked" in rhs or "--frozen" in rhs or any(
                f"$({v})" in rhs or f"${{{v}}}" in rhs or f"${v}" in rhs for v in locked_vars
            ):
                locked_vars.add(var_name)

    def has_locked_flag(cmd):
        if "--locked" in cmd or "--frozen" in cmd:
            return True
        for var in locked_vars:
            if f"$({var})" in cmd or f"${{{var}" in cmd or f"${var}" in cmd:
                return True
        return False

    for lineno, raw_line in join_continued_lines(text):
        if is_makefile and not raw_line.startswith("\t"):
            continue
        stripped = raw_line.strip().lstrip("@-")
        if not stripped or stripped.startswith("#"):
            continue
        if not CARGO_LINE_RE.search(stripped):
            continue
        if re.match(r"^export\s+[A-Za-z_][A-Za-z0-9_]*=", stripped) and "&&" not in stripped and ";" not in stripped:
            continue
        if "cookbook_cargo" in stripped:
            if "COOKBOOK_CARGO_FLAGS" not in locked_vars:
                subj = f"{subject_prefix}:{lineno}: cargo-locked"
                out.append(line("sources", subj, "fail",
                                "cookbook_cargo called after clearing COOKBOOK_CARGO_FLAGS",
                                "keep --locked in COOKBOOK_CARGO_FLAGS"))
            continue
        if "CARGO_FLAGS=" in stripped and ("--locked" in stripped or "--frozen" in stripped):
            continue
        m = CARGO_INVOC_RE.search(stripped)
        if not m:
            if re.search(r'(?:^|\s|&&|;)"?(?:\$\{?COOKBOOK_MAKE\}?|make)"?\s', stripped) and re.search(r'\bCARGO=', stripped):
                continue
            if re.search(r"(?:^|[\s/])(?:rustc|cargo|redoxer)(?:\s|$)", stripped):
                if re.search(r"RUSTC|rustc\s+--version|rustc\s+-vV|cargo\s+--version|echo\s+|printf\s+|rm\s+|cp\s+|ln\s+|mkdir\s+|sed\s+|grep\s+", stripped):
                    continue
                subj = f"{subject_prefix}:{lineno}: cargo-locked"
                if subj in CARGO_LOCKED_EXCEPTIONS:
                    out.append(line("sources", subj, "info", f"cargo-locked exception: {CARGO_LOCKED_EXCEPTIONS[subj]}"))
                else:
                    out.append(line("sources", subj, "unknown",
                                    f"unclassified cargo/redoxer/rustc command: {stripped[:120]}",
                                    "pass --locked or --frozen explicitly or add a bounded exception with a reason"))
            continue
        subcmd = m.group(1)
        is_redoxer = "redoxer" in m.group(0)
        if subcmd in CARGO_NONBUILD_SUBCMDS or (is_redoxer and subcmd in REDOXER_NONBUILD_SUBCMDS):
            continue
        subj = f"{subject_prefix}:{lineno}: cargo-locked"
        if subcmd in CARGO_BUILD_SUBCMDS:
            if has_locked_flag(stripped):
                continue
            if subj in CARGO_LOCKED_EXCEPTIONS:
                out.append(line("sources", subj, "info", f"cargo-locked exception: {CARGO_LOCKED_EXCEPTIONS[subj]}"))
            else:
                out.append(line("sources", subj, "fail",
                                f"cargo {subcmd} invocation lacks --locked or --frozen",
                                f"add --locked to the cargo {subcmd} invocation at {subject_prefix}:{lineno}"))
        else:
            if subj in CARGO_LOCKED_EXCEPTIONS:
                out.append(line("sources", subj, "info", f"cargo-locked exception: {CARGO_LOCKED_EXCEPTIONS[subj]}"))
            else:
                out.append(line("sources", subj, "unknown",
                                f"unclassified cargo subcommand {subcmd!r}: {stripped[:120]}",
                                "pass --locked or --frozen or classify this invocation"))
    return out


def check_shipped_cargo_locked():
    out = []
    if len(CARGO_LOCKED_EXCEPTIONS) > MAX_CARGO_LOCKED_EXCEPTIONS:
        out.append(line("sources", "cargo-locked: exceptions", "fail",
                        f"CARGO_LOCKED_EXCEPTIONS exceeds bound {MAX_CARGO_LOCKED_EXCEPTIONS}",
                        "reduce exceptions in scripts/security-audit.py"))
    closure_paths = load_shipped_closure_paths()
    checked_makefiles = set()
    for rtoml in closure_paths:
        subject = rel(rtoml.parent)
        try:
            rdata = tomllib.loads(rtoml.read_text())
        except (OSError, tomllib.TOMLDecodeError):
            continue
        bld = rdata.get("build", {}) or {}
        src = rdata.get("source")
        tmpl = bld.get("template", "")
        if tmpl == "cargo" and bld.get("clearlocked"):
            subj = f"{subject}: cargo-locked"
            if subj in CARGO_LOCKED_EXCEPTIONS:
                out.append(line("sources", subj, "info", f"cargo-locked exception: {CARGO_LOCKED_EXCEPTIONS[subj]}"))
            else:
                out.append(line("sources", subj, "fail",
                                "shipped cargo recipe sets clearlocked = true",
                                f"remove clearlocked = true from {rel(rtoml)}"))
        elif tmpl == "custom":
            script = bld.get("script", "")
            if isinstance(script, str):
                out.extend(classify_cargo_commands(rel(rtoml), script, is_makefile=False))
        if isinstance(src, dict) and "path" in src:
            comp_dir = (rtoml.parent / src["path"]).resolve()
            mk_path = comp_dir / "Makefile"
            if mk_path.is_file() and mk_path not in checked_makefiles:
                checked_makefiles.add(mk_path)
                out.extend(classify_cargo_commands(rel(mk_path), mk_path.read_text(), is_makefile=True))
    comp_root = ROOT / "components"
    if comp_root.is_dir():
        for comp_dir in sorted(comp_root.iterdir()):
            manifest = comp_dir / "Cargo.toml"
            if not manifest.is_file():
                continue
            try:
                mdata = tomllib.loads(manifest.read_text())
            except (OSError, tomllib.TOMLDecodeError):
                continue
            patch_tbl = mdata.get("patch", {})
            if not isinstance(patch_tbl, dict):
                continue
            for registry, entries in sorted(patch_tbl.items()):
                if not isinstance(entries, dict):
                    continue
                for crate_name, spec in sorted(entries.items()):
                    if not isinstance(spec, dict) or "git" not in spec:
                        continue
                    rev = str(spec.get("rev", ""))
                    subj = f"{rel(manifest)}: patch.{registry}.{crate_name}"
                    if not GIT_REV_RE.match(rev):
                        out.append(line("sources", subj, "fail",
                                        f"git [patch] entry for {crate_name} has no 40-hex rev",
                                        f"add rev = \"<40-hex commit>\" in {rel(manifest)}"))
                    else:
                        out.append(line("sources", subj, "pass", f"git [patch] pinned to {rev[:12]}"))
    return out


# downloads ------------------------------------------------------------------

# (subject, file, text that marks the unpinned download, note, fix). When the text is
# gone from the file the download counts as pinned; delete the entry once it passes.
DOWNLOADS = [
    ("prebuilt package key", "mk/prefix.mk",
     'wget -O $@.partial "https://static.redox-os.org/pkg/id_ed25519.pub.toml"',
     "the key that verifies prebuilt packages is downloaded with no pinned hash",
     "check the key in to the repository or pin its sha256 with ch_download"),
    ("upstream Rust archives", "mk/prefix.mk",
     'wget -O $@.partial "https://static.rust-lang.org/dist/',
     "optional upstream compiler archives lack checksums",
     "pin every archive before enabling PREFIX_USE_UPSTREAM_RUST_COMPILER"),
    ("virtiofsd", "mk/virtiofs.mk",
     "VIRTIOFSD_URL?=https://gitlab.com/virtio-fs/virtiofsd/",
     "optional host virtiofsd download follows a branch without a checksum",
     "use a distribution's virtiofsd or pin the downloaded binary"),
    ("U-Boot firmware", "mk/qemu.mk",
     "wget -O $@ https://gitlab.redox-os.org/Ivan/redox_firmware/",
     "optional ARM U-Boot downloads follow a branch without checksums",
     "pin each firmware download by sha256"),
]

DOWNLOAD_PINS = [
    ("build container base", "podman/redox-base-containerfile",
     [r"^FROM docker\.io/library/debian:trixie@sha256:[0-9a-f]{64}$"]),
    ("container apt snapshot", "podman/redox-base-containerfile",
     [r"^ARG APT_SNAPSHOT=\d{8}T\d{6}Z$",
      r"archive/debian/\$\{APT_SNAPSHOT\}/",
      r"archive/debian-security/\$\{APT_SNAPSHOT\}/",
      r"check-valid-until=no",
      r"rm /etc/apt/sources\.list\.d/debian\.sources"]),
    ("container layer cache", "mk/config.mk",
     [r"^PODMAN_CACHE_PULL\?=0$"]),
    ("prebuilt toolchain", "mk/prefix.mk",
     [rf"^PREFIX_SHA256_{name}-install\.tar\.gz=[0-9a-f]{{64}}$"
      for name in ("clang", "gcc", "rust")] +
     [r"sha256sum --check --quiet", r"\$\(call prefix_verify,\$@,\$@\.partial,1\)",
      r"\$\(call prefix_verify,\$<,\$<\)"]),
    ("rustup install", "podman/rustinstall.sh",
     [r"^RUSTUP_VERSION=\d+\.\d+\.\d+$", r"^RUST_TOOLCHAIN=\d+\.\d+\.\d+$",
      r"RUSTUP_SHA256=[0-9a-f]{64}", r"rustup/archive/",
      r'sha256sum --check', r'--default-toolchain "\$RUST_TOOLCHAIN"']),
    ("sccache", "podman/rustinstall.sh",
     [r"^SCCACHE_VERSION=\d+\.\d+\.\d+$", r"SCCACHE_SHA256=[0-9a-f]{64}",
      r"mozilla/sccache/", r"sha256sum --check"]),
    ("just", "podman/rustinstall.sh",
     [r"^JUST_VERSION=\d+\.\d+\.\d+$", r"JUST_SHA256=[0-9a-f]{64}",
      r"casey/just/", r"sha256sum --check"]),
    ("cbindgen", "podman/rustinstall.sh",
     [r"^CBINDGEN_VERSION=\d+\.\d+\.\d+$", r"CBINDGEN_SHA256=[0-9a-f]{64}",
      r"mozilla/cbindgen/", r"sha256sum --check"]),
]


def check_config_sub_pin():
    script_rel = "src/cook/script.rs"
    config_sub_rel = "bin/config.sub"
    script_path = ROOT / script_rel
    config_sub_path = ROOT / config_sub_rel
    try:
        script_text = script_path.read_text()
    except OSError as err:
        return line("downloads", "config.sub", "fail",
                    f"cannot read {script_rel}: {err}",
                    f"restore GNU_CONFIG_GET in {script_rel}")
    if re.search(r"wget\b.*gnu-config", script_text):
        return line("downloads", "config.sub", "fail",
                    f"GNU_CONFIG_GET wgets gnu-config directly in {script_rel}",
                    f"copy and verify {config_sub_rel} in {script_rel}")
    m_fn = re.search(
        r"function GNU_CONFIG_GET\s*\{(.*?)^\}",
        script_text,
        re.DOTALL | re.MULTILINE,
    )
    m = re.search(r'expected_sha256="([0-9a-f]{64})"', m_fn.group(1)) if m_fn else None
    if not m:
        return line("downloads", "config.sub", "fail",
                    f"GNU_CONFIG_GET in {script_rel} is missing a 64-hex expected_sha256 pin",
                    f"pin expected_sha256 in GNU_CONFIG_GET in {script_rel}")
    expected = m.group(1)
    if not config_sub_path.is_file():
        return line("downloads", "config.sub", "fail",
                    f"{config_sub_rel} is missing",
                    f"commit pinned {config_sub_rel} matching {script_rel}")
    actual = hashlib.sha256(config_sub_path.read_bytes()).hexdigest()
    if actual != expected:
        return line("downloads", "config.sub", "fail",
                    f"{config_sub_rel} sha256 {actual} does not match {script_rel} pin {expected}",
                    f"restore {config_sub_rel} or update expected_sha256 in {script_rel}")
    return line("downloads", "config.sub", "pass",
                f"pinned {config_sub_rel} matches sha256 in {script_rel}")


def check_podman_containerfiles():
    out = []
    podman_dir = ROOT / "podman"
    if not podman_dir.is_dir():
        return out
    checked_scripts = set()
    for path in sorted(podman_dir.iterdir()):
        if not path.is_file() or "containerfile" not in path.name.lower():
            continue
        subject = rel(path)
        try:
            text = path.read_text()
        except OSError as err:
            out.append(line("downloads", subject, "fail", f"cannot read {subject}: {err}"))
            continue
        from_lines = [l.strip() for l in text.splitlines() if re.match(r"^\s*FROM\s+", l)]
        if not from_lines or not all(re.search(r"@sha256:[0-9a-f]{64}\b", fl) for fl in from_lines):
            out.append(line("downloads", f"{subject}: FROM", "fail",
                            f"{subject} uses a floating FROM image tag without @sha256 digest",
                            f"pin FROM with @sha256:<64-hex> in {subject}"))
        else:
            out.append(line("downloads", f"{subject}: FROM", "pass",
                            f"FROM digest pinned in {subject}"))
        has_apt = bool(re.search(r"\bapt-get\s+install\b", text))
        if has_apt:
            snap_ok = all(
                re.search(pat, text, re.MULTILINE)
                for pat in (
                    r"^ARG APT_SNAPSHOT=\d{8}T\d{6}Z$",
                    r"snapshot\.debian\.org/archive/debian/\$\{APT_SNAPSHOT\}/",
                    r"rm (?:-f )?/etc/apt/sources\.list\.d/debian\.sources",
                )
            )
            out.append(line("downloads", f"{subject}: apt-snapshot",
                            "pass" if snap_ok else "fail",
                            f"apt snapshot pinned in {subject}" if snap_ok else
                            f"{subject} runs apt-get install without pinned APT_SNAPSHOT",
                            "" if snap_ok else f"pin APT_SNAPSHOT in {subject}"))
        for lineno, joined in join_continued_lines(text):
            st = joined.strip()
            if not st or st.startswith("#"):
                continue
            if re.match(r"^ADD\s+https?://", st, re.IGNORECASE):
                out.append(line("downloads", f"{subject}:{lineno}: ADD", "fail",
                                f"remote ADD without hash check in {subject}:{lineno}",
                                f"replace ADD with curl/wget plus sha256sum --check in {subject}"))
            if re.search(r"\|\s*(?:env\s+)?(?:ba)?sh\b", st):
                out.append(line("downloads", f"{subject}:{lineno}: pipe-sh", "fail",
                                f"piped shell execution in {subject}:{lineno}",
                                f"download to a file, check sha256sum, then run in {subject}"))
            if re.search(r"\b(?:curl|wget)\b", st) and re.search(r"https?://|\$\{[A-Z0-9_]*URL", st):
                if "sha256sum --check" not in st:
                    out.append(line("downloads", f"{subject}:{lineno}: download", "fail",
                                    f"unverified remote download in {subject}:{lineno}",
                                    f"verify downloaded file with sha256sum --check in {subject}"))
            if re.search(r"\bpip3?\s+install\b", st):
                if "--require-hashes" not in st:
                    out.append(line("downloads", f"{subject}:{lineno}: pip", "fail",
                                    f"pip install without --require-hashes in {subject}:{lineno}",
                                    f"pin all packages with --require-hashes in {subject}"))
                else:
                    m_req = re.search(r"-r\s+(\S+)", st)
                    if m_req:
                        req_name = Path(m_req.group(1)).name
                        req_path = podman_dir / req_name
                        out.extend(check_pip_requirements_hashes(req_path))
                    else:
                        out.append(line("downloads", f"{subject}:{lineno}: pip", "pass",
                                        f"pip install uses --require-hashes in {subject}:{lineno}"))
            m_copy = re.match(r"^COPY\s+(?:--[^\s]+\s+)*(\S+)\s+", st)
            if m_copy:
                copied = podman_dir / Path(m_copy.group(1)).name
                if copied.is_file() and copied.suffix == ".sh":
                    checked_scripts.add(copied)
    for sh_path in sorted(podman_dir.glob("*.sh")):
        checked_scripts.add(sh_path)
    for sh_path in sorted(checked_scripts):
        subject = rel(sh_path)
        try:
            text = sh_path.read_text()
        except OSError as err:
            out.append(line("downloads", subject, "fail", f"cannot read {subject}: {err}"))
            continue
        has_sha_check = "sha256sum --check" in text
        bad = False
        for lineno, joined in join_continued_lines(text):
            st = joined.strip()
            if not st or st.startswith("#"):
                continue
            if re.search(r"\|\s*(?:env\s+)?(?:ba)?sh\b", st):
                bad = True
                out.append(line("downloads", f"{subject}:{lineno}: pipe-sh", "fail",
                                f"piped shell execution in {subject}:{lineno}",
                                f"download to a file, verify sha256sum, then run in {subject}"))
            if re.search(r"\b(?:curl|wget)\b", st) and not has_sha_check:
                bad = True
                out.append(line("downloads", f"{subject}:{lineno}: download", "fail",
                                f"download in {subject}:{lineno} lacks sha256sum --check",
                                f"verify downloaded file with sha256sum --check in {subject}"))
        if not bad:
            out.append(line("downloads", subject, "pass",
                            f"no unverified downloads or piped shell installs in {subject}"))
    return out


def check_pip_requirements_hashes(req_path):
    subject = rel(req_path)
    if not req_path.is_file():
        return [line("downloads", subject, "fail",
                     f"pip requirements file {subject} is missing",
                     f"commit hash-locked {subject}")]
    text = req_path.read_text()
    entries = 0
    for lineno, joined in join_continued_lines(text):
        st = joined.strip()
        if not st or st.startswith("#"):
            continue
        entries += 1
        if "==" not in st or not re.search(r"--hash=sha256:[0-9a-f]{64}\b", st):
            return [line("downloads", f"{subject}:{lineno}", "fail",
                         f"unpinned pip requirement at {subject}:{lineno}",
                         f"pin exact version and --hash=sha256:<64-hex> in {subject}")]
    if entries == 0:
        return [line("downloads", subject, "fail",
                     f"pip requirements file {subject} has no entries",
                     f"populate hash-locked entries in {subject}")]
    return [line("downloads", subject, "pass",
                 f"{entries} hash-locked pip packages in {subject}")]


def check_downloads():
    out = []
    out.append(check_config_sub_pin())
    out.extend(check_podman_containerfiles())
    for subject, file, marker, note, fix in DOWNLOADS:
        try:
            text = (ROOT / file).read_text()
        except OSError as err:
            out.append(line("downloads", subject, "unknown", f"cannot read {file}: {err}"))
            continue
        lines = [i for i, l in enumerate(text.splitlines(), 1) if marker in l]
        if lines:
            where = ", ".join(f"{file}:{i}" for i in lines)
            out.append(line("downloads", subject, "fail", f"{note} ({where})", fix))
        else:
            out.append(line("downloads", subject, "pass", f"no unpinned download left in {file}"))
    for subject, file, patterns in DOWNLOAD_PINS:
        try:
            text = (ROOT / file).read_text()
            pinned = all(re.search(pattern, text, re.MULTILINE) for pattern in patterns)
        except OSError as err:
            out.append(line("downloads", subject, "fail", f"cannot read {file}: {err}"))
            continue
        out.append(line("downloads", subject, "pass" if pinned else "fail",
                        f"pinned input and verification present in {file}" if pinned else
                        f"missing pin or verification in {file}",
                        "" if pinned else f"restore the pinned input and verification in {file}"))
    # pkgutils lives outside this repository, so this entry cannot be read from the tree.
    out.append(line("downloads", "pkgutils repository key", "fail",
                    "pkgutils fetches a repository's key from that repository when it has none "
                    "(pkg-lib/src/repo_manager.rs, outside this repository)",
                    "ship the repository key in the image and refuse a repository without one"))
    return out


def _non_relro_slices(seg_start, seg_end, relro_ranges):
    slices = [(seg_start, seg_end)]
    for r_start, r_end in relro_ranges:
        next_slices = []
        for s_start, s_end in slices:
            if r_end <= s_start or r_start >= s_end:
                next_slices.append((s_start, s_end))
                continue
            if s_start < r_start:
                next_slices.append((s_start, r_start))
            if r_end < s_end:
                next_slices.append((r_end, s_end))
        slices = next_slices
    return slices


def parse_elf(path):
    with open(path, "rb") as fh:
        ident = fh.read(16)
        if len(ident) < 16 or ident[:4] != b"\x7fELF":
            return None
        ei_class = ident[4]
        ei_data = ident[5]
        if ei_class != 2 or ei_data != 1:
            return {
                "unsupported": (
                    f"unsupported ELF class={ei_class} data={ei_data} "
                    "(expected ELF64 little-endian)"
                )
            }
        hdr = fh.read(48)
        if len(hdr) < 48:
            return {"error": "truncated ELF64 header"}
        e_type, _e_mach, _e_ver, _e_entry, e_phoff, _e_shoff, _e_flags, _e_ehsize, e_phentsize, e_phnum = (
            struct.unpack("<HHIQQQIHHH", hdr[:42])
        )
        min_phent = 56
        if e_phnum > MAX_ELF_PHDRS:
            return {"error": f"e_phnum {e_phnum} exceeds bound {MAX_ELF_PHDRS}"}
        if e_phnum > 0 and e_phentsize < min_phent:
            return {"error": f"e_phentsize {e_phentsize} smaller than {min_phent}"}
        has_relro = False
        has_dynamic = False
        has_interp = False
        dyn_offset = 0
        dyn_filesz = 0
        gnu_stack = "none"
        wx_load = 0
        relro_ranges = []
        load_segments = []
        for i in range(e_phnum):
            fh.seek(e_phoff + i * e_phentsize)
            raw = fh.read(min_phent)
            if len(raw) < min_phent:
                return {"error": f"truncated program header {i}"}
            p_type, p_flags, p_offset, _p_vaddr, _p_paddr, p_filesz, p_memsz, _p_align = (
                struct.unpack("<IIQQQQQQ", raw)
            )
            if p_type == PT_GNU_RELRO and p_memsz > 0:
                has_relro = True
                if p_filesz > 0:
                    relro_ranges.append((p_offset, p_offset + p_filesz))
            elif p_type == PT_DYNAMIC:
                has_dynamic = True
                dyn_offset = p_offset
                dyn_filesz = p_filesz
            elif p_type == PT_INTERP:
                has_interp = True
            elif p_type == PT_GNU_STACK:
                gnu_stack = "RWE" if (p_flags & PF_X) else "RW"
            elif p_type == PT_LOAD:
                if (p_flags & PF_W) and (p_flags & PF_X):
                    wx_load += 1
                if p_filesz > 0:
                    load_segments.append((p_flags, p_offset, p_filesz))
        bind_now = False
        if has_dynamic and dyn_filesz > 0:
            ent_size = 16
            count = min(dyn_filesz // ent_size, MAX_DYN_ENTRIES)
            fh.seek(dyn_offset)
            dyn_bytes = fh.read(count * ent_size)
            actual = len(dyn_bytes) // ent_size
            for i in range(actual):
                d_tag, d_val = struct.unpack_from("<qQ", dyn_bytes, i * ent_size)
                if d_tag == DT_NULL:
                    break
                if d_tag == DT_BIND_NOW:
                    bind_now = True
                elif d_tag == DT_FLAGS and (d_val & DF_BIND_NOW):
                    bind_now = True
                elif d_tag == DT_FLAGS_1 and (d_val & DF_1_NOW):
                    bind_now = True
        type_name = ELF_TYPES.get(e_type, f"ET_{e_type}")
        if e_type == 3:
            type_name = "ET_DYN(PIE)" if has_interp else "ET_DYN(DSO)"
        stack_guard = "dynamic" if has_dynamic else "n/a"
        if not has_dynamic and e_type != 1:
            scanned = 0
            is_relibc = False
            has_rw_guard = False
            for p_flags, p_offset, p_filesz in load_segments:
                if p_filesz > MAX_STATIC_ELF_SCAN_BYTES - scanned:
                    return {
                        "error": (
                            f"static ELF PT_LOAD scan exceeds bound "
                            f"{MAX_STATIC_ELF_SCAN_BYTES}"
                        )
                    }
                fh.seek(p_offset)
                seg_bytes = fh.read(p_filesz)
                scanned += len(seg_bytes)
                if not is_relibc and RELIBC_START_MARKER in seg_bytes:
                    is_relibc = True
                if (p_flags & PF_W) and not has_rw_guard:
                    seg_end = p_offset + len(seg_bytes)
                    for sl_start, sl_end in _non_relro_slices(
                        p_offset, seg_end, relro_ranges
                    ):
                        if STACK_CHK_GUARD_INIT_64 in seg_bytes[sl_start - p_offset : sl_end - p_offset]:
                            has_rw_guard = True
                            break
            if is_relibc:
                stack_guard = "yes" if has_rw_guard else "no"
        return {
            "type": type_name,
            "has_relro": has_relro,
            "has_dynamic": has_dynamic,
            "bind_now": bind_now,
            "gnu_stack": gnu_stack,
            "wx_load": wx_load,
            "stack_guard": stack_guard,
        }


def check_files(image_root):
    root = Path(image_root).resolve()
    if not root.is_dir():
        return [line("files", str(image_root), "unknown", "image root is not a directory")]
    out = []
    seen = 0
    static_relibc_count = 0
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        filenames.sort()
        entries = [(d, True) for d in dirnames] + [(f, False) for f in filenames]
        for name, is_dir in entries:
            seen += 1
            if seen > MAX_IMAGE_ENTRIES:
                out.append(line("files", str(root), "unknown",
                                f"entry count exceeded bound {MAX_IMAGE_ENTRIES}"))
                return out
            full = Path(dirpath) / name
            try:
                st = os.lstat(full)
            except OSError as err:
                out.append(line("files", f"/{full.relative_to(root).as_posix()}", "unknown",
                                f"cannot stat: {err}"))
                continue
            if stat.S_ISLNK(st.st_mode):
                continue
            subject = "/" + full.relative_to(root).as_posix()
            mode = stat.S_IMODE(st.st_mode)
            if mode & stat.S_ISUID:
                out.append(line("files", f"{subject}: mode", "fail",
                                f"setuid bit set (mode 0o{mode:04o})",
                                f"remove setuid bit from {subject}"))
            if mode & stat.S_ISGID:
                out.append(line("files", f"{subject}: mode", "fail",
                                f"setgid bit set (mode 0o{mode:04o})",
                                f"remove setgid bit from {subject}"))
            if mode & 0o0002:
                if is_dir and (mode & stat.S_ISVTX):
                    out.append(line("files", f"{subject}: mode", "info",
                                    f"world-writable sticky directory (mode 0o{mode:04o})"))
                else:
                    out.append(line("files", f"{subject}: mode", "fail",
                                    f"world-writable without sticky bit (mode 0o{mode:04o})",
                                    f"tighten permissions on {subject}"))
            if not stat.S_ISREG(st.st_mode):
                continue
            try:
                info = parse_elf(full)
            except OSError as err:
                out.append(line("files", subject, "unknown", f"cannot read file: {err}"))
                continue
            if info is None:
                continue
            if "unsupported" in info:
                out.append(line(
                    "files",
                    subject,
                    "fail",
                    info["unsupported"],
                    "build 64-bit little-endian ELF binaries only",
                ))
                continue
            if "error" in info:
                out.append(line("files", subject, "unknown", f"malformed ELF: {info['error']}"))
                continue
            if info["type"] == "ET_REL":
                out.append(line("files", subject, "info", "type=ET_REL (relocatable object)"))
                continue
            bind_str = ("yes" if info["bind_now"] else "no") if info["has_dynamic"] else "n/a"
            relro_str = "yes" if info["has_relro"] else "no"
            note = (
                f"type={info['type']} relro={relro_str} bind_now={bind_str} "
                f"gnu_stack={info['gnu_stack']} wx_load={info['wx_load']} "
                f"stack_guard={info['stack_guard']}"
            )
            problems = []
            fixes = []
            if not info["has_relro"]:
                problems.append("no PT_GNU_RELRO")
            if info["has_dynamic"] and not info["bind_now"]:
                problems.append("no bind-now")
            if info["gnu_stack"] == "RWE":
                problems.append("executable PT_GNU_STACK")
            if info["wx_load"] > 0:
                problems.append(f"{info['wx_load']} W+X PT_LOAD")
            if problems:
                fixes.append("link with -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack and no W+X segments")
            if info["stack_guard"] in ("yes", "no"):
                static_relibc_count += 1
            if info["stack_guard"] == "no":
                problems.append("no random stack guard")
                fixes.append("relink statically linked program against current relibc")
            if problems:
                out.append(line(
                    "files",
                    subject,
                    "fail",
                    f"{note} ({', '.join(problems)})",
                    "; ".join(fixes),
                ))
            else:
                out.append(line("files", subject, "pass", note))
    has_base_image = (root / "usr/bin").is_dir() and (
        (root / "usr/lib/init.d").is_dir() or (root / "usr/bin/getty").is_file()
    )
    if has_base_image and static_relibc_count == 0:
        out.append(line(
            "files",
            "/usr/bin: stack_guard",
            "fail",
            "0 static relibc ELFs recognized in base image",
            "verify RELIBC_START_MARKER in scripts/security-audit.py matches relibc startup",
        ))
    return out


def classify_private_key(path):
    try:
        st = path.lstat()
    except OSError:
        return None
    if not stat.S_ISREG(st.st_mode) or st.st_size == 0 or st.st_size > MAX_KEY_SCAN_BYTES:
        return None
    try:
        data = path.read_bytes()
    except OSError:
        return None
    if PEM_PRIVATE_KEY_RE.search(data):
        return "PEM private key"
    if (path.suffix == ".toml"
            and PKGAR_SKEY_RE.search(data)
            and PKGAR_SALT_RE.search(data)
            and PKGAR_NONCE_RE.search(data)):
        return "pkgar secret key"
    return None


def should_skip_key_scan_dir(dirpath, name):
    if name in KEY_SCAN_SKIP_NAMES or name.startswith("fstools") or name.endswith("-target"):
        return True
    parent_name = os.path.basename(dirpath)
    if parent_name == "build" and name in KEY_SCAN_SKIP_BUILD_ARCHES:
        return True
    if name in KEY_SCAN_SKIP_NESTED_CHECKOUT_DIRS:
        if os.path.exists(os.path.join(dirpath, ".git")) and os.path.isfile(os.path.join(dirpath, "mk", "config.mk")):
            return True
    parts = Path(dirpath).parts
    if name in ("source", "target") and "recipes" in parts:
        return True
    if os.path.isfile(os.path.join(dirpath, name, "CACHEDIR.TAG")):
        return True
    return False


def check_keys():
    candidates = []
    seen = set()
    tracked = subprocess.run(
        ["git", "ls-files", "-z"],
        cwd=ROOT,
        capture_output=True,
        check=False,
    )
    if tracked.returncode == 0:
        for raw in tracked.stdout.split(b"\0"):
            if not raw:
                continue
            rel_path = raw.decode("utf-8", errors="surrogateescape")
            if rel_path not in seen:
                seen.add(rel_path)
                candidates.append((rel_path, ROOT / rel_path))
    build_root = ROOT / "build"
    scanned_build = 0
    truncated = False
    if build_root.is_dir() and not build_root.is_symlink():
        for dirpath, dirnames, filenames in os.walk(build_root, followlinks=False):
            rel_dir = Path(dirpath).relative_to(ROOT).as_posix()
            kept = []
            for d in sorted(dirnames):
                if should_skip_key_scan_dir(dirpath, d):
                    continue
                if (Path(dirpath) / d).is_symlink():
                    continue
                kept.append(d)
            dirnames[:] = kept
            for name in sorted(filenames):
                scanned_build += 1
                if scanned_build > MAX_KEY_SCAN_ENTRIES:
                    truncated = True
                    break
                child_rel = f"{rel_dir}/{name}"
                if child_rel not in seen:
                    seen.add(child_rel)
                    candidates.append((child_rel, Path(dirpath) / name))
            if truncated:
                break
    out = []
    for rel_path, path in sorted(candidates, key=lambda item: item[0]):
        kind = classify_private_key(path)
        if kind is None:
            continue
        if rel_path == "build/id_ed25519.toml" and kind == "pkgar secret key":
            out.append(line(
                "keys",
                rel_path,
                "fail",
                "checkout-local pkgar secret key readable by cook containers; images built here install build/id_ed25519.pub.toml as /etc/pkg/id_ed25519.pub.toml",
                "isolate package signing per recipe (RB8) and trust release keys only on shipped images (S15)",
            ))
        else:
            out.append(line(
                "keys",
                rel_path,
                "fail",
                f"{kind} inside checkout (readable by cook containers)",
                "move development signing keys outside the checkout to FERRION_DEV_KEYS (mode 0700) and remove the checkout copy",
            ))
    if truncated:
        out.append(line(
            "keys",
            "build/",
            "fail",
            f"key scan reached entry limit ({MAX_KEY_SCAN_ENTRIES} files under build/)",
            "clean stale scratch files under build/ or extend key-scan skip rules",
        ))
    else:
        out.append(line(
            "keys",
            "checkout",
            "pass",
            f"scanned {len(candidates)} files ({scanned_build} under build/)",
        ))
    return out


# main -----------------------------------------------------------------------

def main(argv):
    global ROOT, BASELINE
    as_json, only, closures, repo_bin, image_root = False, [], [], None, None
    args = iter(argv)
    for arg in args:
        if arg == "--json":
            as_json = True
        elif arg == "--check":
            name = next(args, None)
            if name not in ALL_CHECKS:
                print(USAGE, file=sys.stderr)
                return 2
            only.append(name)
        elif arg == "--closure":
            cfg = next(args, None)
            if not cfg:
                print(USAGE, file=sys.stderr)
                return 2
            if cfg == "all":
                closures.extend(CLOSURE_CONFIGS)
            else:
                closures.append(cfg)
        elif arg == "--repo-bin":
            repo_bin = next(args, None)
            if not repo_bin:
                print(USAGE, file=sys.stderr)
                return 2
        elif arg == "--repo-root":
            repo_root = next(args, None)
            if not repo_root:
                print(USAGE, file=sys.stderr)
                return 2
            ROOT = Path(repo_root).resolve()
            BASELINE = ROOT / "scripts" / "security-audit.baseline.jsonl"
        elif arg == "--root":
            image_root = next(args, None)
            if not image_root:
                print(USAGE, file=sys.stderr)
                return 2
        else:
            print(USAGE, file=sys.stderr)
            return 0 if arg in ("-h", "--help") else 2
    if closures and not only:
        only = ["sources"]
    if "files" in only and not image_root:
        print(USAGE, file=sys.stderr)
        return 2
    active = list(only) if only else list(CHECKS) + (["files"] if image_root else [])
    run = {
        "accounts": check_accounts,
        "sources": lambda: check_sources(closures, repo_bin),
        "downloads": check_downloads,
        "keys": check_keys,
        "files": lambda: check_files(image_root),
    }
    results = [r for name in ALL_CHECKS if name in active for r in run[name]()]

    known = set()
    if BASELINE.exists():
        for raw in BASELINE.read_text().splitlines():
            if raw.strip():
                b = json.loads(raw)
                if b["status"] == "fail":
                    known.add((b["check"], b["subject"]))
    new = [r for r in results if (
           r["status"] == "fail"
           and ((closures and r["check"] == "sources") or (r["check"], r["subject"]) not in known)
    ) or (
           r["status"] == "unknown" and r["subject"].endswith(": cargo-locked")
    )]

    if as_json:
        for r in results:
            print(json.dumps(r, sort_keys=False))
    else:
        counts = Counter((r["check"], r["status"]) for r in results)
        for name in ALL_CHECKS:
            if name in active:
                parts = [f"{s} {counts[(name, s)]}" for s in ("pass", "info", "warn", "fail", "unknown")
                         if counts[(name, s)]]
                print(f"{name}: {', '.join(parts) or 'nothing checked'}")
        if "files" in active:
            exempt = [
                r["subject"]
                for r in results
                if r["check"] == "files" and "stack_guard=n/a" in r["note"]
            ]
            if exempt:
                print(f"files stack_guard=n/a ({len(exempt)}):")
                for subj in exempt:
                    print(f"  {subj}")
        for r in new:
            label = "FAIL" if (closures and r["check"] == "sources") else "NEW FAIL"
            print(f"{label} {r['check']}: {r['subject']}: {r['note']}\n    fix: {r['fix']}")
        if not new:
            print("Closure sources pinned. Details: --json" if closures else
                  "No fail outside the baseline. Details: --json")
    return 1 if new else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
