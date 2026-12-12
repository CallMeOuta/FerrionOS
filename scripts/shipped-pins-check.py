#!/usr/bin/env python3
import os
import re
import sys
import tomllib
from collections import deque
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIGS_REL = Path("scripts/shipped-configs.toml")
MAX_SHIPPED_CONFIGS = 64
MAX_CONFIG_INCLUDES = 64
MAX_RECIPE_FILES = 10_000
MAX_CLOSURE_RECIPES = 10_000
MAX_SAME_AS_DEPTH = 8
MAX_RECIPE_WALK_DEPTH = 6
SKIP_RECIPE_DIRS = frozenset({
    ".git",
    "source",
    "source.tmp",
    "source-new",
    "source-old",
    "target",
})
HEX40_RE = re.compile(r"^[0-9a-fA-F]{40}$")
HEX64_RE = re.compile(r"^[0-9a-fA-F]{64}$")

USAGE = f"""Checks that every recipe in the transitive closure of every shipped filesystem
config listed in {DEFAULT_CONFIGS_REL} (including recipes/wip) is pinned by a full 40-hex git
rev, a full 64-hex tar blake3, an in-repo path source, or no remote source.

Usage: {sys.argv[0]} [--root <repo_dir>] [--configs <shipped-configs.toml>]
  --root <dir>      repository root to inspect read-only (default: {DEFAULT_ROOT})
  --configs <path>  TOML file with configs = [...] (default: <root>/{DEFAULT_CONFIGS_REL})
Exit code 1 when any shipped config has an unpinned or unreadable recipe; 2 on bad options."""


def rel(path, root):
    return path.resolve().relative_to(root).as_posix()


def load_shipped_configs(configs_path):
    data = tomllib.loads(configs_path.read_text())
    configs = data.get("configs")
    if not isinstance(configs, list) or not configs:
        raise ValueError(f"{configs_path} must define a non-empty configs list")
    if len(configs) > MAX_SHIPPED_CONFIGS:
        raise ValueError(
            f"{configs_path} lists {len(configs)} configs, exceeding limit {MAX_SHIPPED_CONFIGS}"
        )
    out = []
    for entry in configs:
        if not isinstance(entry, str) or not entry.strip():
            raise ValueError(f"{configs_path} contains invalid config entry {entry!r}")
        out.append(entry)
    return out


def discover_recipes(root):
    recipes_root = root / "recipes"
    if not recipes_root.is_dir():
        raise ValueError(f"recipes directory missing at {recipes_root}")
    found = {}
    queue = deque([(recipes_root, 0)])
    visited = 0
    while queue:
        cur, depth = queue.popleft()
        visited += 1
        if visited > MAX_RECIPE_FILES:
            raise ValueError(f"recipe directory scan exceeded bound {MAX_RECIPE_FILES}")
        recipe_toml = cur / "recipe.toml"
        if recipe_toml.is_file():
            name = cur.name
            found.setdefault(name, []).append(recipe_toml)
            continue
        if depth >= MAX_RECIPE_WALK_DEPTH:
            continue
        try:
            entries = sorted(cur.iterdir(), key=lambda p: p.name)
        except OSError:
            continue
        for entry in entries:
            if entry.is_symlink() or not entry.is_dir():
                continue
            if entry.name in SKIP_RECIPE_DIRS:
                continue
            queue.append((entry, depth + 1))
    resolved = {}
    for name, paths in found.items():
        non_wip = [p for p in paths if p.relative_to(recipes_root).parts[0] != "wip"]
        chosen = sorted(non_wip)[0] if non_wip else sorted(paths)[0]
        resolved[name] = chosen
    return resolved


def load_config_packages(cfg_path, root, stack=()):
    resolved = cfg_path.resolve()
    if not resolved.is_relative_to(root):
        raise ValueError(f"config escapes repository root: {cfg_path}")
    if resolved in stack:
        raise ValueError(f"include cycle at {rel(resolved, root)}")
    if len(stack) >= MAX_CONFIG_INCLUDES:
        raise ValueError(f"include depth exceeded bound {MAX_CONFIG_INCLUDES} at {rel(resolved, root)}")
    data = tomllib.loads(resolved.read_text())
    packages = set()
    raw_pkgs = data.get("packages", {})
    if isinstance(raw_pkgs, dict):
        for pkg_name, pkg_cfg in raw_pkgs.items():
            if pkg_cfg == "ignore":
                continue
            packages.add(pkg_name)
    includes = data.get("include", [])
    if isinstance(includes, list):
        for inc in includes:
            packages |= load_config_packages(resolved.parent / inc, root, stack + (resolved,))
    return packages


def normalize_pkg_name(name):
    base = name.removeprefix("host:")
    if "." in base:
        base = base.split(".", 1)[0]
    return base


