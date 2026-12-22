#!/usr/bin/env python3

import re
import subprocess
import sys
import tomllib
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from staged_files import staged_files

ROOT = Path(__file__).resolve().parent.parent
USAGE = f"""Fails when a recipe or a filesystem config brings in X11: a package, a dependency, or a build flag or cargo
feature that turns X11 on. It cannot see a port whose X11 is on by default, so pass the flag that turns it off.

Usage: {sys.argv[0]} [--staged]
  --staged  only the files the next commit adds or changes, as they are staged"""

X11 = re.compile(
    r"^(libx11|libx11-compat|libxcb|libxau|libxdmcp|libice|libsm|libfs|libdmx|libfontenc"
    r"|libx(aw|composite|cursor|cvt|damage|ext|fixes|font2|ft|i|inerama|kbfile|klavier|mu|pm"
    r"|randr|render|res|scrnsaver|shmfence|ss|t|tst|v|vmc|xf86vm)"
    r"|x11|x11proto.*|xcb-.*|xextproto|xtrans|xorg-.*|xserver-.*|xwayland|.*-x11.*|x11-.*)$"
)


OFF = r"(?!(?:disabled|false|off|no|0)\b)"
X11_FLAGS = [
    re.compile(rf"-D(?![\w:.-]*(?:disable|no_|without))[\w:.-]*(?:x11|xcb|xlib|xwayland|glx)[\w-]*(?::\w+)?=[\"']?{OFF}\S+", re.I),
    re.compile(r"-D[\w:.-]+=[\"']?(?:[\w-]+,)*(?:x11|xcb|xwayland)(?![\w-])\S*", re.I),
    re.compile(rf"--(?:with|enable)-(?:[\w-]+-)?(?:x|x11|xcb|xlib|xwayland|glx)(?![\w-])(?:=[\"']?{OFF}\S+|(?!=))", re.I),
    re.compile(r"--features[= ][\"']?(?:[\w/-]+[, ])*(?:[\w-]+/)?(?:x11|xwayland)\b"),
]
X11_FEATURE = re.compile(r"features\s*=\s*\[[^\]]*[\"'](x11|xwayland)[\"']")


def strings(value):
    if isinstance(value, str):
        yield value
    elif isinstance(value, (list, dict)):
        for item in value.values() if isinstance(value, dict) else value:
            yield from strings(item)


def is_x11(dep):
    """Whether a dependency names an X11 package, or the X11 optional part (`pkg.x11`) of one."""
    return any(X11.match(part) for part in dep.removeprefix("host:").split("."))


def tracked(*paths):
    out = subprocess.run(["git", "ls-files", "--cached", "--others", "--exclude-standard", *paths],
                         cwd=ROOT, capture_output=True, text=True, check=True)
    return {p: (ROOT / p).read_text() for p in out.stdout.splitlines() if (ROOT / p).is_file()}


def main(argv):
    if argv not in ([], ["--staged"]):
        print(USAGE, file=sys.stderr)
        return 0 if argv in (["-h"], ["--help"]) else 2
    if argv:
        files = {p: data.decode() for p, data in staged_files(ROOT) if re.match(r"(recipes|config)/.*\.toml$", p)}
    else:
        files = tracked("recipes/**/recipe.toml", "recipes/**/Cargo.toml", "config/**/*.toml")
    found = []
    for rel, text in files.items():
        name = Path(rel).name
        if name == "Cargo.toml":
            found += [f"{rel}: cargo feature {feature}" for feature in X11_FEATURE.findall(text)]
        if not rel.startswith("recipes/") or name != "recipe.toml":
            continue
        if is_x11(Path(rel).parent.name):
            found.append(f"{rel}: recipe of an X11 package")
        recipe = tomllib.loads(text)
        build, package = recipe.get("build", {}), recipe.get("package", {})
        lists = [build.get("dependencies", []), build.get("dev-dependencies", []), package.get("dependencies", [])]
        lists += [opt.get("dependencies", []) for opt in recipe.get("optional-packages", [])]
        found += [f"{rel}: depends on {dep}" for deps in lists for dep in deps if is_x11(dep)]
        flags = {m.group(0) for text in strings(build) for rx in X11_FLAGS for m in rx.finditer(text)}
        found += [f"{rel}: builds with X11 on: {flag}" for flag in sorted(flags)]
    for rel, text in files.items():
        if not rel.startswith("config/"):
            continue
        packages = tomllib.loads(text).get("packages", {})
        found += [
            f"{rel}: installs {pkg}"
            for pkg, rule in packages.items()
            if is_x11(pkg) and rule != "ignore"
        ]
    for line in found:
        print(line)
    print(f"{len(found)} use(s) of X11 found. FerrionOS has no X11: turn it off in the port and use Wayland."
          if found else "No X11 in recipes or configs.")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
