#!/usr/bin/env python3

import argparse
import re
import subprocess
import sys
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_rust

ROOT = Path(__file__).resolve().parent.parent
OPS_CRATE_MANIFEST = ROOT / "recipes" / "core" / "ferrion-ops" / "crate" / "Cargo.toml"
OPS_TABLE_PATH = ROOT / "recipes" / "core" / "ferrion-ops" / "ops.json"
CLI_SRC_DIR = ROOT / "recipes" / "core" / "ferrion-cli" / "crate" / "src"
UNREGISTERED_PATH = ROOT / "scripts" / "ops-parity-unregistered.toml"
FIXTURES_DIR = ROOT / "scripts" / "ops-parity-fixtures"
TARGET_DIR = ROOT / "build" / "ferrion-ops-target"
CHECKER_BIN = TARGET_DIR / "debug" / "ferrion-ops-check"

MIN_REASON_LEN = 8
MAX_REASON_LEN = 160
VALID_TARGET_SLICE = re.compile(r"^AS([1-9]|10)$")


def build_checker():
    TARGET_DIR.mkdir(parents=True, exist_ok=True)
    cmd = [
        "cargo",
        "build",
        "--quiet",
        "--locked",
        "--manifest-path",
        str(OPS_CRATE_MANIFEST),
        "--target-dir",
        str(TARGET_DIR),
    ]
    res = subprocess.run(
        cmd,
        cwd=ROOT,
        env=host_rust.host_cargo_env(),
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        sys.stderr.write(res.stdout)
        sys.stderr.write(res.stderr)
        raise RuntimeError(f"failed to build ferrion-ops-check (exit {res.returncode})")
    if not CHECKER_BIN.is_file():
        raise RuntimeError(f"missing checker binary {CHECKER_BIN}")
    return CHECKER_BIN


def load_limits(checker):
    res = subprocess.run([str(checker), "limits"], capture_output=True, text=True, check=True)
    limits = {}
    for line in res.stdout.splitlines():
        key, _, raw = line.partition("=")
        if key and raw:
            limits[key.strip()] = int(raw.strip())
    for required in ("FORMAT_VERSION", "MAX_TABLE_BYTES", "MAX_OPERATIONS", "MAX_UNREGISTERED_VERBS"):
        if required not in limits:
            raise RuntimeError(f"checker limits output missing {required}")
    return limits


def parse_error_code(stderr):
    line = stderr.strip().splitlines()[0] if stderr.strip() else ""
    if line.startswith("ERR "):
        code, _, _ = line[4:].partition(":")
        return code.strip()
    return "unknown-error"


def run_checker(checker, args):
    res = subprocess.run([str(checker), *args], capture_output=True, text=True)
    if res.returncode == 0:
        return True, res.stdout.strip()
    return False, parse_error_code(res.stderr), res.stderr.strip()


def load_table_verbs(checker, table_path):
    res = run_checker(checker, ["verbs", str(table_path)])
    if not res[0]:
        raise RuntimeError(f"table validation failed ({res[1]}): {res[2]}")
    mapping = {}
    for line in res[1].splitlines():
        if not line.strip():
            continue
        verb, op_id = line.split("\t", 1)
        mapping[verb] = op_id
    return mapping


def validate_reason(path, label, reason):
    if not isinstance(reason, str) or not (MIN_REASON_LEN <= len(reason) <= MAX_REASON_LEN):
        raise ValueError(f"{path}: {label} reason length out of bounds")
    if reason.strip() != reason or any(ord(c) < 0x20 or ord(c) == 0x7F for c in reason):
        raise ValueError(f"{path}: {label} reason must be single-line plain text")


def load_verb_baseline(path, max_entries):
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    if data.get("format") != 1:
        raise ValueError(f"{path}: format must be 1")
    extra_top = set(data.keys()) - {"format", "read_only", "unregistered"}
    if extra_top:
        raise ValueError(f"{path}: unknown top-level keys {sorted(extra_top)}")

    raw_ro = data.get("read_only")
    if not isinstance(raw_ro, dict):
        raise ValueError(f"{path}: missing [read_only] table")
    if len(raw_ro) > max_entries:
        raise ValueError(f"{path}: read_only verb count {len(raw_ro)} exceeds limit {max_entries}")
    read_only = {}
    for verb, entry in raw_ro.items():
        if not isinstance(entry, dict):
            raise ValueError(f"{path}: read_only.{verb} must be a table")
        extra = set(entry.keys()) - {"reason"}
        if extra:
            raise ValueError(f"{path}: read_only.{verb} unknown keys {sorted(extra)}")
        reason = entry.get("reason")
        validate_reason(path, f"read_only.{verb}", reason)
        read_only[verb] = reason

    raw_unreg = data.get("unregistered")
    if not isinstance(raw_unreg, dict):
        raise ValueError(f"{path}: missing [unregistered] table")
    if len(raw_unreg) > max_entries:
        raise ValueError(f"{path}: unregistered verb count {len(raw_unreg)} exceeds limit {max_entries}")
    unregistered = {}
    for verb, entry in raw_unreg.items():
        if not isinstance(entry, dict):
            raise ValueError(f"{path}: unregistered.{verb} must be a table")
        extra = set(entry.keys()) - {"reason", "target_slice"}
        if extra:
            raise ValueError(f"{path}: unregistered.{verb} unknown keys {sorted(extra)}")
        reason = entry.get("reason")
        target_slice = entry.get("target_slice")
        validate_reason(path, f"unregistered.{verb}", reason)
        if not isinstance(target_slice, str) or not VALID_TARGET_SLICE.match(target_slice):
            raise ValueError(f"{path}: unregistered.{verb} invalid target_slice {target_slice!r}")
        unregistered[verb] = (reason, target_slice)

    return read_only, unregistered


def extract_enum_body(text, enum_name):
    pattern = re.compile(rf"\b(?:pub\s+)?enum\s+{re.escape(enum_name)}\s*\{{")
    match = pattern.search(text)
    if not match:
        return None
    depth = 1
    idx = match.end()
    while idx < len(text) and depth > 0:
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        idx += 1
    if depth != 0:
        return None
    return text[match.end() : idx - 1]


def extract_enum_variants(body):
    variants = []
    depth_brace = 0
    depth_paren = 0
    current = []
    for ch in body:
        if ch == "{":
            depth_brace += 1
            current.append(ch)
        elif ch == "}":
            depth_brace -= 1
            current.append(ch)
        elif ch == "(":
            depth_paren += 1
            current.append(ch)
        elif ch == ")":
            depth_paren -= 1
            current.append(ch)
        elif ch == "," and depth_brace == 0 and depth_paren == 0:
            item = "".join(current).strip()
            if item:
                variants.append(item)
            current = []
        else:
            current.append(ch)
    tail = "".join(current).strip()
    if tail:
        variants.append(tail)
    parsed = []
    for item in variants:
        match = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\s*(?:\(([^)]*)\)|\{.*\})?$", item, re.S)
        if not match:
            raise ValueError(f"cannot parse enum variant: {item!r}")
        parsed.append((match.group(1), (match.group(2) or "").strip()))
    return parsed


