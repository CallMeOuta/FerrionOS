#!/usr/bin/env python3

import argparse
import hashlib
import os
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FERRION_VENDOR_REL = Path("components") / "base" / "vendor" / "redox-scheme"
KERNEL_USER_SCHEME_REL = Path("components") / "kernel" / "src" / "scheme" / "user.rs"
VENDOR_SCHEME_RS_REL = FERRION_VENDOR_REL / "src" / "scheme.rs"
DEFAULT_HW_REL = Path("recipes") / "core" / "drivers" / "source"
MAX_FILES = 128
MAX_BYTES = 2 * 1024 * 1024
MAX_LOCKFILES = 512
MAX_FETCHED_LOCKFILES = 512
MAX_RECIPE_DIRS = 2048
MAX_FETCHED_SOURCE_DEPTH = 2
MAX_ENTRIES_PER_DIR = 4096
MAX_PACKAGES_PER_LOCK = 16384
MAX_RUST_SOURCE_BYTES = 1 * 1024 * 1024
MAX_SYNTAX_ITEMS = 4096

FETCHED_ALLOWLIST: dict[str, tuple[str, str]] = {
    "recipes/core/userutils": (
        "registry+",
        "dependencies 06",
    ),
    "recipes/core/installer": (
        "registry+",
        "installer/02",
    ),
    "recipes/gui/installer-gui": (
        "registry+",
        "installer/02",
    ),
    "recipes/gui/orbital": (
        "registry+",
        "retired in O5",
    ),
    "recipes/wip/wayland/ferrion-wm": (
        "git+https://gitlab.redox-os.org/redox-os/redox-scheme.git#3514d5696fb8cbbe7d517d37d3074d7cd5cfdded",
        "client only, no scheme server; dependencies 06",
    ),
}

OPCODE_TOKEN_RE = re.compile(r"\bOpcode::([A-Za-z0-9_]+)\b")
OPCODE_LITERAL_RE = re.compile(r"^Opcode::([A-Za-z0-9_]+)$")
SQE_OPCODE_FIELD_RE = re.compile(r"\bopcode\s*:\s*([^,\n\}]+)")
SQE_LITERAL_OPCODE_RE = re.compile(r"^Opcode::([A-Za-z0-9_]+)\s+as\s+u8$")
METHOD_CALL_RE = re.compile(r"\.\s*(call|call_with_fds|call_generic)\s*\(")
SQE_STRUCT_RE = re.compile(r"\bSqe\s*\{")


def git_tree_hash(directory: Path) -> str:
    if not directory.is_dir():
        raise ValueError(f"missing directory: {directory}")
    file_count = 0
    total_bytes = 0

    def hash_dir(path: Path) -> bytes:
        nonlocal file_count, total_bytes
        entries = []
        for entry in sorted(os.scandir(path), key=lambda e: e.name.encode("utf-8")):
            if entry.name == ".git":
                continue
            full = Path(entry.path)
            if entry.is_symlink():
                raise ValueError(f"refused symlink in vendored tree: {full}")
            if entry.is_dir(follow_symlinks=False):
                digest = hash_dir(full)
                entries.append((entry.name.encode("utf-8"), b"40000", digest))
            elif entry.is_file(follow_symlinks=False):
                file_count += 1
                if file_count > MAX_FILES:
                    raise ValueError(f"vendored tree exceeds {MAX_FILES} files")
                data = full.read_bytes()
                total_bytes += len(data)
                if total_bytes > MAX_BYTES:
                    raise ValueError(f"vendored tree exceeds {MAX_BYTES} bytes")
                mode = b"100755" if os.access(full, os.X_OK) else b"100644"
                blob = hashlib.sha1(f"blob {len(data)}\0".encode("ascii") + data).digest()
                entries.append((entry.name.encode("utf-8"), mode, blob))
            else:
                raise ValueError(f"unsupported file type in vendored tree: {full}")
        entries.sort(key=lambda item: item[0] + (b"/" if item[1] == b"40000" else b""))
        body = b"".join(mode + b" " + name + b"\0" + digest for name, mode, digest in entries)
        return hashlib.sha1(f"tree {len(body)}\0".encode("ascii") + body).digest()

    return hash_dir(directory).hex()


