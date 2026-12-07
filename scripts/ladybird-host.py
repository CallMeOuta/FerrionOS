#!/usr/bin/env python3

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from ladybird_host_pages import EXAMPLE_COM_REQUIRED_TEXT, EXAMPLE_COM_URL, generate_pages

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_IMAGE = "localhost/ferrion-wt-ladybird:latest"
DEFAULT_BUILD_ROOT = ROOT / "build" / "ladybird-host"

MAX_PAGES = 16
MAX_ELF_FILES = 4096
MAX_PNG_BYTES = 32 * 1024 * 1024
MAX_PNG_DIM = 8192
MAX_PNG_CHUNKS = 1024
MAX_OUTPUT_BYTES = 4 * 1024 * 1024
RUN_TIMEOUT_S = 120
MIN_RUN_TIMEOUT_S = 1
MAX_RUN_TIMEOUT_S = 600
PODMAN_GRACE_S = 15
CONTAINER_CLEANUP_TIMEOUT_S = 30
ELF_MAGIC = b"\x7fELF"
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
FORBIDDEN_NEEDED_COMMON = re.compile(
    r"^(libxcb|libX11|libxkbcommon-x11|libXext|libXrender|libXi|libcpptrace|libdwarf)",
    re.IGNORECASE,
)
FORBIDDEN_NEEDED_HEADLESS = re.compile(r"^(libQt6|libGLX)", re.IGNORECASE)
NEEDED_RE = re.compile(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]")

EXIT_PASS = 0
EXIT_FAIL = 1


def read_loadavg() -> str:
    try:
        return Path("/proc/loadavg").read_text().strip()
    except OSError:
        return "unavailable"