def extract_package_ops(main_text):
    match = re.search(r'\[\s*op\s*@\s*\(([^)]+)\)\s*,', main_text)
    if not match:
        return []
    return re.findall(r'"([a-z0-9-]+)"', match.group(1))


def extract_action_arms(cli_src_dir):
    main_text = (cli_src_dir / "main.rs").read_text(encoding="utf-8")
    main_body = extract_enum_body(main_text, "Action")
    if main_body is None:
        raise ValueError(f"{cli_src_dir / 'main.rs'}: enum Action not found")
    arms = set()
    for variant, payload in extract_enum_variants(main_body):
        sub_match = re.fullmatch(r"([a-z_][a-z0-9_]*)::Action", payload)
        if sub_match:
            mod_name = sub_match.group(1)
            mod_path = cli_src_dir / f"{mod_name}.rs"
            mod_text = mod_path.read_text(encoding="utf-8")
            mod_body = extract_enum_body(mod_text, "Action")
            if mod_body is None:
                raise ValueError(f"{mod_path}: enum Action not found")
            for sub_var, _ in extract_enum_variants(mod_body):
                arms.add(f"Action::{variant}({mod_name}::Action::{sub_var})")
        elif variant == "Package":
            ops = extract_package_ops(main_text)
            if not ops:
                raise ValueError("Package action found without parsed package ops")
            for op in ops:
                arms.add(f"Action::Package({op})")
        else:
            arms.add(f"Action::{variant}")
    return arms


