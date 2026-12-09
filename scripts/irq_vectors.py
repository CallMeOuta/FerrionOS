import json
import os
import re
from pathlib import Path

REQUIRED_IPI_VECTORS = ("0x40", "0x41", "0x42", "0x43")
REQUIRED_FREE_VECTORS = ("0x44", "0x48")

IPI_RE = re.compile(
    r"IRQ_VECTORS_IPI\s+cpu=(\S+)\s+vec=(0x[0-9a-fA-F]+)\s+irq=(\d+)\s+listed=(\d+)\s+open=(\S+)\s+ok=(\d+)"
)
FREE_RE = re.compile(
    r"IRQ_VECTORS_FREE\s+cpu=(\S+)\s+vec=(0x[0-9a-fA-F]+)\s+irq=(\d+)\s+listed=(\d+)\s+open=(\S+)\s+ok=(\d+)"
)
ALLOC_RE = re.compile(
    r"IRQ_VECTORS_ALLOC\s+cpu=(\S+)\s+irq18_post_boot=(\S+)\s+vec1=(-?\d+)\s+vec2=(-?\d+)\s+dup1=(\S+)\s+dup2=(\S+)\s+distinct=(\d+)\s+shared=(\d+)\s+ok=(\d+)"
)
CLOSE_RE = re.compile(
    r"IRQ_VECTORS_CLOSE\s+cpu=(\S+)\s+target_vec=(\d+)\s+target_irq=(\d+)\s+before_listed=(\d+)\s+before_open=(\S+)\s+probe_vec=(\d+)\s+probe_irq=(\d+)\s+probe_open=(\S+)\s+after_listed=(\d+)\s+after_open=(\S+)\s+ok=(\d+)"
)
DONE_RE = re.compile(r"IRQ_VECTORS_DONE\s+cpus=(\d+)\s+fails=(\d+)\s+ok=(\d+)")


def parse_probe_log(text):
    ipis = []
    for m in IPI_RE.finditer(text):
        ipis.append(
            {
                "cpu": m.group(1),
                "vec": m.group(2).lower(),
                "irq": int(m.group(3)),
                "listed": int(m.group(4)),
                "open": m.group(5),
                "ok": int(m.group(6)) == 1,
            }
        )
    frees = []
    for m in FREE_RE.finditer(text):
        frees.append(
            {
                "cpu": m.group(1),
                "vec": m.group(2).lower(),
                "irq": int(m.group(3)),
                "listed": int(m.group(4)),
                "open": m.group(5),
                "ok": int(m.group(6)) == 1,
            }
        )
    alloc = None
    m = ALLOC_RE.search(text)
    if m:
        alloc = {
            "cpu": m.group(1),
            "irq18_post_boot": m.group(2),
            "vec1": int(m.group(3)),
            "vec2": int(m.group(4)),
            "dup1": m.group(5),
            "dup2": m.group(6),
            "distinct": int(m.group(7)),
            "shared": int(m.group(8)),
            "ok": int(m.group(9)) == 1,
        }
    close_row = None
    m = CLOSE_RE.search(text)
    if m:
        close_row = {
            "cpu": m.group(1),
            "target_vec": int(m.group(2)),
            "target_irq": int(m.group(3)),
            "before_listed": int(m.group(4)),
            "before_open": m.group(5),
            "probe_vec": int(m.group(6)),
            "probe_irq": int(m.group(7)),
            "probe_open": m.group(8),
            "after_listed": int(m.group(9)),
            "after_open": m.group(10),
            "ok": int(m.group(11)) == 1,
        }
    done = None
    m = DONE_RE.search(text)
    if m:
        done = {
            "cpus": int(m.group(1)),
            "fails": int(m.group(2)),
            "ok": int(m.group(3)) == 1,
        }
    return {"ipi": ipis, "free": frees, "alloc": alloc, "close": close_row, "done": done}


def ensure_smp_make(make_args):
    filtered = [arg for arg in make_args if not arg.startswith("QEMU_SMP=")]
    smp_val = 4
    for arg in make_args:
        if arg.startswith("QEMU_SMP="):
            try:
                smp_val = max(2, int(arg.split("=", 1)[1]))
            except ValueError:
                smp_val = 4
    filtered.append(f"QEMU_SMP={smp_val}")
    return filtered, smp_val


