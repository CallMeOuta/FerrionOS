#!/usr/bin/env python3

import argparse
import hashlib
import os
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FERRION_VENDOR_REL = Path("components") / "base" / "vendor" / "redox-scheme"
DEFAULT_HW_REL = Path("recipes") / "core" / "drivers" / "source"
MAX_FILES = 128
MAX_BYTES = 2 * 1024 * 1024
MAX_LOCKFILES = 512
MAX_FETCHED_LOCKFILES = 512
MAX_FETCHED_DIRS = 65536
MAX_PACKAGES_PER_LOCK = 16384

FETCHED_ALLOWLIST: dict[str, tuple[str, str]] = {
    "recipes/core/userutils": (
        "registry+",
        "dependencies 06",
    ),
    "recipes/core/installer": (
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


def scan_fetched_source_lockfiles(
    base: Path,
) -> tuple[list[str], int, list[str], list[str]]:
    failures = []
    seen = 0
    visited_dirs = 0
    recipes_root = base / "recipes"
    fetched_recipes: set[str] = set()

    if recipes_root.is_dir():
        for dirpath, dirnames, filenames in os.walk(recipes_root):
            visited_dirs += 1
            if visited_dirs > MAX_FETCHED_DIRS:
                failures.append(f"fetched source scan exceeded limit of {MAX_FETCHED_DIRS} dirs")
                break
            dirnames[:] = [
                d for d in dirnames
                if d not in (".git", "target", "build", "node_modules")
            ]
            current = Path(dirpath)
            rel_dir = current.relative_to(base)
            parts = rel_dir.parts
            if "source" not in parts:
                continue
            src_idx = parts.index("source")
            source_dir = base.joinpath(*parts[: src_idx + 1])
            if source_dir.is_symlink():
                dirnames[:] = []
                continue
            recipe_rel = Path(*parts[:src_idx]).as_posix()
            fetched_recipes.add(recipe_rel)
            if "Cargo.lock" not in filenames:
                continue
            seen += 1
            if seen > MAX_FETCHED_LOCKFILES:
                failures.append(
                    f"fetched lockfile scan exceeded limit of {MAX_FETCHED_LOCKFILES}"
                )
                break
            lock_path = current / "Cargo.lock"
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
            "Verify vendored redox-scheme copies match, no in-tree lockfile resolves "
            "non-vendored redox-scheme, and fetched recipe source lockfiles only use "
            "allow-listed entries."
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
            f"ferrion-hardware (in-tree lockfiles: {in_tree_count}, "
            f"fetched source/ lockfiles: {fetched_count})"
        )
    else:
        print(
            f"OK: vendored redox-scheme tree {ferrion_tree} (ferrion-hardware not present; "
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