def extract_verbs(cli_src_dir):
    main_text = (cli_src_dir / "main.rs").read_text(encoding="utf-8")
    match = re.search(r"const\s+VERBS\s*:\s*&\[VerbSpec\]\s*=\s*&\[(.*?)\];", main_text, re.S)
    if not match:
        raise ValueError(f"{cli_src_dir / 'main.rs'}: const VERBS not found")
    block = match.group(1)
    entry_re = re.compile(
        r'VerbSpec\s*\{\s*name:\s*"([^"]+)"\s*,\s*action_arm:\s*"([^"]+)"\s*,\s*mutates:\s*(true|false)\s*,?\s*\}',
        re.S,
    )
    verbs = []
    for m in entry_re.finditer(block):
        verbs.append((m.group(1), m.group(2), m.group(3) == "true"))
    if not verbs:
        raise ValueError(f"{cli_src_dir / 'main.rs'}: VERBS table is empty")
    return verbs


def check_parity(cli_src_dir, table_verbs, read_only, unregistered):
    failures = []
    action_arms = extract_action_arms(cli_src_dir)
    verbs = extract_verbs(cli_src_dir)

    seen_names = set()
    seen_arms = set()
    mutating_verbs = set()
    read_only_verbs = set()

    for name, arm, mutates in verbs:
        if name in seen_names:
            failures.append(("duplicate-verb", name, "duplicate entry in VERBS"))
        seen_names.add(name)
        seen_arms.add(arm)
        if mutates:
            mutating_verbs.add(name)
            if name.split()[0] == "ops":
                failures.append(("forbidden-ops-mutation", name, "ops verbs must be read-only"))
        else:
            read_only_verbs.add(name)

    for arm in sorted(action_arms - seen_arms):
        failures.append(("unlisted-action", arm, "Action variant missing from VERBS"))

    for arm in sorted(seen_arms - action_arms):
        failures.append(("stale-verb-arm", arm, "VERBS action_arm does not exist in Action"))

    for verb in sorted(read_only_verbs):
        if verb not in read_only:
            failures.append(
                (
                    "unlisted-read-only-verb",
                    verb,
                    "read-only ferrion verb is missing from [read_only] in ops-parity-unregistered.toml",
                )
            )

    for verb in sorted(mutating_verbs):
        in_table = verb in table_verbs
        in_unreg = verb in unregistered
        if in_table and in_unreg:
            failures.append(
                (
                    "duplicate-registered-verb",
                    verb,
                    f"verb is registered as {table_verbs[verb]} and still listed in unregistered",
                )
            )
        elif not in_table and not in_unreg:
            failures.append(
                (
                    "unmapped-mutating-verb",
                    verb,
                    "mutating ferrion verb has neither an operation table entry nor an unregistered entry",
                )
            )

    for verb in sorted(read_only):
        if verb not in read_only_verbs:
            failures.append(
                (
                    "stale-read-only-verb",
                    verb,
                    "read_only entry does not match any active read-only verb in VERBS",
                )
            )

    for verb in sorted(unregistered):
        if verb in table_verbs and verb not in mutating_verbs:
            failures.append(("duplicate-registered-verb", verb, "unregistered entry already in operation table"))
        elif verb not in mutating_verbs:
            failures.append(
                (
                    "stale-unregistered-verb",
                    verb,
                    "unregistered entry does not match any active mutating verb in VERBS",
                )
            )

    for verb, op_id in sorted(table_verbs.items()):
        if verb not in mutating_verbs:
            failures.append(
                (
                    "stale-table-verb",
                    verb,
                    f"operation {op_id} cli_verb is not a mutating verb in VERBS",
                )
            )

    return len(action_arms), len(verbs), len(read_only_verbs), len(mutating_verbs), failures


