#!/usr/bin/env python3
import argparse
import re
import struct
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAX_CONFIGS = 256
MAX_INCLUDES = 32
MAX_KDL_INCLUDES = 16
MAX_BINDS = 128
MAX_PACKAGES_PER_CONFIG = 512
MAX_FILES_PER_PACKAGE = 65536
PKGAR_HEADER_BYTES = 136
PKGAR_ENTRY_BYTES = 308
PKGAR_PATH_OFFSET = 52
PKGAR_PATH_LEN = 256

SPAWN_RE = re.compile(r'\bspawn\s+"([^"]+)"')
CONFIG_ARG_RE = re.compile(r'"--config"\s*,\s*"([^"]+)"')
KDL_INCLUDE_RE = re.compile(r'(?m)^\s*include\b[^"\n]*"([^"]+)"')


def index_recipes():
    recipes = {}
    for toml_path in sorted((ROOT / "recipes").rglob("recipe.toml")):
        if "source" in toml_path.parts or "target" in toml_path.parts:
            continue
        recipes[toml_path.parent.name] = toml_path.parent
    return recipes


def resolve_config_files(path, depth=0):
    if depth >= MAX_INCLUDES:
        raise ValueError(f"{path}: include depth exceeded {MAX_INCLUDES}")
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    files = {}
    fetched_parents = []
    unfetched_sources = []
    for inc in data.get("include", []):
        inc_path = (path.parent / inc).resolve()
        if not inc_path.is_file():
            if "recipes" in inc_path.parts and "source" in inc_path.parts:
                unfetched_sources.append(inc_path)
                continue
            raise FileNotFoundError(inc_path)
        fetched_parents.append(inc_path)
        inc_files, _, inc_unfetched = resolve_config_files(inc_path, depth + 1)
        files.update(inc_files)
        unfetched_sources.extend(inc_unfetched)
    for entry in data.get("files", []):
        fpath = entry.get("path")
        if fpath:
            files[fpath] = entry.get("data", "")
    return files, fetched_parents, unfetched_sources


def extract_binds_blocks(kdl_text):
    blocks = []
    pos = 0
    while True:
        idx = kdl_text.find("binds", pos)
        if idx < 0:
            break
        brace = kdl_text.find("{", idx)
        if brace < 0:
            break
        between = kdl_text[idx + 5:brace]
        if between.strip():
            pos = idx + 5
            continue
        depth = 0
        end = -1
        for cur in range(brace, len(kdl_text)):
            ch = kdl_text[cur]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end = cur
                    break
        if end < 0:
            break
        blocks.append(kdl_text[brace:end + 1])
        pos = end + 1
    return blocks


def collect_session_spawns(files, kdl_path):
    spawns = []
    visited = set()
    queue = [kdl_path]
    steps = 0
    while queue:
        if steps >= MAX_KDL_INCLUDES:
            raise ValueError(f"{kdl_path}: KDL include count exceeded {MAX_KDL_INCLUDES}")
        cur_path = queue.pop(0)
        if cur_path in visited:
            continue
        visited.add(cur_path)
        steps += 1
        text = files.get(cur_path, "")
        if not text:
            if cur_path == kdl_path:
                raise ValueError(f"missing session config {kdl_path}")
            continue
        for block in extract_binds_blocks(text):
            for cmd in SPAWN_RE.findall(block):
                spawns.append((cur_path, cmd))
                if len(spawns) > MAX_BINDS:
                    raise ValueError(f"{kdl_path}: bind count exceeded {MAX_BINDS}")
        for inc in KDL_INCLUDE_RE.findall(text):
            if inc.startswith("~"):
                continue
            queue.append(inc)
    return spawns


