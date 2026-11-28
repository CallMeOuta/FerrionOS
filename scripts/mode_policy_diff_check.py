#!/usr/bin/env python3
import argparse
import hashlib
import json
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

from edid_fixtures import (
    MAX_CORPUS_FIXTURES,
    MAX_FIXTURE_BYTES,
    SKIP_DMT_BLOCKS,
    get_edid_decode_version,
    run_edid_decode,
)

MAX_REDUCED_HBLANK = 160
EQUAL_REFRESH_TOLERANCE_MHZ = 500
MAX_MODES_PER_OUTPUT = 64
RUSTC_TIMEOUT_S = 60
HARNESS_TIMEOUT_S = 15

DTD_RE = re.compile(
    r"^\s+DTD(?:\s+\d+)?:\s+(\d+)x(\d+)(i?)\s+([0-9.]+)\s+Hz\s+\S+\s+([0-9.]+)\s+kHz\s+([0-9.]+)\s+MHz\b(.*)$"
)
VIC_RE = re.compile(
    r"^\s+VIC\s+(\d+):\s+(\d+)x(\d+)(i?)\s+([0-9.]+)\s+Hz\s+\S+\s+([0-9.]+)\s+kHz\s+([0-9.]+)\s+MHz\b(.*)$"
)
H_TIMING_RE = re.compile(r"^\s+Hfront\s+(\d+)\s+Hsync\s+(\d+)\s+Hback\s+(\d+)\b")
V_TIMING_RE = re.compile(r"^\s+Vfront\s+(\d+)\s+Vsync\s+(\d+)\s+Vback\s+(\d+)\b")

POLICY_ADAPTER_RS = r"""
#[allow(dead_code)]
#[path = "__MODE_POLICY_RS__"]
mod mode_policy;

use std::env;
use std::fs;

fn main() {
    let path = env::args().nth(1).expect("missing modes file");
    let text = fs::read_to_string(&path).expect("failed to read modes file");
    let mut modes = Vec::new();
    for line in text.lines() {
        if line.is_empty() {
            continue;
        }
        let cols: Vec<&str> = line.split('\t').collect();
        assert_eq!(cols.len(), 7, "bad mode row");
        let width: u32 = cols[0].parse().unwrap();
        let height: u32 = cols[1].parse().unwrap();
        let refresh_mhz: u32 = cols[2].parse().unwrap();
        let clock_khz: u32 = cols[3].parse().unwrap();
        let htotal: u32 = cols[4].parse().unwrap();
        let vtotal: u32 = cols[5].parse().unwrap();
        let is_preferred: bool = cols[6] == "1";
        modes.push(mode_policy::OutputMode {
            width,
            height,
            refresh_mhz,
            clock_khz,
            htotal,
            vtotal,
            is_preferred,
            reduced_blanking: mode_policy::is_reduced_blanking(width, htotal),
        });
    }
    match mode_policy::pick_default_mode(&modes) {
        Some(idx) => {
            let m = &modes[idx];
            println!(
                "{{\"index\":{},\"width\":{},\"height\":{},\"refresh_mhz\":{},\"htotal\":{},\"vtotal\":{},\"reduced_blanking\":{}}}",
                idx, m.width, m.height, m.refresh_mhz, m.htotal, m.vtotal, m.reduced_blanking
            );
        }
        None => {
            println!("{{\"index\":null}}");
        }
    }
}
"""