def check_fixtures(checker, limits):
    spec = tomllib.loads((FIXTURES_DIR / "fixtures.toml").read_text(encoding="utf-8"))
    if spec.get("format") != 1:
        raise ValueError("fixtures.toml format must be 1")
    cases = spec.get("case", [])
    if not cases:
        raise ValueError("fixtures.toml defines no cases")
    table_verbs = load_table_verbs(checker, OPS_TABLE_PATH)
    live_ro, live_unreg = load_verb_baseline(UNREGISTERED_PATH, limits["MAX_UNREGISTERED_VERBS"])
    results = []
    problems = []
    for case in cases:
        name = case["name"]
        mode = case["mode"]
        expected = case["expect"]
        if mode == "table":
            res = run_checker(checker, ["check", str(FIXTURES_DIR / case["path"])])
            actual = "ok" if res[0] else res[1]
            detail = res[1] if res[0] else res[2]
        elif mode == "parity":
            src_dir = FIXTURES_DIR / case["cli_src"] if "cli_src" in case else CLI_SRC_DIR
            if "unregistered" in case:
                ro, unreg = load_verb_baseline(
                    FIXTURES_DIR / case["unregistered"], limits["MAX_UNREGISTERED_VERBS"]
                )
            else:
                ro, unreg = live_ro, live_unreg
            _, _, _, _, failures = check_parity(src_dir, table_verbs, ro, unreg)
            if not failures:
                actual = "ok"
                detail = "no failures"
            else:
                actual = failures[0][0]
                detail = f"{failures[0][1]}: {failures[0][2]}"
        else:
            raise ValueError(f"unknown fixture mode {mode!r}")
        results.append((name, expected, actual, detail))
        if actual != expected:
            problems.append(f"fixture {name}: expected {expected}, got {actual} ({detail})")
    return results, problems


def main():
    parser = argparse.ArgumentParser(
        description="Validate FerrionOS operation table and ferrion CLI verb parity."
    )
    parser.add_argument("--table", default=str(OPS_TABLE_PATH))
    parser.add_argument("--cli-src", default=str(CLI_SRC_DIR))
    parser.add_argument("--unregistered", default=str(UNREGISTERED_PATH))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--fixtures-only", action="store_true")
    mode.add_argument("--live-only", action="store_true")
    args = parser.parse_args()

    checker = build_checker()
    limits = load_limits(checker)
    exit_code = 0

    if not args.live_only:
        fixture_results, fixture_problems = check_fixtures(checker, limits)
        for name, expected, actual, detail in fixture_results:
            status = "PASS" if expected == actual else "FAIL"
            print(f"fixture {status} {name}: {actual} (expected {expected}) [{detail}]")
        if fixture_problems:
            for line in fixture_problems:
                print(line, file=sys.stderr)
            exit_code = 1
        else:
            print(f"Fixtures: {len(fixture_results)}/{len(fixture_results)} matched expected outcomes.")

    if not args.fixtures_only:
        table_path = Path(args.table)
        res = run_checker(checker, ["check", str(table_path)])
        if not res[0]:
            print(f"table FAIL {table_path}: {res[1]} ({res[2]})", file=sys.stderr)
            return 1
        table_verbs = load_table_verbs(checker, table_path)
        read_only, unregistered = load_verb_baseline(
            Path(args.unregistered), limits["MAX_UNREGISTERED_VERBS"]
        )
        arm_count, verb_count, ro_count, mutating_count, failures = check_parity(
            Path(args.cli_src), table_verbs, read_only, unregistered
        )
        for code, target, detail in failures:
            print(f"parity FAIL {target}: {code} ({detail})", file=sys.stderr)
        if failures:
            print(f"Parity: {len(failures)} failure(s).")
            exit_code = 1
        else:
            print(
                f"Parity: {res[1]} ops valid, {arm_count} action arms, {verb_count} verbs "
                f"({ro_count} read-only, {mutating_count} mutating: {len(table_verbs)} registered, "
                f"{len(unregistered)} unregistered), 0 failures."
            )

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