def list_config_packages(installer_bin, cfg_path, fetched_parents, unfetched_sources):
    targets = [cfg_path] if not unfetched_sources else fetched_parents
    packages = []
    seen = set()
    for target_cfg in targets:
        proc = subprocess.run(
            [str(installer_bin), f"--config={target_cfg}", "--list-packages"],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip().splitlines()
            msg = detail[-1] if detail else f"exit {proc.returncode}"
            raise RuntimeError(f"redox_installer --list-packages failed for {target_cfg}: {msg}")
        for line in proc.stdout.splitlines():
            pkg = line.strip()
            if not pkg or pkg in seen:
                continue
            seen.add(pkg)
            packages.append(pkg)
            if len(packages) > MAX_PACKAGES_PER_CONFIG:
                raise ValueError(f"{cfg_path}: package count exceeded {MAX_PACKAGES_PER_CONFIG}")
    return packages


def read_pkgar_paths(pkgar_path):
    raw = pkgar_path.read_bytes()
    if len(raw) < PKGAR_HEADER_BYTES:
        raise ValueError(f"{pkgar_path}: truncated pkgar header ({len(raw)} bytes)")
    _, _, _, count = struct.unpack_from("<64s32s32sQ", raw, 0)
    if count > MAX_FILES_PER_PACKAGE:
        raise ValueError(f"{pkgar_path}: entry count {count} exceeds {MAX_FILES_PER_PACKAGE}")
    table_end = PKGAR_HEADER_BYTES + count * PKGAR_ENTRY_BYTES
    if len(raw) < table_end:
        raise ValueError(f"{pkgar_path}: truncated entry table for {count} entries")
    paths = set()
    for idx in range(count):
        base = PKGAR_HEADER_BYTES + idx * PKGAR_ENTRY_BYTES + PKGAR_PATH_OFFSET
        raw_path = raw[base:base + PKGAR_PATH_LEN].split(b"\x00", 1)[0]
        if raw_path:
            decoded = raw_path.decode("utf-8", errors="replace").lstrip("/")
            paths.add("/" + decoded)
    return paths


def read_stage_dir_paths(stage_dir):
    paths = set()
    count = 0
    for item in stage_dir.rglob("*"):
        if item.is_dir() and not item.is_symlink():
            continue
        count += 1
        if count > MAX_FILES_PER_PACKAGE:
            raise ValueError(f"{stage_dir}: file count exceeds {MAX_FILES_PER_PACKAGE}")
        paths.add("/" + item.relative_to(stage_dir).as_posix())
    return paths


def load_package_files(pkg_name, recipe_dir, target_triple, cache):
    key = (pkg_name, target_triple)
    if key in cache:
        return cache[key]
    target_dir = recipe_dir / "target" / target_triple
    stage_toml = target_dir / "stage.toml"
    stage_pkgar = target_dir / "stage.pkgar"
    stage_dir = target_dir / "stage"
    if not stage_toml.is_file():
        cache[key] = None
        return None
    if stage_pkgar.is_file():
        paths = read_pkgar_paths(stage_pkgar)
    elif stage_dir.is_dir():
        paths = read_stage_dir_paths(stage_dir)
    else:
        cache[key] = None
        return None
    cache[key] = paths
    return paths


def target_for_config(rel_path, default_arch):
    parts = Path(rel_path).parts
    if len(parts) >= 2 and parts[1] in ("x86_64", "aarch64", "riscv64gc"):
        return f"{parts[1]}-unknown-redox"
    return f"{default_arch}-unknown-redox"


def check_config(cfg_path, installer_bin, recipes, stage_cache, default_arch):
    rel = cfg_path.relative_to(ROOT).as_posix()
    files, fetched_parents, unfetched_sources = resolve_config_files(cfg_path)
    session_unit = files.get("/usr/lib/init.d/30_ferrion_session.service", "").strip()
    if not session_unit:
        return None

    login_toml = files.get("/etc/login-session.toml", "")
    kdl_path = "/etc/ferrion-wm/session.kdl"
    m_cfg = CONFIG_ARG_RE.search(login_toml)
    if m_cfg:
        kdl_path = m_cfg.group(1)

    try:
        spawns = collect_session_spawns(files, kdl_path)
    except ValueError as err:
        return (False, f"FAIL {rel}: {err}")

    if not spawns:
        return (False, f"FAIL {rel}: {kdl_path} has no spawn binds")

    bad_paths = [cmd for _, cmd in spawns if not cmd.startswith("/")]
    if bad_paths:
        return (False, f"FAIL {rel}: non-absolute spawn command(s): {', '.join(bad_paths)}")

    try:
        packages = list_config_packages(installer_bin, cfg_path, fetched_parents, unfetched_sources)
    except (RuntimeError, ValueError) as err:
        return (False, f"FAIL {rel}: UNKNOWN ({err})")

    target_triple = target_for_config(rel, default_arch)
    shipped_by = {}
    uncooked = []
    for pkg in packages:
        recipe_dir = recipes.get(pkg)
        if recipe_dir is None:
            uncooked.append(pkg)
            continue
        pkg_files = load_package_files(pkg, recipe_dir, target_triple, stage_cache)
        if pkg_files is None:
            uncooked.append(pkg)
            continue
        for fpath in pkg_files:
            shipped_by.setdefault(fpath, pkg)

    missing = []
    unknown = []
    matched = []
    for _, cmd in spawns:
        if cmd in shipped_by:
            matched.append(f"{cmd} ({shipped_by[cmd]})")
        elif cmd in files and files[cmd].strip():
            matched.append(f"{cmd} (config-file)")
        elif uncooked:
            unknown.append(cmd)
        else:
            missing.append(cmd)

    if missing or unknown:
        parts = []
        if missing:
            parts.append("missing " + ", ".join(sorted(set(missing))))
        if unknown:
            sample = ", ".join(uncooked[:5]) + ("..." if len(uncooked) > 5 else "")
            parts.append(f"UNKNOWN ({', '.join(sorted(set(unknown)))} not in cooked stages; uncooked: {sample})")
        return (False, f"FAIL {rel}: {'; '.join(parts)}")

    unique_matched = list(dict.fromkeys(matched))
    return (True, f"PASS {rel}: {len(spawns)} bind(s) verified ({', '.join(unique_matched)})")


def main():
    parser = argparse.ArgumentParser(description="Check that every spawn bind in a ferrion-wm session config resolves to a shipped package binary.")
    parser.add_argument("configs", nargs="*", help="optional config paths (default: all config/**/*.toml)")
    parser.add_argument("--arch", default="x86_64")
    parser.add_argument("--installer", type=Path, default=ROOT / "build" / "fstools" / "bin" / "redox_installer")
    args = parser.parse_args()

    if not args.installer.is_file():
        print(f"FAIL: redox_installer not found at {args.installer}; run `make fstools` first", file=sys.stderr)
        return 1

    if args.configs:
        configs = [Path(c).resolve() for c in args.configs]
    else:
        configs = sorted(
            p for p in (ROOT / "config").rglob("*.toml")
            if not p.name.startswith("my_")
        )
    if len(configs) > MAX_CONFIGS:
        print(f"FAIL: config count {len(configs)} exceeds limit {MAX_CONFIGS}", file=sys.stderr)
        return 1

    recipes = index_recipes()
    stage_cache = {}
    checked = 0
    failures = 0

    for cfg in configs:
        res = check_config(cfg, args.installer, recipes, stage_cache, args.arch)
        if res is None:
            continue
        ok, line = res
        checked += 1
        if not ok:
            failures += 1
        print(line)

    if checked == 0:
        print("FAIL: no ferrion-wm session configs found", file=sys.stderr)
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
