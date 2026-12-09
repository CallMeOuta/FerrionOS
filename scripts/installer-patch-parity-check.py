#!/usr/bin/env python3
import argparse
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAX_PATCHES = 64
CORE_REL = "recipes/core/installer/recipe.toml"
GUI_REL = "recipes/gui/installer-gui/recipe.toml"
CORE_PREFIX = "../../core/installer/"


def git_show_text(rev, rel_path):
    proc = subprocess.run(
        ["git", "-C", str(ROOT), "show", f"{rev}:{rel_path}"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(f"git show {rev}:{rel_path} failed: {err}")
    return proc.stdout


def git_path_exists(rev, rel_path):
    proc = subprocess.run(
        ["git", "-C", str(ROOT), "cat-file", "-e", f"{rev}:{rel_path}"],
        capture_output=True,
        check=False,
    )
    return proc.returncode == 0


def load_source(rev, rel_path):
    data = tomllib.loads(git_show_text(rev, rel_path))
    source = data.get("source")
    if not isinstance(source, dict):
        raise ValueError(f"{rev}:{rel_path}: missing [source] table")
    return source


def main():
    parser = argparse.ArgumentParser(
        description=(
            "Check that recipes/gui/installer-gui inherits recipes/core/installer's full patch list in order. "
            "Reads the committed git tree at --rev (default HEAD), not the working tree."
        )
    )
    parser.add_argument("--rev", default="HEAD", help="git revision to inspect (default: HEAD; committed tree, not working tree)")
    args = parser.parse_args()

    core_src = load_source(args.rev, CORE_REL)
    gui_src = load_source(args.rev, GUI_REL)

    if gui_src.get("same_as") == "../../core/installer":
        print(f"PASS installer-patch-parity ({args.rev}): installer-gui uses same_as = ../../core/installer")
        return 0

    problems = []
    if gui_src.get("git") != core_src.get("git"):
        problems.append(f"git mismatch: core={core_src.get('git')!r}, gui={gui_src.get('git')!r}")
    if gui_src.get("rev") != core_src.get("rev"):
        problems.append(f"rev mismatch: core={core_src.get('rev')!r}, gui={gui_src.get('rev')!r}")

    core_patches = core_src.get("patches", [])
    gui_patches = gui_src.get("patches", [])
    if len(core_patches) > MAX_PATCHES or len(gui_patches) > MAX_PATCHES:
        print(f"FAIL installer-patch-parity ({args.rev}): patch count exceeds MAX_PATCHES={MAX_PATCHES}")
        return 1

    expected_prefix = [CORE_PREFIX + p for p in core_patches]
    missing = [
        f"core[{idx}]={exp} (missing from gui patches)"
        for idx, exp in enumerate(expected_prefix)
        if exp not in gui_patches
    ]
    if missing:
        problems.append("missing core patches: " + "; ".join(missing))

    for idx, exp in enumerate(expected_prefix):
        actual = gui_patches[idx] if idx < len(gui_patches) else "<none>"
        if actual != exp:
            problems.append(
                f"position mismatch at core[{idx}] vs gui[{idx}]: expected {exp}, got {actual}"
            )
            break

    gui_dir = Path(GUI_REL).parent
    for idx, rel in enumerate(gui_patches):
        norm = Path(subprocess.os.path.normpath(str(gui_dir / rel))).as_posix()
        if not git_path_exists(args.rev, norm):
            problems.append(f"gui[{idx}]={rel} missing in committed tree ({norm})")

    if problems:
        print(f"FAIL installer-patch-parity ({args.rev}): " + "; ".join(problems))
        return 1

    extra = len(gui_patches) - len(expected_prefix)
    print(
        f"PASS installer-patch-parity ({args.rev}): installer-gui inherits all {len(expected_prefix)} core installer patches in order (+{extra} GUI patches)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
