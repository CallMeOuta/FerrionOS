#!/usr/bin/env python3
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FERRION_URL = "https://github.com/CallMeOuta/FerrionOS.git"


def strip_ferrion_git_sources(lock_text):
    out = []
    git_prefix = f'source = "git+{FERRION_URL}'
    dep_pattern = re.compile(rf" \(git\+{re.escape(FERRION_URL)}[^)]*\)")
    for line in lock_text.splitlines(keepends=True):
        if line.startswith(git_prefix):
            continue
        out.append(dep_pattern.sub("", line))
    return "".join(out)


def main():
    parser = argparse.ArgumentParser(
        description="Run the deterministic host wire-decoder simulation test for virtgpu-decode."
    )
    parser.add_argument(
        "--drivers-dir",
        type=Path,
        default=ROOT / "recipes" / "core" / "drivers" / "source" / "drivers",
        help="Path to ferrion-hardware's drivers workspace directory.",
    )
    args = parser.parse_args()
    drivers_dir = args.drivers_dir.resolve()
    if not (drivers_dir / "graphics" / "virtgpu-decode" / "Cargo.toml").is_file():
        print(
            f"virtgpu-decode-sim: missing {drivers_dir / 'graphics' / 'virtgpu-decode' / 'Cargo.toml'}",
            file=sys.stderr,
        )
        return 1
    vendor_dir = drivers_dir.parent / "vendor"
    if not (vendor_dir / "redox-scheme" / "Cargo.toml").is_file():
        print(
            f"virtgpu-decode-sim: missing {vendor_dir / 'redox-scheme' / 'Cargo.toml'}",
            file=sys.stderr,
        )
        return 1

    patch_cfg = subprocess.check_output(
        ["bash", str(ROOT / "scripts" / "drivers-lock.sh"), "patch", str(ROOT)],
        text=True,
    )
    with tempfile.TemporaryDirectory(prefix="virtgpu-decode-sim-") as tmp:
        tmp_path = Path(tmp)
        work_drivers = tmp_path / "drivers"
        shutil.copytree(
            drivers_dir,
            work_drivers,
            ignore=shutil.ignore_patterns("target"),
        )
        shutil.copytree(vendor_dir, tmp_path / "vendor")
        cfg_path = tmp_path / "ferrion.toml"
        cfg_path.write_text(patch_cfg)
        lock_path = work_drivers / "Cargo.lock"
        lock_path.write_text(strip_ferrion_git_sources(lock_path.read_text()))

        env = os.environ.copy()
        cargo_home = ROOT / "build" / "cargo-home"
        if cargo_home.is_dir():
            env["CARGO_HOME"] = str(cargo_home)
        cmd = [
            "cargo",
            "run",
            "-p",
            "virtgpu-decode",
            "--bin",
            "virtgpu-decode-sim",
            "--locked",
            "--offline",
            "--config",
            str(cfg_path),
        ]
        res = subprocess.run(cmd, cwd=work_drivers, env=env)
        return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