def is_elf(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    try:
        with open(path, "rb") as handle:
            return handle.read(4) == ELF_MAGIC
    except OSError:
        return False


def scan_elf_closure(install_dir: Path, forbid_qt: bool) -> dict:
    assert install_dir.is_dir(), f"install directory missing: {install_dir}"
    entries = {}
    sizes = {}
    violations = []
    scanned = 0
    for path in sorted(install_dir.rglob("*")):
        if not is_elf(path):
            continue
        scanned += 1
        if scanned > MAX_ELF_FILES:
            raise RuntimeError(f"ELF count exceeded MAX_ELF_FILES ({MAX_ELF_FILES})")
        rel = path.relative_to(install_dir).as_posix()
        sizes[rel] = path.stat().st_size
        proc = subprocess.run(
            ["readelf", "-d", str(path)],
            capture_output=True,
            text=True,
            check=True,
        )
        needed = NEEDED_RE.findall(proc.stdout)
        entries[rel] = needed
        for lib in needed:
            if FORBIDDEN_NEEDED_COMMON.match(lib):
                violations.append(f"{rel} links forbidden library {lib}")
            if forbid_qt and FORBIDDEN_NEEDED_HEADLESS.match(lib):
                violations.append(f"{rel} links Qt library {lib} in headless build")
    return {
        "elf_count": scanned,
        "needed": entries,
        "sizes_bytes": sizes,
        "violations": violations,
    }


def paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def verify_png_not_single_color(png_path: Path) -> dict:
    raw = png_path.read_bytes()
    if len(raw) == 0 or len(raw) > MAX_PNG_BYTES:
        raise ValueError(f"{png_path.name}: invalid size {len(raw)}")
    if not raw.startswith(PNG_SIGNATURE):
        raise ValueError(f"{png_path.name}: bad PNG signature")
    offset = 8
    width = 0
    height = 0
    bit_depth = 0
    color_type = 0
    idat_parts = []
    chunks = 0
    while offset < len(raw):
        chunks += 1
        if chunks > MAX_PNG_CHUNKS:
            raise ValueError(f"{png_path.name}: exceeded MAX_PNG_CHUNKS ({MAX_PNG_CHUNKS})")
        if offset + 12 > len(raw):
            raise ValueError(f"{png_path.name}: truncated chunk header")
        length, ctype = struct.unpack(">I4s", raw[offset : offset + 8])
        data_start = offset + 8
        data_end = data_start + length
        if data_end + 4 > len(raw):
            raise ValueError(f"{png_path.name}: truncated chunk payload")
        chunk_data = raw[data_start:data_end]
        if ctype == b"IHDR":
            if length != 13:
                raise ValueError(f"{png_path.name}: invalid IHDR length {length}")
            width, height, bit_depth, color_type, comp, flt, interlace = struct.unpack(">IIBBBBB", chunk_data)
            if not (1 <= width <= MAX_PNG_DIM and 1 <= height <= MAX_PNG_DIM):
                raise ValueError(f"{png_path.name}: dimensions out of bounds {width}x{height}")
            if comp != 0 or flt != 0 or interlace != 0:
                raise ValueError(f"{png_path.name}: unsupported PNG mode comp={comp} flt={flt} interlace={interlace}")
            if bit_depth != 8 or color_type not in (2, 6):
                raise ValueError(f"{png_path.name}: unsupported bit_depth={bit_depth} color_type={color_type}")
        elif ctype == b"IDAT":
            idat_parts.append(chunk_data)
        elif ctype == b"IEND":
            break
        offset = data_end + 4

    if width == 0 or height == 0 or not idat_parts:
        raise ValueError(f"{png_path.name}: missing IHDR or IDAT")

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    expected_bytes = height * (1 + stride)
    decompressed = zlib.decompress(b"".join(idat_parts))
    if len(decompressed) != expected_bytes:
        raise ValueError(f"{png_path.name}: decompressed {len(decompressed)} bytes, expected {expected_bytes}")

    prev = bytearray(stride)
    distinct = set()
    pos = 0
    for _ in range(height):
        ftype = decompressed[pos]
        pos += 1
        row = bytearray(decompressed[pos : pos + stride])
        pos += stride
        if ftype == 0:
            pass
        elif ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + paeth(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"{png_path.name}: invalid PNG filter {ftype}")
        prev = row
        for i in range(0, stride, bpp):
            pixel = bytes(row[i : i + bpp])
            distinct.add(pixel)
            if len(distinct) >= 8:
                break
        if len(distinct) >= 8:
            break

    if len(distinct) < 2:
        raise ValueError(f"{png_path.name}: screenshot is a single solid color")

    return {
        "width": width,
        "height": height,
        "bytes": len(raw),
        "sha256": hashlib.sha256(raw).hexdigest(),
        "distinct_pixels_sampled": len(distinct),
    }


def container_rel(path: Path) -> str:
    return "/work/" + path.resolve().relative_to(ROOT.resolve()).as_posix()


def cleanup_container(container_name: str) -> None:
    subprocess.run(
        ["podman", "rm", "-f", "-t", "0", container_name],
        capture_output=True,
        timeout=CONTAINER_CLEANUP_TIMEOUT_S,
        check=False,
    )


def run_hub_in_container(
    image: str,
    hub_path: Path,
    run_home: Path,
    container_name: str,
    extra_args: list[str],
    disable_sandbox: bool,
    timeout_s: int,
) -> dict:
    assert MIN_RUN_TIMEOUT_S <= timeout_s <= MAX_RUN_TIMEOUT_S, f"timeout out of bounds: {timeout_s}"
    run_home.mkdir(parents=True, exist_ok=True)
    for sub in (".config", ".cache", ".local/share", ".runtime"):
        (run_home / sub).mkdir(parents=True, exist_ok=True)

    c_hub = container_rel(hub_path)
    c_home = container_rel(run_home)
    hub_cmd = [c_hub]
    if disable_sandbox:
        hub_cmd.append("--disable-sandbox")
    hub_cmd.extend(extra_args)

    shell_snippet = (
        "\"$@\"\n"
        "rc=$?\n"
        "sleep 1\n"
        "leftover=\"$(ps -eo pid=,comm= | awk '$2 ~ /^ladybird/ {print $1\":\"$2}')\"\n"
        "if [ -n \"$leftover\" ]; then\n"
        "    printf 'FERRION_LEFTOVER_PROCS=%s\\n' \"$leftover\" >&2\n"
        "    exit 99\n"
        "fi\n"
        "exit \"$rc\"\n"
    )

    cmd = [
        "podman",
        "run",
        "--rm",
        "--name",
        container_name,
        "--timeout",
        str(timeout_s),
        "--userns=keep-id",
        "-v",
        f"{ROOT}:/work",
        "--workdir",
        "/work",
        "-e",
        f"HOME={c_home}",
        "-e",
        f"XDG_CONFIG_HOME={c_home}/.config",
        "-e",
        f"XDG_CACHE_HOME={c_home}/.cache",
        "-e",
        f"XDG_DATA_HOME={c_home}/.local/share",
        "-e",
        f"XDG_RUNTIME_DIR={c_home}/.runtime",
        image,
        "bash",
        "-c",
        shell_snippet,
        "--",
        *hub_cmd,
    ]

    t0 = time.monotonic()
    timed_out = False
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=timeout_s + PODMAN_GRACE_S,
        )
        elapsed_s = round(time.monotonic() - t0, 3)
        if proc.returncode != 0:
            cleanup_container(container_name)
        return {
            "container_name": container_name,
            "returncode": proc.returncode,
            "stdout": proc.stdout[:MAX_OUTPUT_BYTES],
            "stderr": proc.stderr[:MAX_OUTPUT_BYTES],
            "elapsed_s": elapsed_s,
            "timed_out": timed_out,
        }
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        cleanup_container(container_name)
        elapsed_s = round(time.monotonic() - t0, 3)
        return {
            "container_name": container_name,
            "returncode": -1,
            "stdout": (exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or ""))[:MAX_OUTPUT_BYTES],
            "stderr": (exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or ""))[:MAX_OUTPUT_BYTES],
            "elapsed_s": elapsed_s,
            "timed_out": timed_out,
        }


