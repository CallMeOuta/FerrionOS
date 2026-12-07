import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def configure_host_rust_backend(env, error_cls=RuntimeError):
    backend = env.get("HOST_RUST_BACKEND", "cranelift")
    if backend not in ("cranelift", "llvm"):
        raise error_cls(f"Unsupported HOST_RUST_BACKEND '{backend}': choose cranelift or llvm")
    if "CARGO_PROFILE_DEV_CODEGEN_BACKEND" in env or backend == "llvm":
        return env
    try:
        sysroot = subprocess.run(["rustc", "--print", "sysroot"], cwd=ROOT, env=env, capture_output=True, text=True)
    except FileNotFoundError as exc:
        raise error_cls("rustc is not installed") from exc
    if sysroot.returncode == 0:
        rustlib = Path(sysroot.stdout.strip()) / "lib" / "rustlib"
        if rustlib.is_dir():
            for lib in rustlib.glob("*/codegen-backends/*rustc_codegen_cranelift*"):
                if "nightly" in lib.name or "nightly" in sysroot.stdout:
                    env["CARGO_UNSTABLE_CODEGEN_BACKEND"] = "true"
                    env["CARGO_PROFILE_DEV_CODEGEN_BACKEND"] = "cranelift"
                    return env
    vv = subprocess.run(["rustc", "-vV"], cwd=ROOT, env=env, capture_output=True, text=True)
    host = next((line.split(":", 1)[1].strip() for line in vv.stdout.splitlines() if line.startswith("host:")), "")
    print(f"HOST_RUST_BACKEND=cranelift unavailable for {host or 'host'}; falling back to llvm", file=sys.stderr)
    return env


def host_cargo_env(base_env=None, error_cls=RuntimeError):
    env = dict(os.environ if base_env is None else base_env)
    return configure_host_rust_backend(env, error_cls=error_cls)