def strip_rust_comments_and_strings(source: str) -> str:
    out: list[str] = []
    n = len(source)
    i = 0
    while i < n:
        ch = source[i]
        if ch == "/" and i + 1 < n and source[i + 1] == "/":
            out.append("  ")
            i += 2
            while i < n and source[i] != "\n":
                out.append(" ")
                i += 1
            continue
        if ch == "/" and i + 1 < n and source[i + 1] == "*":
            depth = 1
            out.append("  ")
            i += 2
            while i < n and depth > 0:
                if source[i] == "/" and i + 1 < n and source[i + 1] == "*":
                    depth += 1
                    out.append("  ")
                    i += 2
                elif source[i] == "*" and i + 1 < n and source[i + 1] == "/":
                    depth -= 1
                    out.append("  ")
                    i += 2
                else:
                    out.append("\n" if source[i] == "\n" else " ")
                    i += 1
            continue
        if ch == '"':
            out.append(" ")
            i += 1
            while i < n:
                c = source[i]
                if c == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if source[i + 1] == "\n" else " ")
                    i += 2
                    continue
                out.append("\n" if c == "\n" else " ")
                i += 1
                if c == '"':
                    break
            continue
        if ch == "'" and i + 1 < n:
            if source[i + 1] == "\\":
                end = source.find("'", i + 2, min(n, i + 10))
                if end != -1 and "\n" not in source[i:end]:
                    out.append(" " * (end - i + 1))
                    i = end + 1
                    continue
            elif i + 2 < n and source[i + 2] == "'" and source[i + 1] != "\n":
                out.append("   ")
                i += 3
                continue
        out.append(ch)
        i += 1
    return "".join(out)


