#!/usr/bin/env python3

import re
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FFMPEG_RECIPE = ROOT / "recipes" / "libs" / "ffmpeg" / "recipe.toml"
DAV1D_RECIPE = ROOT / "recipes" / "libs" / "dav1d" / "recipe.toml"
OLD_DAV1D_RECIPE = ROOT / "recipes" / "wip" / "codecs" / "dav1d" / "recipe.toml"
FDK_AAC_FREE_RECIPE = ROOT / "recipes" / "libs" / "fdk-aac-free" / "recipe.toml"
FDK_AAC_FREE_URL_PREFIX = "https://src.fedoraproject.org/repo/pkgs/fdk-aac-free/"
LIBASS_RECIPE = ROOT / "recipes" / "libs" / "libass" / "recipe.toml"
OLD_LIBASS_RECIPE = ROOT / "recipes" / "wip" / "libs" / "other" / "libass" / "recipe.toml"
LIBPLACEBO_RECIPE = ROOT / "recipes" / "libs" / "libplacebo" / "recipe.toml"
MPV_RECIPE = ROOT / "recipes" / "video" / "mpv" / "recipe.toml"
OLD_MPV_RECIPE = ROOT / "recipes" / "wip" / "players" / "mpv" / "recipe.toml"

COMMIT_REV_RE = re.compile(r"^[0-9a-f]{40}$")
FORBIDDEN_MPV_DEPS = frozenset({
    "ffmpeg6",
    "ffmpeg9",
    "libfdk-aac",
    "liborbital",
    "sdl1",
    "sdl2",
})
RETIRED_FFMPEG_RECIPES = frozenset({
    "ffmpeg6",
    "ffmpeg9",
})

MAX_ARRAY_ITEMS = 256
MAX_CONFIG_DEPTH = 32
MAX_CONFIG_FILES = 512
MAX_RECIPE_FILES = 4096

ALLOWED_IMAGE_DECODERS = frozenset({
    "libdav1d",
    "libfdk_aac",
    "vp9",
    "vp8",
    "theora",
    "vp3",
    "mpeg1video",
    "mpeg2video",
    "png",
    "mjpeg",
    "gif",
    "bmp",
    "webp",
    "webp_anim",
    "ffv1",
    "huffyuv",
    "rawvideo",
    "flac",
    "opus",
    "vorbis",
    "mp2",
    "mp2float",
    "mp3",
    "mp3float",
    "mp3adu",
    "mp3adufloat",
    "mp3on4",
    "mp3on4float",
    "pcm_u8",
    "pcm_s8",
    "pcm_s16le",
    "pcm_s16be",
    "pcm_s16le_planar",
    "pcm_s16be_planar",
    "pcm_s24le",
    "pcm_s24be",
    "pcm_s24le_planar",
    "pcm_s24be_planar",
    "pcm_s32le",
    "pcm_s32be",
    "pcm_s32le_planar",
    "pcm_s32be_planar",
    "pcm_f32le",
    "pcm_f32be",
    "pcm_f64le",
    "pcm_f64be",
    "pcm_alaw",
    "pcm_mulaw",
})

ALLOWED_IMAGE_ENCODERS = frozenset({
    "rawvideo",
    "wrapped_avframe",
    "pcm_s16le",
    "pcm_f32le",
})

REQUIRED_FFMPEG_FLAGS = (
    "--disable-everything",
    "--disable-autodetect",
    "--disable-ffplay",
    "--disable-sdl2",
    "--disable-network",
    "--enable-zlib",
    "--enable-libdav1d",
)

FORBIDDEN_FFMPEG_FLAGS = (
    "--enable-gpl",
    "--enable-nonfree",
    "--enable-version3",
    "--enable-ffplay",
    "--enable-sdl2",
    "--enable-network",
)

FORBIDDEN_FFMPEG_DEPS = frozenset({
    "libfdk-aac",
    "liborbital",
    "mesa",
    "sdl1",
    "sdl2",
    "libvulkan",
})


def parse_bash_array(script, name):
    matches = list(re.finditer(rf"(?m)^\s*{re.escape(name)}\+?=\(\s*(.*?)\s*\)", script, re.DOTALL))
    if not matches:
        return None
    items = []
    for match in matches:
        items.extend(tok for tok in match.group(1).split() if tok)
        if len(items) > MAX_ARRAY_ITEMS:
            raise ValueError(f"{name} exceeds bound {MAX_ARRAY_ITEMS}")
    return items


