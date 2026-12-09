#!/usr/bin/env python3

import argparse
import hashlib
import os
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FERRION_VENDOR = ROOT / "components" / "base" / "vendor" / "redox-scheme"
DEFAULT_HW_ROOT = ROOT / "recipes" / "core" / "drivers" / "source"
MAX_FILES = 128
MAX_BYTES = 2 * 1024 * 1024
MAX_LOCKFILES = 512
MAX_PACKAGES_PER_LOCK = 16384
VENDORED_MAJOR_MINOR = "0.13."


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


def scan_lockfiles(base: Path, roots: list[Path]) -> list[str]:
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
                failures.append(f"lockfile scan exceeded limit of {MAX_LOCKFILES}")
                return failures
            lock_path = Path(dirpath) / "Cargo.lock"
            rel = lock_path.relative_to(base)
            text = lock_path.read_text(encoding="utf-8", errors="replace")
            try:
                parsed = tomllib.loads(text)
            except tomllib.TOMLDecodeError as exc:
                failures.append(f"{rel}: invalid Cargo.lock: {exc}")
                continue
            packages = parsed.get("package", [])
            if len(packages) > MAX_PACKAGES_PER_LOCK:
                failures.append(f"{rel}: exceeds {MAX_PACKAGES_PER_LOCK} packages")
                continue
            for pkg in packages:
                if pkg.get("name") != "redox-scheme":
                    continue
                version = str(pkg.get("version", ""))
                source = pkg.get("source")
                if not source:
                    continue
                source_str = str(source)
                if source_str.startswith("git+"):
                    failures.append(f"{rel}: locks git redox-scheme {version} ({source_str})")
                elif version.startswith(VENDORED_MAJOR_MINOR):
                    failures.append(
                        f"{rel}: locks redox-scheme {version} outside vendored path ({source_str})"
                    )
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Verify vendored redox-scheme copies match and no lockfile resolves "
            "git redox-scheme or non-vendored redox-scheme 0.13."
        )
    )
    parser.add_argument(
        "--hardware",
        type=Path,
        default=DEFAULT_HW_ROOT,
        help="Path to ferrion-hardware checkout (default: recipes/core/drivers/source)",
    )
    parser.add_argument(
        "--allow-missing-hardware",
        action="store_true",
        help="Skip hardware copy comparison when --hardware does not exist",
    )
    args = parser.parse_args()

    failures = []
    ferrion_tree = git_tree_hash(FERRION_VENDOR)
    failures.extend(scan_lockfiles(ROOT, [ROOT / "components", ROOT / "recipes"]))

    hw_root = args.hardware.resolve()
    hw_vendor = hw_root / "vendor" / "redox-scheme"
    if hw_root.is_dir():
        hw_tree = git_tree_hash(hw_vendor)
        if hw_tree != ferrion_tree:
            failures.append(
                f"tree hash mismatch: FerrionOS {ferrion_tree} != ferrion-hardware {hw_tree}"
            )
        failures.extend(
            scan_lockfiles(hw_root, [hw_root / "drivers", hw_root / "driver-host"])
        )
    elif not args.allow_missing_hardware:
        failures.append(f"missing ferrion-hardware checkout at {hw_root}")

    if failures:
        for item in failures:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1

    if hw_root.is_dir():
        print(f"OK: vendored redox-scheme tree {ferrion_tree} matches in FerrionOS and ferrion-hardware")
    else:
        print(f"OK: vendored redox-scheme tree {ferrion_tree} (ferrion-hardware not present)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