def parse_overrides(values: list[str]) -> dict[str, str]:
    out = {}
    for item in values:
        if "=" not in item:
            raise ValueError(f"invalid --expect-override {item!r}, expected NAME=TEXT")
        name, text = item.split("=", 1)
        out[name] = text
    return out


def check_install(
    label: str,
    install_dir: Path,
    image: str,
    work_root: Path,
    forbid_qt: bool,
    expect_ui_bin: bool,
    disable_sandbox: bool,
    skip_network: bool,
    overrides: dict[str, str],
    run_timeout_s: int,
) -> dict:
    result = {
        "label": label,
        "install_dir": str(install_dir),
        "disable_sandbox": disable_sandbox,
        "ok": False,
        "errors": [],
        "pages": {},
    }

    hub_path = install_dir / "libexec" / "ladybird-hub"
    if not hub_path.is_file():
        result["errors"].append(f"missing {hub_path}")
        return result

    ui_bin = install_dir / "bin" / "ladybird"
    if expect_ui_bin and not ui_bin.is_file():
        result["errors"].append(f"missing UI binary {ui_bin}")
    if not expect_ui_bin and ui_bin.exists():
        result["errors"].append(f"unexpected UI binary {ui_bin} in headless install")

    closure = scan_elf_closure(install_dir, forbid_qt=forbid_qt)
    result["elf_closure"] = {
        "elf_count": closure["elf_count"],
        "violations": closure["violations"],
        "sizes_bytes": closure["sizes_bytes"],
    }
    if closure["violations"]:
        result["errors"].extend(closure["violations"])

    ref_dir = work_root / "reference" / label
    pages_dir = work_root / "pages"
    run_home_base = work_root / "run-home" / label
    if run_home_base.exists():
        shutil.rmtree(run_home_base)
    ref_dir.mkdir(parents=True, exist_ok=True)
    pages_dir.mkdir(parents=True, exist_ok=True)

    (ref_dir / "elf-closure.json").write_text(json.dumps(closure, indent=2, sort_keys=True) + "\n")

    page_specs = list(generate_pages())
    assert len(page_specs) + 1 <= MAX_PAGES, "too many pages"

    targets = []
    for spec in page_specs:
        html_file = pages_dir / f"{spec.name}.html"
        html_file.write_text(spec.html, encoding="utf-8")
        expected = overrides.get(spec.name, spec.expected_text)
        targets.append((spec.name, f"file://{container_rel(html_file)}", expected, spec.match_mode))

    if not skip_network:
        expected_example = overrides.get("example-com", EXAMPLE_COM_REQUIRED_TEXT)
        targets.append(("example-com", EXAMPLE_COM_URL, expected_example, "contains"))

    pid = os.getpid()
    for name, url, expected, match_mode in targets:
        page_report = {"url": url, "match_mode": match_mode, "ok": False}

        text_run = run_hub_in_container(
            image=image,
            hub_path=hub_path,
            run_home=run_home_base / f"{name}-text",
            container_name=f"ferrion-ladybird-{label}-{name}-text-{pid}",
            extra_args=["--headless=text", url],
            disable_sandbox=disable_sandbox,
            timeout_s=run_timeout_s,
        )
        actual_text = text_run["stdout"].strip()
        (ref_dir / f"{name}.txt").write_text(text_run["stdout"], encoding="utf-8")
        (ref_dir / f"{name}-text.stderr").write_text(text_run["stderr"], encoding="utf-8")

        text_ok = text_run["returncode"] == 0 and not text_run["timed_out"]
        if not text_ok:
            result["errors"].append(f"{label}/{name}: --headless=text exited {text_run['returncode']}")
        elif match_mode == "exact" and actual_text != expected:
            text_ok = False
            result["errors"].append(
                f"{label}/{name}: text mismatch: expected {expected!r}, got {actual_text!r}"
            )
        elif match_mode == "contains" and expected not in actual_text:
            text_ok = False
            result["errors"].append(
                f"{label}/{name}: expected substring {expected!r} not found in {actual_text!r}"
            )

        png_path = ref_dir / f"{name}.png"
        if png_path.exists():
            png_path.unlink()
        shot_run = run_hub_in_container(
            image=image,
            hub_path=hub_path,
            run_home=run_home_base / f"{name}-screenshot",
            container_name=f"ferrion-ladybird-{label}-{name}-shot-{pid}",
            extra_args=[
                "--headless=screenshot",
                "--window-width=800",
                "--window-height=600",
                f"--screenshot-path={container_rel(png_path)}",
                url,
            ],
            disable_sandbox=disable_sandbox,
            timeout_s=run_timeout_s,
        )
        (ref_dir / f"{name}-screenshot.stderr").write_text(shot_run["stderr"], encoding="utf-8")

        shot_ok = shot_run["returncode"] == 0 and not shot_run["timed_out"] and png_path.is_file()
        png_info = None
        if not shot_ok:
            result["errors"].append(
                f"{label}/{name}: --headless=screenshot failed (rc={shot_run['returncode']}, exists={png_path.is_file()})"
            )
        else:
            try:
                png_info = verify_png_not_single_color(png_path)
            except ValueError as exc:
                shot_ok = False
                result["errors"].append(f"{label}/{name}: {exc}")

        page_report.update(
            {
                "ok": text_ok and shot_ok,
                "text_rc": text_run["returncode"],
                "text_elapsed_s": text_run["elapsed_s"],
                "text_sha256": hashlib.sha256(text_run["stdout"].encode("utf-8")).hexdigest(),
                "screenshot_rc": shot_run["returncode"],
                "screenshot_elapsed_s": shot_run["elapsed_s"],
                "png": png_info,
            }
        )
        result["pages"][name] = page_report

    result["ok"] = len(result["errors"]) == 0
    return result


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Verify the host-side Ladybird L0 builds (Wayland-only Qt UI and headless no-UI) in Podman."
    )
    parser.add_argument("--image", default=DEFAULT_IMAGE, help="Podman image tag to run inside")
    parser.add_argument("--work-root", type=Path, default=DEFAULT_BUILD_ROOT, help="Work directory under build/")
    parser.add_argument("--mode", choices=("both", "ui", "headless"), default="both", help="Which install(s) to check")
    parser.add_argument("--disable-sandbox", action="store_true", help="Pass --disable-sandbox to ladybird-hub")
    parser.add_argument("--skip-network", action="store_true", help="Skip https://example.com/ check")
    parser.add_argument(
        "--expect-override",
        action="append",
        default=[],
        help="Override expected text for a page as NAME=TEXT (used to prove red failure)",
    )
    parser.add_argument(
        "--run-timeout",
        type=int,
        default=int(os.environ.get("LADYBIRD_HOST_TIMEOUT_S", str(RUN_TIMEOUT_S))),
        help=f"Per-run Podman timeout in seconds ({MIN_RUN_TIMEOUT_S}..{MAX_RUN_TIMEOUT_S})",
    )
    args = parser.parse_args(argv)

    if not (MIN_RUN_TIMEOUT_S <= args.run_timeout <= MAX_RUN_TIMEOUT_S):
        print(
            f"ladybird-host: --run-timeout must be between {MIN_RUN_TIMEOUT_S} and {MAX_RUN_TIMEOUT_S}",
            file=sys.stderr,
        )
        return EXIT_FAIL

    try:
        overrides = parse_overrides(args.expect_override)
    except ValueError as exc:
        print(f"ladybird-host: {exc}", file=sys.stderr)
        return EXIT_FAIL

    work_root = args.work_root.resolve()
    try:
        work_root.relative_to(ROOT.resolve())
    except ValueError:
        print(f"ladybird-host: --work-root must stay inside {ROOT}", file=sys.stderr)
        return EXIT_FAIL

    img_check = subprocess.run(["podman", "image", "exists", args.image], capture_output=True)
    if img_check.returncode != 0:
        print(f"RED: Podman image {args.image} does not exist (run scripts/ladybird-host-build.sh image first)")
        return EXIT_FAIL

    targets = []
    if args.mode in ("both", "ui"):
        targets.append(("ui", work_root / "install-ui", False, True))
    if args.mode in ("both", "headless"):
        targets.append(("headless", work_root / "install-headless", True, False))

    load_before = read_loadavg()
    report = {
        "image": args.image,
        "mode": args.mode,
        "disable_sandbox": args.disable_sandbox,
        "loadavg_before": load_before,
        "results": {},
    }

    all_ok = True
    for label, install_dir, forbid_qt, expect_ui_bin in targets:
        res = check_install(
            label=label,
            install_dir=install_dir,
            image=args.image,
            work_root=work_root,
            forbid_qt=forbid_qt,
            expect_ui_bin=expect_ui_bin,
            disable_sandbox=args.disable_sandbox,
            skip_network=args.skip_network,
            overrides=overrides,
            run_timeout_s=args.run_timeout,
        )
        report["results"][label] = res
        if not res["ok"]:
            all_ok = False

    report["loadavg_after"] = read_loadavg()
    report["verdict"] = "PASS" if all_ok else "FAIL"

    ref_root = work_root / "reference"
    ref_root.mkdir(parents=True, exist_ok=True)
    result_path = ref_root / "result.json"
    result_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")

    for label, res in report["results"].items():
        status = "PASS" if res["ok"] else "FAIL"
        print(f"LADYBIRD_HOST {label} {status}")
        for err in res["errors"]:
            print(f"  ERROR: {err}")
    print(f"verdict: {report['verdict']} (details: {result_path})")
    return EXIT_PASS if all_ok else EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