def run_irq_vectors(args, out, VM, root_shell, run_status):
    if args.arch != "x86_64":
        return False, f"irq-vectors is x86_64 only (got --arch {args.arch})"
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    make_args, smp_val = ensure_smp_make(list(args.make))
    report = {
        "config": args.config,
        "smp": smp_val,
        "load_before": [round(x, 2) for x in os.getloadavg()],
    }
    problems = []
    vm = VM(args, out, make=make_args, snapshot=True)
    probe_lines = []
    try:
        found = vm.wait_serial(r"IRQ_VECTORS_DONE\s+cpus=\d+\s+fails=\d+\s+ok=\d+", args.timeout)
        serial_text = vm.text()
        probe_lines = [line for line in serial_text.splitlines() if "IRQ_VECTORS_" in line]
        if not found:
            problems.append(f"irq-vectors-probe printed no IRQ_VECTORS_DONE within {args.timeout}s")
    finally:
        vm.close()

    report["load_after"] = [round(x, 2) for x in os.getloadavg()]
    probe_text = "\n".join(probe_lines) + ("\n" if probe_lines else "")
    (out / "irq-vectors-probe.log").write_text(probe_text)

    parsed = parse_probe_log(probe_text)
    report["parsed"] = parsed

    done = parsed["done"]
    if done is None:
        problems.append("missing IRQ_VECTORS_DONE line")
    elif done["cpus"] < 2:
        problems.append(f"need >= 2 CPUs for AP close check, got {done['cpus']}")

    expected_cpus = done["cpus"] if done else 0
    if len(parsed["ipi"]) != expected_cpus * len(REQUIRED_IPI_VECTORS):
        problems.append(
            f"ipi rows: expected {expected_cpus * len(REQUIRED_IPI_VECTORS)}, got {len(parsed['ipi'])}"
        )
    for row in parsed["ipi"]:
        if not row["ok"]:
            problems.append(
                f"ipi {row['cpu']} {row['vec']} (irq {row['irq']}): listed={row['listed']} open={row['open']}"
            )

    if len(parsed["free"]) != expected_cpus * len(REQUIRED_FREE_VECTORS):
        problems.append(
            f"free rows: expected {expected_cpus * len(REQUIRED_FREE_VECTORS)}, got {len(parsed['free'])}"
        )
    for row in parsed["free"]:
        if not row["ok"]:
            problems.append(
                f"free {row['cpu']} {row['vec']} (irq {row['irq']}): listed={row['listed']} open={row['open']}"
            )

    alloc = parsed["alloc"]
    if alloc is None:
        problems.append("missing IRQ_VECTORS_ALLOC line")
    elif not alloc["ok"]:
        problems.append(
            f"alloc {alloc['cpu']}: irq18={alloc['irq18_post_boot']} vec1={alloc['vec1']} vec2={alloc['vec2']} "
            f"dup1={alloc['dup1']} dup2={alloc['dup2']} distinct={alloc['distinct']} shared={alloc['shared']}"
        )

    close_row = parsed["close"]
    if close_row is None:
        problems.append("missing IRQ_VECTORS_CLOSE line")
    elif not close_row["ok"]:
        problems.append(
            f"close {close_row['cpu']}: vec {close_row['target_vec']} before={close_row['before_open']}/listed={close_row['before_listed']} "
            f"probe={close_row['probe_open']} after={close_row['after_open']}/listed={close_row['after_listed']}"
        )

    report["problems"] = problems
    report_path = out / "irq-vectors.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")

    if problems:
        return False, f"{len(problems)} failures: {'; '.join(problems[:4])}; see {report_path}"
    return (
        True,
        f"cpus={done['cpus']} ipi_reserved={len(parsed['ipi'])}/{len(parsed['ipi'])} "
        f"free_68_72={len(parsed['free'])}/{len(parsed['free'])} "
        f"alloc=({alloc['vec1']},{alloc['vec2']},distinct={alloc['distinct']},shared={alloc['shared']},irq18={alloc['irq18_post_boot']}) "
        f"close_vec48={close_row['after_open']}; see {report_path}",
    )
