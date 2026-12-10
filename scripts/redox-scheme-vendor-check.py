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
MAX_RECIPE_DIRS = 2048
MAX_FETCHED_SOURCE_DEPTH = 2
MAX_ENTRIES_PER_DIR = 4096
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