def parse_edid_decode_timings(raw_text: str) -> list[dict]:
    """Parses progressive timings with exact clock, htotal, vtotal, refresh_mhz, and preferred flags from edid-decode output."""
    modes: list[dict] = []
    block_kind = None
    in_skip_dmt = False
    did_tag = None
    base_first_dtd = False
    pending_idx = None

    for line in raw_text.splitlines():
        if line.startswith("Block 0, Base EDID:"):
            block_kind = "base"
            in_skip_dmt = False
            did_tag = None
            pending_idx = None
            continue
        if re.match(r"^Block \d+, CTA-861 Extension Block:", line):
            block_kind = "cta"
            in_skip_dmt = False
            did_tag = None
            pending_idx = None
            continue
        if re.match(r"^Block \d+, DisplayID Extension Block:", line):
            block_kind = "displayid"
            in_skip_dmt = False
            did_tag = None
            pending_idx = None
            continue
        if line.startswith("Block "):
            block_kind = "other"
            in_skip_dmt = False
            did_tag = None
            pending_idx = None
            continue

        stripped = line.strip()
        if any(stripped.startswith(prefix) for prefix in SKIP_DMT_BLOCKS):
            in_skip_dmt = True
            pending_idx = None
            continue
        if stripped.startswith("Detailed Timing Descriptors:") or stripped.startswith("Display Range Limits:"):
            in_skip_dmt = False
        if block_kind == "displayid":
            if "Video Timing Modes Type 1" in line:
                did_tag = "displayid-type1"
                pending_idx = None
                continue
            if "Video Timing Modes Type 7" in line:
                did_tag = "displayid-type7"
                pending_idx = None
                continue
        if in_skip_dmt:
            continue

        if pending_idx is not None:
            mh = H_TIMING_RE.match(line)
            if mh:
                hblank = int(mh.group(1)) + int(mh.group(2)) + int(mh.group(3))
                modes[pending_idx]["htotal"] = modes[pending_idx]["width"] + hblank
                continue
            mv = V_TIMING_RE.match(line)
            if mv:
                vblank = int(mv.group(1)) + int(mv.group(2)) + int(mv.group(3))
                modes[pending_idx]["vtotal"] = modes[pending_idx]["height"] + vblank
                pending_idx = None
                continue

        m_dtd = DTD_RE.match(line)
        if m_dtd:
            pending_idx = None
            w = int(m_dtd.group(1))
            h = int(m_dtd.group(2))
            if m_dtd.group(3):
                continue
            hz = float(m_dtd.group(4))
            hfreq_khz = float(m_dtd.group(5))
            pclk_mhz = float(m_dtd.group(6))
            tail = m_dtd.group(7)
            clock_khz = int(round(pclk_mhz * 1000.0))
            htotal = int(round((pclk_mhz * 1000.0) / hfreq_khz)) if hfreq_khz > 0 else w
            vtotal = int(round((hfreq_khz * 1000.0) / hz)) if hz > 0 else h
            refresh_mhz = int(round(hz * 1000.0))
            if block_kind == "base":
                pref = not base_first_dtd
                base_first_dtd = True
                src = "base-dtd"
            elif block_kind == "cta":
                pref = False
                src = "cta-dtd"
            elif block_kind == "displayid" and did_tag in ("displayid-type1", "displayid-type7"):
                pref = "preferred" in tail
                src = did_tag
            else:
                continue
            modes.append(
                {
                    "width": w,
                    "height": h,
                    "refresh_mhz": refresh_mhz,
                    "clock_khz": clock_khz,
                    "htotal": htotal,
                    "vtotal": vtotal,
                    "is_preferred": pref,
                    "source_block": src,
                }
            )
            pending_idx = len(modes) - 1
            continue

        m_vic = VIC_RE.match(line)
        if m_vic and block_kind == "cta":
            pending_idx = None
            w = int(m_vic.group(2))
            h = int(m_vic.group(3))
            if m_vic.group(4):
                continue
            hz = float(m_vic.group(5))
            hfreq_khz = float(m_vic.group(6))
            pclk_mhz = float(m_vic.group(7))
            tail = m_vic.group(8)
            clock_khz = int(round(pclk_mhz * 1000.0))
            htotal = int(round((pclk_mhz * 1000.0) / hfreq_khz)) if hfreq_khz > 0 else w
            vtotal = int(round((hfreq_khz * 1000.0) / hz)) if hz > 0 else h
            refresh_mhz = int(round(hz * 1000.0))
            modes.append(
                {
                    "width": w,
                    "height": h,
                    "refresh_mhz": refresh_mhz,
                    "clock_khz": clock_khz,
                    "htotal": htotal,
                    "vtotal": vtotal,
                    "is_preferred": "(native)" in tail,
                    "source_block": "cta-vic",
                }
            )

    for m in modes:
        denom = m["htotal"] * m["vtotal"]
        if m["clock_khz"] > 0 and denom > 0:
            m["refresh_mhz"] = (m["clock_khz"] * 1_000_000 + denom // 2) // denom
        m["reduced_blanking"] = m["htotal"] > m["width"] and (m["htotal"] - m["width"]) <= MAX_REDUCED_HBLANK

    return modes[:MAX_MODES_PER_OUTPUT]


def oracle_pick_default(modes: list[dict]) -> dict | None:
    """Implements the SPEC-output-override.md default policy independently from edid-decode timings."""
    if not modes:
        return None
    pref_mode = next((m for m in modes if m["is_preferred"]), modes[0])
    target_size = (pref_mode["width"], pref_mode["height"])
    candidates = [(i, m) for i, m in enumerate(modes) if (m["width"], m["height"]) == target_size]
    assert candidates
    max_mhz = max(m["refresh_mhz"] for _, m in candidates)
    near_max = [
        (i, m) for i, m in candidates if (max_mhz - m["refresh_mhz"]) <= EQUAL_REFRESH_TOLERANCE_MHZ
    ]
    best_idx, best = min(
        near_max,
        key=lambda item: (1 if item[1]["reduced_blanking"] else 0, -item[1]["refresh_mhz"], item[0]),
    )
    return {
        "index": best_idx,
        "width": best["width"],
        "height": best["height"],
        "refresh_mhz": best["refresh_mhz"],
        "htotal": best["htotal"],
        "vtotal": best["vtotal"],
        "reduced_blanking": best["reduced_blanking"],
    }


def baseline_pick_first(modes: list[dict]) -> dict | None:
    """Simulates pre-R2 ferrion-wm-backend scan_connected choosing info.modes().first()."""
    if not modes:
        return None
    first = modes[0]
    return {
        "index": 0,
        "width": first["width"],
        "height": first["height"],
        "refresh_mhz": first["refresh_mhz"],
        "htotal": first["htotal"],
        "vtotal": first["vtotal"],
        "reduced_blanking": first["reduced_blanking"],
    }


def build_policy_harness(container_cmd: list[str], mode_policy_rs: str, work_dir: Path, repo_root: Path) -> Path:
    rel_work = work_dir.relative_to(repo_root)
    adapter_src = POLICY_ADAPTER_RS.replace("__MODE_POLICY_RS__", f"/mnt/redox/{mode_policy_rs}")
    adapter_path = work_dir / "adapter_mode_policy.rs"
    adapter_path.write_text(adapter_src, encoding="utf-8")
    bin_path = work_dir / "mode_policy_harness"
    cmd = container_cmd + [
        "rustc",
        "--edition",
        "2021",
        "-O",
        f"/mnt/redox/{rel_work / adapter_path.name}",
        "-o",
        f"/mnt/redox/{rel_work / bin_path.name}",
    ]
    subprocess.run(cmd, check=True, timeout=RUSTC_TIMEOUT_S)
    return bin_path


def run_policy_harness(
    container_cmd: list[str], bin_path: Path, modes: list[dict], work_dir: Path, repo_root: Path
) -> dict | None:
    rows = [
        f"{m['width']}\t{m['height']}\t{m['refresh_mhz']}\t{m['clock_khz']}\t{m['htotal']}\t{m['vtotal']}\t{1 if m['is_preferred'] else 0}"
        for m in modes
    ]
    in_path = work_dir / "modes.tsv"
    in_path.write_text("\n".join(rows) + ("\n" if rows else ""), encoding="utf-8")
    rel_bin = bin_path.relative_to(repo_root)
    rel_in = in_path.relative_to(repo_root)
    out = subprocess.check_output(
        container_cmd + [f"/mnt/redox/{rel_bin}", f"/mnt/redox/{rel_in}"],
        timeout=HARNESS_TIMEOUT_S,
    )
    parsed = json.loads(out.decode("utf-8", errors="replace").strip())
    return None if parsed["index"] is None else parsed


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Differential mode policy check against edid-decode timings + SPEC-output-override.md."
    )
    parser.add_argument("--corpus-dir", type=Path, default=Path("scripts/edid-corpus"))
    parser.add_argument(
        "--mode",
        choices=("baseline", "policy"),
        required=True,
        help="baseline (pre-R2 first-mode pick) or policy (host-compiled mode_policy.rs)",
    )
    parser.add_argument(
        "--mode-policy-rs",
        default="recipes/core/ferrion-wm-backend/crate/src/mode_policy.rs",
        help="Path relative to repo root of mode_policy.rs (for --mode policy)",
    )
    parser.add_argument(
        "--container-cmd",
        required=True,
        help="Prefix command to execute tools inside the build container with repo mounted at /mnt/redox",
    )
    parser.add_argument("--out", type=Path, default=None)
    args = parser.parse_args(argv)

    repo_root = Path.cwd().resolve()
    container_cmd = shlex.split(args.container_cmd)
    oracle_cmd = container_cmd + ["edid-decode"]
    oracle_version = get_edid_decode_version(oracle_cmd)

    manifest = json.loads((args.corpus_dir / "manifest.json").read_text(encoding="utf-8"))
    fixtures = manifest["fixtures"]
    assert len(fixtures) <= MAX_CORPUS_FIXTURES

    build_tmp_base = repo_root / "build" / "mode-policy-diff-tmp"
    build_tmp_base.mkdir(parents=True, exist_ok=True)

    results = []
    differing = 0
    evaluated = 0

    with tempfile.TemporaryDirectory(dir=build_tmp_base, prefix="run-") as tmpdir:
        work_dir = Path(tmpdir)
        bin_path = (
            build_policy_harness(container_cmd, args.mode_policy_rs, work_dir, repo_root)
            if args.mode == "policy"
            else None
        )

        for fixture in fixtures:
            edid_path = args.corpus_dir / fixture["file"]
            raw = edid_path.read_bytes()
            assert 1 <= len(raw) <= MAX_FIXTURE_BYTES
            assert hashlib.sha256(raw).hexdigest() == fixture["sha256"]

            malformed = fixture.get("malformed")
            if malformed is not None and malformed.get("expected_error") is not None:
                results.append({"name": fixture["name"], "skipped": "malformed_error", "ok": True})
                continue

            raw_text, _rc = run_edid_decode(oracle_cmd, raw)
            modes = parse_edid_decode_timings(raw_text)
            if not modes:
                results.append({"name": fixture["name"], "skipped": "no_modes", "ok": True})
                continue

            evaluated += 1
            expected = oracle_pick_default(modes)
            if args.mode == "baseline":
                actual = baseline_pick_first(modes)
            else:
                assert bin_path is not None
                actual = run_policy_harness(container_cmd, bin_path, modes, work_dir, repo_root)

            ok = actual == expected
            if not ok:
                differing += 1
            results.append(
                {
                    "name": fixture["name"],
                    "ok": ok,
                    "mode_count": len(modes),
                    "expected": expected,
                    "actual": actual,
                }
            )

    report = {
        "oracle_version": oracle_version,
        "mode": args.mode,
        "max_reduced_hblank": MAX_REDUCED_HBLANK,
        "equal_refresh_tolerance_mhz": EQUAL_REFRESH_TOLERANCE_MHZ,
        "total_fixtures": len(fixtures),
        "evaluated_fixtures": evaluated,
        "differing_fixtures": differing,
        "results": results,
    }
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(f"oracle: {oracle_version}")
    print(f"mode: {args.mode} (MAX_REDUCED_HBLANK={MAX_REDUCED_HBLANK}, EQUAL_REFRESH_TOLERANCE_MHZ={EQUAL_REFRESH_TOLERANCE_MHZ})")
    print(f"fixtures: {differing}/{evaluated} differ (total corpus={len(fixtures)})")
    for r in results:
        if not r["ok"]:
            e = r["expected"]
            a = r["actual"]
            print(
                f"  DIFF {r['name']}: expected idx={e['index']} {e['width']}x{e['height']}@{e['refresh_mhz']}mHz(ht={e['htotal']},rb={e['reduced_blanking']}) "
                f"actual idx={a['index']} {a['width']}x{a['height']}@{a['refresh_mhz']}mHz(ht={a['htotal']},rb={a['reduced_blanking']})"
            )
    return 0 if differing == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