def find_matching_delim(text: str, open_idx: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    for idx in range(open_idx, len(text)):
        ch = text[idx]
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return idx
    raise ValueError(f"unterminated {open_ch}...{close_ch} at offset {open_idx}")


def split_top_level_args(args_text: str) -> list[tuple[str, int, int]]:
    args: list[tuple[str, int, int]] = []
    depth_paren = 0
    depth_brace = 0
    depth_bracket = 0
    start = 0
    for idx, ch in enumerate(args_text):
        if ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
        elif ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace -= 1
        elif ch == "[":
            depth_bracket += 1
        elif ch == "]":
            depth_bracket -= 1
        elif ch == "," and depth_paren == 0 and depth_brace == 0 and depth_bracket == 0:
            args.append((args_text[start:idx], start, idx))
            start = idx + 1
    if start < len(args_text) and args_text[start:].strip():
        args.append((args_text[start:], start, len(args_text)))
    return args


def line_at(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def find_fn_body_span(text: str, fn_name: str) -> tuple[int, int]:
    pattern = re.compile(rf"\bfn\s+{re.escape(fn_name)}\b")
    matches = list(pattern.finditer(text))
    if len(matches) != 1:
        raise ValueError(f"expected exactly 1 fn {fn_name}, found {len(matches)}")
    pos = matches[0].end()
    paren_open = text.find("(", pos)
    if paren_open == -1:
        raise ValueError(f"fn {fn_name}: missing parameter list")
    paren_close = find_matching_delim(text, paren_open, "(", ")")
    brace_open = text.find("{", paren_close + 1)
    if brace_open == -1:
        raise ValueError(f"fn {fn_name}: missing body")
    brace_close = find_matching_delim(text, brace_open, "{", "}")
    return brace_open, brace_close


def parse_kernel_user_opcodes(user_rs: Path) -> tuple[set[str], set[str], list[str]]:
    failures: list[str] = []
    if not user_rs.is_file():
        return set(), set(), [f"missing kernel scheme file: {user_rs}"]
    raw = user_rs.read_bytes()
    if len(raw) > MAX_RUST_SOURCE_BYTES:
        return set(), set(), [f"{user_rs}: exceeds {MAX_RUST_SOURCE_BYTES} bytes"]
    stripped = strip_rust_comments_and_strings(raw.decode("utf-8", errors="replace"))

    try:
        fn_call_span = find_fn_body_span(stripped, "call")
        fn_call_with_fds_span = find_fn_body_span(stripped, "call_with_fds")
        fn_call_generic_span = find_fn_body_span(stripped, "call_generic")
    except ValueError as exc:
        return set(), set(), [f"{KERNEL_USER_SCHEME_REL}: {exc}"]

    packed: set[str] = set()
    unpacked: set[str] = set()
    covered_spans: list[tuple[int, int]] = []
    helper_delegations = 0
    helper_packed_sqe = 0
    helper_generic_sqe = 0
    item_count = 0

    for m in SQE_STRUCT_RE.finditer(stripped):
        item_count += 1
        if item_count > MAX_SYNTAX_ITEMS:
            failures.append(f"{KERNEL_USER_SCHEME_REL}: syntax scan exceeded {MAX_SYNTAX_ITEMS} items")
            return packed, unpacked, failures
        brace_open = m.end() - 1
        try:
            brace_close = find_matching_delim(stripped, brace_open, "{", "}")
        except ValueError as exc:
            failures.append(f"{KERNEL_USER_SCHEME_REL}: {exc}")
            continue
        body = stripped[brace_open + 1 : brace_close]
        ln = line_at(stripped, m.start())
        has_pack = "uid_gid_hack_merge" in body
        field_m = SQE_OPCODE_FIELD_RE.search(body)
        if field_m is None:
            failures.append(f"{KERNEL_USER_SCHEME_REL}:{ln}: Sqe literal missing opcode field")
            continue
        expr = field_m.group(1).strip()
        if fn_call_with_fds_span[0] <= m.start() <= fn_call_with_fds_span[1]:
            if expr == "opcode as u8" and has_pack:
                helper_packed_sqe += 1
            else:
                failures.append(
                    f"{KERNEL_USER_SCHEME_REL}:{ln}: call_with_fds Sqe must pack uid_gid_hack_merge with opcode as u8"
                )
            continue
        if fn_call_generic_span[0] <= m.start() <= fn_call_generic_span[1]:
            if expr == "opcode as u8" and not has_pack:
                helper_generic_sqe += 1
            else:
                failures.append(
                    f"{KERNEL_USER_SCHEME_REL}:{ln}: call_generic Sqe must not pack uid_gid_hack_merge"
                )
            continue
        lit_m = SQE_LITERAL_OPCODE_RE.match(expr)
        if lit_m is None:
            failures.append(
                f"{KERNEL_USER_SCHEME_REL}:{ln}: unclassifiable Sqe opcode expression '{expr}'"
            )
            continue
        op_name = lit_m.group(1)
        abs_start = brace_open + 1 + field_m.start(1)
        abs_end = brace_open + 1 + field_m.end(1)
        covered_spans.append((abs_start, abs_end))
        if has_pack:
            packed.add(op_name)
        else:
            unpacked.add(op_name)

    if helper_packed_sqe != 1:
        failures.append(
            f"{KERNEL_USER_SCHEME_REL}: expected 1 packed Sqe in call_with_fds, found {helper_packed_sqe}"
        )
    if helper_generic_sqe != 1:
        failures.append(
            f"{KERNEL_USER_SCHEME_REL}: expected 1 unpacked Sqe in call_generic, found {helper_generic_sqe}"
        )

    for m in METHOD_CALL_RE.finditer(stripped):
        item_count += 1
        if item_count > MAX_SYNTAX_ITEMS:
            failures.append(f"{KERNEL_USER_SCHEME_REL}: syntax scan exceeded {MAX_SYNTAX_ITEMS} items")
            return packed, unpacked, failures
        method = m.group(1)
        paren_open = m.end() - 1
        try:
            paren_close = find_matching_delim(stripped, paren_open, "(", ")")
        except ValueError as exc:
            failures.append(f"{KERNEL_USER_SCHEME_REL}: {exc}")
            continue
        args_text = stripped[paren_open + 1 : paren_close]
        args = split_top_level_args(args_text)
        ln = line_at(stripped, m.start())
        arg_idx = 0 if method == "call_generic" else 2
        if len(args) <= arg_idx:
            failures.append(
                f"{KERNEL_USER_SCHEME_REL}:{ln}: .{method}() has too few arguments to classify opcode"
            )
            continue
        raw_arg, rel_s, rel_e = args[arg_idx]
        expr = raw_arg.strip()
        if (
            method == "call_with_fds"
            and fn_call_span[0] <= m.start() <= fn_call_span[1]
            and expr == "opcode"
        ):
            helper_delegations += 1
            continue
        lit_m = OPCODE_LITERAL_RE.match(expr)
        if lit_m is None:
            failures.append(
                f"{KERNEL_USER_SCHEME_REL}:{ln}: unclassifiable opcode expression '{expr}' in .{method}()"
            )
            continue
        op_name = lit_m.group(1)
        covered_spans.append((paren_open + 1 + rel_s, paren_open + 1 + rel_e))
        if method == "call_generic":
            unpacked.add(op_name)
        else:
            packed.add(op_name)

    if helper_delegations != 1:
        failures.append(
            f"{KERNEL_USER_SCHEME_REL}: expected 1 call -> call_with_fds delegation, found {helper_delegations}"
        )

    for tok in OPCODE_TOKEN_RE.finditer(stripped):
        s, e = tok.start(), tok.end()
        if not any(cs <= s and e <= ce for cs, ce in covered_spans):
            ln = line_at(stripped, s)
            failures.append(
                f"{KERNEL_USER_SCHEME_REL}:{ln}: unclassified Opcode::{tok.group(1)} outside call/call_with_fds/call_generic/Sqe"
            )

    overlap = sorted(packed & unpacked)
    if overlap:
        failures.append(
            f"{KERNEL_USER_SCHEME_REL}: opcodes classified as both packed and unpacked: {', '.join(overlap)}"
        )
    if not packed:
        failures.append(f"{KERNEL_USER_SCHEME_REL}: parsed zero packed opcodes")

    return packed, unpacked, failures


def parse_sqe_caller_opcodes(scheme_rs: Path) -> tuple[set[str], list[str]]:
    failures: list[str] = []
    if not scheme_rs.is_file():
        return set(), [f"missing vendored scheme file: {scheme_rs}"]
    raw = scheme_rs.read_bytes()
    if len(raw) > MAX_RUST_SOURCE_BYTES:
        return set(), [f"{scheme_rs}: exceeds {MAX_RUST_SOURCE_BYTES} bytes"]
    stripped = strip_rust_comments_and_strings(raw.decode("utf-8", errors="replace"))

    try:
        body_open, body_close = find_fn_body_span(stripped, "sqe_caller")
    except ValueError as exc:
        return set(), [f"{VENDOR_SCHEME_RS_REL}: {exc}"]

    body = stripped[body_open + 1 : body_close]
    some_m = re.search(r"\bSome\s*\(", body)
    if some_m is None:
        return set(), [f"{VENDOR_SCHEME_RS_REL}: sqe_caller missing Some(...) allow-list arm"]
    paren_open = some_m.end() - 1
    try:
        paren_close = find_matching_delim(body, paren_open, "(", ")")
    except ValueError as exc:
        return set(), [f"{VENDOR_SCHEME_RS_REL}: sqe_caller {exc}"]

    after_arm = body[paren_close + 1 :]
    if not re.match(r"\s*=>\s*\(\s*sqe\.args\[5\]", after_arm):
        return set(), [
            f"{VENDOR_SCHEME_RS_REL}: sqe_caller Some(...) arm does not decode sqe.args[5]"
        ]

    allow_text = body[paren_open + 1 : paren_close]
    opcodes: set[str] = set()
    for tok in OPCODE_TOKEN_RE.finditer(allow_text):
        opcodes.add(tok.group(1))

    for tok in OPCODE_TOKEN_RE.finditer(body):
        name = tok.group(1)
        if name == "try_from_raw":
            continue
        if not (paren_open < tok.start() and tok.end() <= paren_close):
            failures.append(
                f"{VENDOR_SCHEME_RS_REL}: unexpected Opcode::{name} outside sqe_caller allow-list"
            )

    if not opcodes:
        failures.append(f"{VENDOR_SCHEME_RS_REL}: parsed zero opcodes in sqe_caller")

    return opcodes, failures


def verify_opcode_allowlist(repo_root: Path) -> tuple[list[str], int, int]:
    user_rs = repo_root / KERNEL_USER_SCHEME_REL
    scheme_rs = repo_root / VENDOR_SCHEME_RS_REL
    kernel_packed, _kernel_unpacked, k_failures = parse_kernel_user_opcodes(user_rs)
    sqe_opcodes, s_failures = parse_sqe_caller_opcodes(scheme_rs)
    failures = k_failures + s_failures
    if not failures:
        missing = sorted(kernel_packed - sqe_opcodes)
        extra = sorted(sqe_opcodes - kernel_packed)
        if missing:
            failures.append(
                f"sqe_caller missing kernel-packed opcodes from {KERNEL_USER_SCHEME_REL}: "
                + ", ".join(missing)
            )
        if extra:
            failures.append(
                f"sqe_caller lists opcodes not packed by {KERNEL_USER_SCHEME_REL}: "
                + ", ".join(extra)
            )
    return failures, len(sqe_opcodes), len(kernel_packed)


def parse_lockfile_packages(lock_path: Path, rel: Path) -> tuple[list[dict], str | None]:
    text = lock_path.read_text(encoding="utf-8", errors="replace")
    try:
        parsed = tomllib.loads(text)
    except tomllib.TOMLDecodeError as exc:
        return [], f"{rel}: invalid Cargo.lock: {exc}"
    packages = parsed.get("package", [])
    if len(packages) > MAX_PACKAGES_PER_LOCK:
        return [], f"{rel}: exceeds {MAX_PACKAGES_PER_LOCK} packages"
    return packages, None


def scan_in_tree_lockfiles(base: Path, roots: list[Path]) -> tuple[list[str], int]:
    failures = []
    seen = 0
    for root in roots:
        if not root.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [
                d for d in dirnames
                if d not in (".git", "target", "source", "build")
            ]
            if "Cargo.lock" not in filenames:
                continue
            seen += 1
            if seen > MAX_LOCKFILES:
                failures.append(f"in-tree lockfile scan exceeded limit of {MAX_LOCKFILES}")
                return failures, seen
            lock_path = Path(dirpath) / "Cargo.lock"
            rel = lock_path.relative_to(base)
            packages, err = parse_lockfile_packages(lock_path, rel)
            if err:
                failures.append(err)
                continue
            for pkg in packages:
                if pkg.get("name") != "redox-scheme":
                    continue
                source = pkg.get("source")
                if not source:
                    continue
                version = str(pkg.get("version", ""))
                failures.append(
                    f"{rel}: locks non-vendored redox-scheme {version} ({source})"
                )
    return failures, seen


def collect_fixed_depth_lockfiles(
    source_dir: Path, max_depth: int
) -> tuple[list[Path], list[str]]:
    locks: list[Path] = []
    failures: list[str] = []
    frontier: list[tuple[Path, int]] = [(source_dir, 0)]
    while frontier:
        current, depth = frontier.pop()
        lock_file = current / "Cargo.lock"
        if lock_file.is_file() and not lock_file.is_symlink():
            locks.append(lock_file)
        if depth >= max_depth:
            continue
        entry_count = 0
        try:
            with os.scandir(current) as it:
                for entry in it:
                    entry_count += 1
                    if entry_count > MAX_ENTRIES_PER_DIR:
                        failures.append(
                            f"{current}: directory exceeds {MAX_ENTRIES_PER_DIR} entries"
                        )
                        return locks, failures
                    if entry.name in (".git", "target", "build", "node_modules"):
                        continue
                    if entry.is_symlink():
                        continue
                    if entry.is_dir(follow_symlinks=False):
                        frontier.append((Path(entry.path), depth + 1))
        except OSError as exc:
            failures.append(f"{current}: scan failed: {exc}")
            return locks, failures
    locks.sort()
    return locks, failures


def scan_fetched_source_lockfiles(
    base: Path,
) -> tuple[list[str], int, list[str], list[str]]:
    failures = []
    seen = 0
    recipe_dirs_seen = 0
    recipes_root = base / "recipes"
    fetched_recipes: set[str] = set()

    if recipes_root.is_dir():
        for dirpath, dirnames, filenames in os.walk(recipes_root):
            dirnames[:] = sorted(
                d for d in dirnames
                if d not in (".git", "target", "source", "build", "node_modules")
            )
            if "recipe.toml" not in filenames:
                continue
            recipe_dirs_seen += 1
            if recipe_dirs_seen > MAX_RECIPE_DIRS:
                failures.append(
                    f"recipe scan exceeded limit of {MAX_RECIPE_DIRS} recipes"
                )
                break
            recipe_dir = Path(dirpath)
            source_dir = recipe_dir / "source"
            if not source_dir.is_dir() or source_dir.is_symlink():
                continue
            recipe_rel = recipe_dir.relative_to(base).as_posix()
            fetched_recipes.add(recipe_rel)
            lock_paths, depth_failures = collect_fixed_depth_lockfiles(
                source_dir, MAX_FETCHED_SOURCE_DEPTH
            )
            failures.extend(depth_failures)
            for lock_path in lock_paths:
                seen += 1
                if seen > MAX_FETCHED_LOCKFILES:
                    failures.append(
                        f"fetched lockfile scan exceeded limit of {MAX_FETCHED_LOCKFILES}"
                    )
                    break
                rel = lock_path.relative_to(base)
                packages, err = parse_lockfile_packages(lock_path, rel)
                if err:
                    failures.append(err)
                    continue
                for pkg in packages:
                    if pkg.get("name") != "redox-scheme":
                        continue
                    source = pkg.get("source")
                    if not source:
                        continue
                    version = str(pkg.get("version", ""))
                    source_str = str(source)
                    allowed = FETCHED_ALLOWLIST.get(recipe_rel)
                    if allowed is None:
                        failures.append(
                            f"{rel}: unlisted fetched recipe locks redox-scheme {version} ({source_str})"
                        )
                        continue
                    allowed_prefix, _reason = allowed
                    if not source_str.startswith(allowed_prefix):
                        failures.append(
                            f"{rel}: fetched recipe locks unexpected redox-scheme {version} "
                            f"({source_str}); expected prefix {allowed_prefix}"
                        )
            if seen > MAX_FETCHED_LOCKFILES:
                break

    checked_allowlist = []
    not_checked_allowlist = []
    for recipe_rel in sorted(FETCHED_ALLOWLIST):
        _prefix, reason = FETCHED_ALLOWLIST[recipe_rel]
        src_path = base / recipe_rel / "source"
        if recipe_rel in fetched_recipes or (src_path.is_dir() and not src_path.is_symlink()):
            checked_allowlist.append(f"{recipe_rel} ({reason})")
        else:
            not_checked_allowlist.append(f"{recipe_rel} ({reason})")

    return failures, seen, checked_allowlist, not_checked_allowlist


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Verify vendored redox-scheme copies match, sqe_caller matches kernel "
            "packed opcodes, no in-tree lockfile resolves non-vendored redox-scheme, "
            "and fetched recipe source lockfiles only use allow-listed entries."
        )
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=ROOT,
        help="Path to FerrionOS repository root",
    )
    parser.add_argument(
        "--hardware",
        type=Path,
        default=None,
        help="Path to ferrion-hardware checkout (default: <root>/recipes/core/drivers/source)",
    )
    parser.add_argument(
        "--allow-missing-hardware",
        action="store_true",
        help="Skip hardware copy comparison when --hardware does not exist",
    )
    args = parser.parse_args()

    repo_root = args.root.resolve()
    ferrion_vendor = repo_root / FERRION_VENDOR_REL
    hw_root = (
        args.hardware.resolve()
        if args.hardware is not None
        else (repo_root / DEFAULT_HW_REL).resolve()
    )

    failures = []
    ferrion_tree = git_tree_hash(ferrion_vendor)
    opcode_failures, sqe_count, kernel_count = verify_opcode_allowlist(repo_root)
    failures.extend(opcode_failures)

    in_tree_failures, in_tree_count = scan_in_tree_lockfiles(
        repo_root,
        [repo_root / "components", repo_root / "recipes", repo_root / "sim"],
    )
    failures.extend(in_tree_failures)

    fetched_failures, fetched_count, checked_allowlist, not_checked_allowlist = (
        scan_fetched_source_lockfiles(repo_root)
    )
    failures.extend(fetched_failures)

    hw_vendor = hw_root / "vendor" / "redox-scheme"
    if hw_root.is_dir():
        hw_tree = git_tree_hash(hw_vendor)
        if hw_tree != ferrion_tree:
            failures.append(
                f"tree hash mismatch: FerrionOS {ferrion_tree} != ferrion-hardware {hw_tree}"
            )
        hw_failures, hw_count = scan_in_tree_lockfiles(
            hw_root,
            [hw_root / "drivers", hw_root / "driver-host"],
        )
        failures.extend(hw_failures)
        in_tree_count += hw_count
    elif not args.allow_missing_hardware:
        failures.append(f"missing ferrion-hardware checkout at {hw_root}")

    if failures:
        for item in failures:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1

    if hw_root.is_dir():
        print(
            f"OK: vendored redox-scheme tree {ferrion_tree} matches in FerrionOS and "
            f"ferrion-hardware (opcodes: {sqe_count}/{kernel_count}, "
            f"in-tree lockfiles: {in_tree_count}, fetched source/ lockfiles: {fetched_count})"
        )
    else:
        print(
            f"OK: vendored redox-scheme tree {ferrion_tree} (ferrion-hardware not present; "
            f"opcodes: {sqe_count}/{kernel_count}, "
            f"in-tree lockfiles: {in_tree_count}, fetched source/ lockfiles: {fetched_count})"
        )
    if checked_allowlist:
        print("fetched allow-list checked: " + ", ".join(checked_allowlist))
    if not_checked_allowlist:
        print(
            "fetched allow-list not checked (source/ not fetched): "
            + ", ".join(not_checked_allowlist)
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