def check_ffmpeg_recipe():
    errors = []
    if not FFMPEG_RECIPE.is_file():
        return [f"{FFMPEG_RECIPE.relative_to(ROOT).as_posix()}: missing recipe"]
    data = tomllib.loads(FFMPEG_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    if "tar" not in source or not source.get("blake3"):
        errors.append("recipes/libs/ffmpeg/recipe.toml: tar source must be pinned by blake3")

    build = data.get("build", {})
    deps = set(build.get("dependencies", [])) | set(build.get("dev-dependencies", []))
    for dep in sorted(deps & FORBIDDEN_FFMPEG_DEPS):
        errors.append(f"recipes/libs/ffmpeg/recipe.toml: forbidden dependency {dep}")
    if "dav1d" not in deps:
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing dependency dav1d")
    if "fdk-aac-free" not in deps:
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing dependency fdk-aac-free")
    if "FFMPEG_AAC_LC" not in build.get("env-vars", []):
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing FFMPEG_AAC_LC in build.env-vars")

    script = build.get("script", "")
    for flag in REQUIRED_FFMPEG_FLAGS:
        if flag not in script:
            errors.append(f"recipes/libs/ffmpeg/recipe.toml: missing required flag {flag}")
    if "--enable-libfdk-aac" not in script:
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing --enable-libfdk-aac")
    for flag in FORBIDDEN_FFMPEG_FLAGS:
        if flag in script:
            errors.append(f"recipes/libs/ffmpeg/recipe.toml: forbidden flag {flag}")

    decoders = parse_bash_array(script, "DECODERS")
    if decoders is None:
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing DECODERS array")
        decoders = []
    for m in re.finditer(r"--enable-decoder=([^\s\"')]+)", script):
        val = m.group(1)
        if val != "${name}":
            decoders.append(val)
    if "libdav1d" not in decoders:
        errors.append("recipes/libs/ffmpeg/recipe.toml: libdav1d missing from enabled decoders")
    if "libfdk_aac" not in decoders:
        errors.append("recipes/libs/ffmpeg/recipe.toml: libfdk_aac missing from enabled decoders")
    for dec in sorted(set(decoders) - ALLOWED_IMAGE_DECODERS):
        errors.append(f"recipes/libs/ffmpeg/recipe.toml: decoder outside image allow-list: {dec}")

    encoders = parse_bash_array(script, "ENCODERS")
    if encoders is None:
        errors.append("recipes/libs/ffmpeg/recipe.toml: missing ENCODERS array")
        encoders = []
    for m in re.finditer(r"--enable-encoder=([^\s\"')]+)", script):
        val = m.group(1)
        if val != "${name}":
            encoders.append(val)
    for enc in sorted(set(encoders) - ALLOWED_IMAGE_ENCODERS):
        errors.append(f"recipes/libs/ffmpeg/recipe.toml: encoder outside image allow-list: {enc}")

    return errors


def check_fdk_aac_free_recipe():
    errors = []
    if not FDK_AAC_FREE_RECIPE.is_file():
        return ["recipes/libs/fdk-aac-free/recipe.toml: missing recipe"]
    data = tomllib.loads(FDK_AAC_FREE_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    tar_url = source.get("tar", "")
    if not isinstance(tar_url, str) or not tar_url.startswith(FDK_AAC_FREE_URL_PREFIX) or "/sha512/" not in tar_url:
        errors.append("recipes/libs/fdk-aac-free/recipe.toml: tar must pin Fedora fdk-aac-free lookaside sha512 URL")
    if not source.get("blake3"):
        errors.append("recipes/libs/fdk-aac-free/recipe.toml: tar source must be pinned by blake3")
    script = data.get("build", {}).get("script", "")
    if "usr/share/licenses/fdk-aac-free/NOTICE" not in script:
        errors.append("recipes/libs/fdk-aac-free/recipe.toml: must install NOTICE to /usr/share/licenses/fdk-aac-free/NOTICE")
    if "usr/share/licenses/fdk-aac-free/README.fedora" not in script:
        errors.append("recipes/libs/fdk-aac-free/recipe.toml: must install README.fedora to /usr/share/licenses/fdk-aac-free/README.fedora")
    return errors


def check_dav1d_recipe():
    errors = []
    if OLD_DAV1D_RECIPE.exists():
        errors.append("recipes/wip/codecs/dav1d/recipe.toml: duplicate wip dav1d recipe still exists")
    if not DAV1D_RECIPE.is_file():
        return errors + ["recipes/libs/dav1d/recipe.toml: missing recipe"]
    data = tomllib.loads(DAV1D_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    if "tar" not in source or not source.get("blake3"):
        errors.append("recipes/libs/dav1d/recipe.toml: tar source must be pinned by blake3")
    script = data.get("build", {}).get("script", "")
    if "usr/share/licenses/dav1d/PATENTS" not in script:
        errors.append("recipes/libs/dav1d/recipe.toml: must install doc/PATENTS to /usr/share/licenses/dav1d/PATENTS")
    return errors


def check_libass_recipe():
    errors = []
    if OLD_LIBASS_RECIPE.exists():
        errors.append("recipes/wip/libs/other/libass/recipe.toml: duplicate wip libass recipe still exists")
    if not LIBASS_RECIPE.is_file():
        return errors + ["recipes/libs/libass/recipe.toml: missing recipe"]
    data = tomllib.loads(LIBASS_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    if "tar" not in source or not source.get("blake3"):
        errors.append("recipes/libs/libass/recipe.toml: tar source must be pinned by blake3")
    return errors


def check_libplacebo_recipe():
    errors = []
    if not LIBPLACEBO_RECIPE.is_file():
        return ["recipes/libs/libplacebo/recipe.toml: missing recipe"]
    data = tomllib.loads(LIBPLACEBO_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    rev = source.get("rev", "")
    if "git" not in source or not isinstance(rev, str) or not COMMIT_REV_RE.match(rev):
        errors.append("recipes/libs/libplacebo/recipe.toml: git source must be pinned by 40-hex commit rev")
    script = data.get("build", {}).get("script", "")
    if "-Dauto_features=disabled" not in script:
        errors.append("recipes/libs/libplacebo/recipe.toml: missing -Dauto_features=disabled")
    return errors


def check_mpv_recipe():
    errors = []
    if OLD_MPV_RECIPE.exists():
        errors.append("recipes/wip/players/mpv/recipe.toml: duplicate wip mpv recipe still exists")
    if not MPV_RECIPE.is_file():
        return errors + ["recipes/video/mpv/recipe.toml: missing recipe"]
    data = tomllib.loads(MPV_RECIPE.read_text(encoding="utf-8"))
    source = data.get("source", {})
    rev = source.get("rev", "")
    if "git" not in source or not isinstance(rev, str) or not COMMIT_REV_RE.match(rev):
        errors.append("recipes/video/mpv/recipe.toml: git source must be pinned by 40-hex commit rev")
    build = data.get("build", {})
    deps = set(build.get("dependencies", [])) | set(build.get("dev-dependencies", []))
    for dep in sorted(deps & FORBIDDEN_MPV_DEPS):
        errors.append(f"recipes/video/mpv/recipe.toml: forbidden dependency {dep}")
    if "ffmpeg" not in deps:
        errors.append("recipes/video/mpv/recipe.toml: missing dependency ffmpeg")
    script = build.get("script", "")
    if "-Dgpl=false" not in script:
        errors.append("recipes/video/mpv/recipe.toml: missing -Dgpl=false")
    if "-Dgpl=true" in script:
        errors.append("recipes/video/mpv/recipe.toml: forbidden -Dgpl=true")
    if "-Dauto_features=disabled" not in script:
        errors.append("recipes/video/mpv/recipe.toml: missing -Dauto_features=disabled")
    if "-Dferrion-audio=enabled" not in script:
        errors.append("recipes/video/mpv/recipe.toml: missing -Dferrion-audio=enabled")
    if "LICENSE.LGPL" not in script:
        errors.append("recipes/video/mpv/recipe.toml: must install LICENSE.LGPL")
    if "LICENSE.GPL" in script:
        errors.append("recipes/video/mpv/recipe.toml: must not install LICENSE.GPL")
    return errors


def is_unfetched_recipe_source(path):
    try:
        parts = path.resolve().relative_to(ROOT).parts
    except ValueError:
        return False
    return len(parts) >= 4 and parts[0] == "recipes" and "source" in parts and not path.exists()


def resolve_packages(path, stack=()):
    resolved = path.resolve()
    if len(stack) >= MAX_CONFIG_DEPTH:
        raise ValueError(f"include depth exceeded {MAX_CONFIG_DEPTH} at {resolved}")
    if resolved in stack:
        raise ValueError(f"include cycle at {resolved}")
    data = tomllib.loads(resolved.read_text(encoding="utf-8"))
    packages = {}
    for inc in data.get("include", []):
        target = resolved.parent / inc
        if is_unfetched_recipe_source(target):
            continue
        packages.update(resolve_packages(target, stack + (resolved,)))
    for pkg, rule in data.get("packages", {}).items():
        if rule == "ignore":
            packages.pop(pkg, None)
        else:
            packages[pkg] = rule
    return packages


def tracked_configs():
    out = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "config/**/*.toml", "config/*.toml"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    )
    paths = [ROOT / p for p in sorted(set(out.stdout.splitlines())) if (ROOT / p).is_file()]
    if len(paths) > MAX_CONFIG_FILES:
        raise ValueError(f"config count {len(paths)} exceeds bound {MAX_CONFIG_FILES}")
    return paths


def tracked_recipes():
    out = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "recipes/**/recipe.toml"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    )
    paths = [ROOT / p for p in sorted(set(out.stdout.splitlines())) if (ROOT / p).is_file()]
    if len(paths) > MAX_RECIPE_FILES:
        raise ValueError(f"recipe count {len(paths)} exceeds bound {MAX_RECIPE_FILES}")
    return paths


def recipe_declared_deps(data):
    build = data.get("build", {})
    package = data.get("package", {})
    deps = set()
    for section, key in (
        (build, "dependencies"),
        (build, "dev-dependencies"),
        (package, "dependencies"),
        (package, "optional-dependencies"),
    ):
        vals = section.get(key, [])
        if isinstance(vals, list):
            for item in vals:
                if isinstance(item, str):
                    deps.add(item)
    return deps


def check_retired_recipes():
    errors = []
    for path in tracked_recipes():
        rel = path.relative_to(ROOT).as_posix()
        name = path.parent.name
        if name in RETIRED_FFMPEG_RECIPES:
            errors.append(f"{rel}: retired FFmpeg recipe {name} must not exist")
            continue
        try:
            data = tomllib.loads(path.read_text(encoding="utf-8"))
        except (OSError, tomllib.TOMLDecodeError) as err:
            errors.append(f"{rel}: failed to parse recipe TOML: {err}")
            continue
        deps = recipe_declared_deps(data)
        for retired in sorted(deps & RETIRED_FFMPEG_RECIPES):
            errors.append(f"{rel}: depends on retired FFmpeg recipe {retired}")
        if not rel.startswith("recipes/wip/") and "libfdk-aac" in deps:
            errors.append(f"{rel}: non-wip recipe depends on forbidden unstripped libfdk-aac")
    return errors


def check_config_conflicts():
    errors = []
    for path in tracked_configs():
        rel = path.relative_to(ROOT).as_posix()
        try:
            packages = resolve_packages(path)
        except (OSError, ValueError, tomllib.TOMLDecodeError) as err:
            errors.append(f"{rel}: failed to resolve packages: {err}")
            continue
        for retired in sorted(RETIRED_FFMPEG_RECIPES & set(packages)):
            errors.append(f"{rel}: installs retired FFmpeg package {retired}")
        if "libfdk-aac" in packages:
            errors.append(f"{rel}: installs forbidden unstripped libfdk-aac package")
    return errors


def main():
    errors = []
    errors.extend(check_ffmpeg_recipe())
    errors.extend(check_dav1d_recipe())
    errors.extend(check_fdk_aac_free_recipe())
    errors.extend(check_libass_recipe())
    errors.extend(check_libplacebo_recipe())
    errors.extend(check_mpv_recipe())
    errors.extend(check_retired_recipes())
    errors.extend(check_config_conflicts())
    for line in errors:
        print(line)
    if errors:
        print(f"{len(errors)} media codec policy issue(s) found")
        return 1
    print("Media codec policy check passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
