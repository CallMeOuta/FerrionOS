#!/usr/bin/env python3
import argparse
import errno
import fcntl
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

MAX_SOURCES = 256
MAX_FILES = 2_000_000
MAX_DEPTH = 4
IO_CHUNK_BYTES = 256 * 1024
FICLONE = 0x40049409
DAEMON_COMM = "ferrion-sccache"
HEX_KEY_RE = re.compile(r"^[0-9a-f]{32,128}$")


def pid_matches_daemon(pid_str: str, want_ticks: str | None) -> bool:
    if not pid_str.isdigit():
        return False
    comm_path = Path(f"/proc/{pid_str}/comm")
    try:
        comm = comm_path.read_text().strip()
    except OSError:
        return False
    if comm != DAEMON_COMM:
        return False
    if want_ticks is None:
        return True
    try:
        stat_text = Path(f"/proc/{pid_str}/stat").read_text()
    except OSError:
        return False
    idx = stat_text.rfind(")")
    if idx < 0:
        return False
    fields = stat_text[idx + 1 :].split()
    return len(fields) > 19 and fields[19] == want_ticks


def daemon_is_active(store: Path) -> str | None:
    pid_file = store / "daemon.pid"
    if not pid_file.exists():
        return None
    try:
        parts = pid_file.read_text().strip().split()
    except OSError:
        return None
    if not parts:
        return None
    pid_str = parts[0]
    ticks = parts[1] if len(parts) >= 2 else None
    if pid_matches_daemon(pid_str, ticks):
        return pid_str
    return None


def copy_or_reflink_atomic(src: Path, dst: Path) -> str:
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.parent / f".tmp.migrate.{os.getpid()}.{dst.name}"
    method = "copy"
    try:
        with src.open("rb") as sf, tmp.open("wb") as df:
            try:
                fcntl.ioctl(df.fileno(), FICLONE, sf.fileno())
                method = "reflink"
            except OSError:
                while True:
                    chunk = sf.read(IO_CHUNK_BYTES)
                    if not chunk:
                        break
                    df.write(chunk)
            df.flush()
            os.fsync(df.fileno())
        st = src.stat()
        os.utime(tmp, (st.st_atime, st.st_mtime))
        try:
            os.link(tmp, dst)
        except FileExistsError:
            return "skipped_existing"
        finally:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
        return method
    except BaseException:
        try:
            os.unlink(tmp)
        except FileNotFoundError:
            pass
        raise


def iter_cache_files(source_root: Path):
    stack: list[tuple[Path, int]] = [(source_root, 0)]
    seen = 0
    while stack:
        cur, depth = stack.pop()
        if depth > MAX_DEPTH:
            continue
        try:
            entries = list(os.scandir(cur))
        except OSError:
            continue
        for ent in entries:
            if ent.is_symlink():
                continue
            p = Path(ent.path)
            if ent.is_dir(follow_symlinks=False):
                stack.append((p, depth + 1))
                continue
            if not ent.is_file(follow_symlinks=False):
                continue
            name = ent.name
            if not HEX_KEY_RE.match(name):
                continue
            rel = p.relative_to(source_root).parts
            if len(rel) != 3 or rel[0] != name[0] or rel[1] != name[1]:
                continue
            seen += 1
            if seen > MAX_FILES:
                raise RuntimeError(f"source file count exceeded bound {MAX_FILES}")
            yield p, name


def parse_args(argv: list[str]) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Non-destructively copy or reflink local sccache entries into a ferrion-sccache-store directory."
    )
    ap.add_argument("--store", required=True, help="Target ferrion-sccache-store directory")
    ap.add_argument(
        "--source",
        action="append",
        required=True,
        help="Source local sccache cache directory (repeatable, never modified or deleted)",
    )
    ap.add_argument("--dry-run", action="store_true", help="Report counts without writing to --store")
    return ap.parse_args(argv)


def ensure_store_dir(store: Path) -> None:
    if store.is_dir():
        return
    parent = store.parent
    parent.mkdir(parents=True, exist_ok=True)
    fs_type = ""
    try:
        res = subprocess.run(
            ["stat", "-f", "-c", "%T", str(parent)],
            capture_output=True,
            text=True,
            check=False,
        )
        fs_type = res.stdout.strip()
    except OSError:
        fs_type = ""
    if fs_type == "btrfs" and shutil.which("btrfs"):
        sub = subprocess.run(
            ["btrfs", "subvolume", "create", str(store)],
            capture_output=True,
            text=True,
            check=False,
        )
        if sub.returncode == 0 or store.is_dir():
            return
        store.mkdir(parents=True, exist_ok=True)
        print(
            f"sccache-shared-migrate: btrfs subvolume create failed for {store}; using plain directory",
            file=sys.stderr,
        )
        return
    store.mkdir(parents=True, exist_ok=True)
    print(
        f"sccache-shared-migrate: {store} parent is {fs_type or 'unknown'} (not btrfs); using plain directory",
        file=sys.stderr,
    )


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    if len(args.source) > MAX_SOURCES:
        print(f"sccache-shared-migrate: too many sources (max {MAX_SOURCES})", file=sys.stderr)
        return 2

    store = Path(args.store).resolve()
    active_pid = daemon_is_active(store)
    if active_pid is not None:
        print(
            f"sccache-shared-migrate: refusing migration while daemon pid {active_pid} is active",
            file=sys.stderr,
        )
        return 1

    entries_root = store / "entries"
    if not args.dry_run:
        ensure_store_dir(store)
        entries_root.mkdir(parents=True, exist_ok=True)

    copied = 0
    reflinked = 0
    skipped = 0
    total_bytes = 0
    seen_total = 0

    for raw_src in args.source:
        src_root = Path(raw_src).resolve()
        if not src_root.is_dir():
            print(f"sccache-shared-migrate: skipping missing source {src_root}", file=sys.stderr)
            continue
        for src_file, key in iter_cache_files(src_root):
            seen_total += 1
            if seen_total > MAX_FILES:
                print(f"sccache-shared-migrate: total file count exceeded bound {MAX_FILES}", file=sys.stderr)
                return 1
            dst = entries_root / key[0] / key[1] / key[2] / key
            if dst.exists():
                skipped += 1
                continue
            size = src_file.stat().st_size
            if args.dry_run:
                copied += 1
                total_bytes += size
                continue
            try:
                outcome = copy_or_reflink_atomic(src_file, dst)
            except OSError as exc:
                if exc.errno == errno.ENOSPC:
                    print("sccache-shared-migrate: out of disk space", file=sys.stderr)
                    return 1
                raise
            if outcome == "reflink":
                reflinked += 1
                total_bytes += size
            elif outcome == "copy":
                copied += 1
                total_bytes += size
            else:
                skipped += 1

    mode = "dry-run" if args.dry_run else "migrated"
    print(
        f"sccache-shared-migrate: {mode} copied={copied} reflinked={reflinked} "
        f"skipped={skipped} bytes={total_bytes} store={store}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