def check_shipped_pins(root, configs_path):
    root = root.resolve()
    shipped = load_shipped_configs(configs_path)
    recipe_index = discover_recipes(root)
    parsed_cache = {}
    failures = []
    all_checked_recipes = set()

    def parse_recipe(recipe_toml):
        if recipe_toml not in parsed_cache:
            parsed_cache[recipe_toml] = tomllib.loads(recipe_toml.read_text())
        return parsed_cache[recipe_toml]

    for cfg_rel in shipped:
        cfg_path = root / cfg_rel
        if not cfg_path.is_file():
            failures.append(f"{cfg_rel}: config file is missing")
            continue
        try:
            root_pkgs = load_config_packages(cfg_path, root)
        except (OSError, ValueError, tomllib.TOMLDecodeError) as err:
            failures.append(f"{cfg_rel}: cannot resolve config: {err}")
            continue

        seen_paths = set()
        queue = deque()
        for pkg in sorted(root_pkgs):
            base = normalize_pkg_name(pkg)
            if base not in recipe_index:
                failures.append(f"{cfg_rel}: package {pkg!r} has no recipe")
                continue
            queue.append((recipe_index[base], 0))

        while queue:
            if len(seen_paths) >= MAX_CLOSURE_RECIPES:
                failures.append(f"{cfg_rel}: closure exceeded bound {MAX_CLOSURE_RECIPES}")
                break
            recipe_toml, same_as_depth = queue.popleft()
            resolved_toml = recipe_toml.resolve()
            if resolved_toml in seen_paths:
                continue
            seen_paths.add(resolved_toml)
            all_checked_recipes.add(resolved_toml)
            recipe_rel = rel(resolved_toml, root)
            try:
                data = parse_recipe(resolved_toml)
            except (OSError, tomllib.TOMLDecodeError) as err:
                failures.append(f"{cfg_rel} -> {recipe_rel}: cannot parse recipe.toml: {err}")
                continue

            source = data.get("source")
            if isinstance(source, dict):
                if "same_as" in source:
                    if same_as_depth >= MAX_SAME_AS_DEPTH:
                        failures.append(
                            f"{cfg_rel} -> {recipe_rel}: same_as depth exceeded bound {MAX_SAME_AS_DEPTH}"
                        )
                    else:
                        canon_toml = (resolved_toml.parent / source["same_as"] / "recipe.toml").resolve()
                        if not canon_toml.is_file() or not canon_toml.is_relative_to(root):
                            failures.append(
                                f"{cfg_rel} -> {recipe_rel}: invalid same_as target {source['same_as']!r}"
                            )
                        else:
                            queue.append((canon_toml, same_as_depth + 1))
                elif "git" in source:
                    rev = source.get("rev", "")
                    if not isinstance(rev, str) or not HEX40_RE.match(rev):
                        detail = f"non-40-hex rev {rev!r}" if rev else "missing rev"
                        failures.append(f"{cfg_rel} -> {recipe_rel}: unpinned git source ({detail})")
                elif "tar" in source:
                    digest = source.get("blake3", "")
                    if not isinstance(digest, str) or not HEX64_RE.match(digest):
                        detail = f"non-64-hex blake3 {digest!r}" if digest else "missing blake3"
                        failures.append(f"{cfg_rel} -> {recipe_rel}: unpinned tar source ({detail})")
                elif "path" in source:
                    target = (resolved_toml.parent / source["path"]).resolve()
                    if not target.is_dir() or not target.is_relative_to(root):
                        failures.append(
                            f"{cfg_rel} -> {recipe_rel}: path source outside repository or missing: {source['path']!r}"
                        )

            build = data.get("build", {})
            pkg_section = data.get("package", {})
            dep_names = []
            if isinstance(build, dict):
                dep_names.extend(build.get("dependencies", []) or [])
                dep_names.extend(build.get("dev-dependencies", []) or [])
            if isinstance(pkg_section, dict):
                dep_names.extend(pkg_section.get("dependencies", []) or [])
            for dep in dep_names:
                base = normalize_pkg_name(dep)
                if base not in recipe_index:
                    failures.append(f"{cfg_rel} -> {recipe_rel}: dependency {dep!r} has no recipe")
                    continue
                queue.append((recipe_index[base], 0))

    return shipped, all_checked_recipes, failures


def main(argv):
    root = DEFAULT_ROOT
    configs_path = None
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("-h", "--help"):
            print(USAGE)
            return 0
        if arg == "--root" and i + 1 < len(argv):
            root = Path(argv[i + 1]).resolve()
            i += 2
            continue
        if arg == "--configs" and i + 1 < len(argv):
            configs_path = Path(argv[i + 1]).resolve()
            i += 2
            continue
        print(f"error: unknown argument {arg!r}\n{USAGE}", file=sys.stderr)
        return 2
    if configs_path is None:
        configs_path = root / DEFAULT_CONFIGS_REL
    try:
        shipped, recipes, failures = check_shipped_pins(root, configs_path)
    except (OSError, ValueError, tomllib.TOMLDecodeError) as err:
        print(f"FAIL {err}", file=sys.stderr)
        return 1
    for failure in failures:
        print(f"FAIL {failure}")
    if failures:
        return 1
    print(f"PASS: {len(shipped)} shipped configs, {len(recipes)} unique closure recipes, 0 unpinned")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
