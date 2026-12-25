import base64
import bz2
import calendar
import gzip
import hashlib
import io
import shlex
import stat
import tarfile
import zipfile


STAMP = (2001, 2, 3, 4, 5, 6)
MTIME = calendar.timegm(STAMP)
MAX_CASES = 128
MAX_UPLOAD = 64 * 1024
CHUNK = 160
HOLE = 2 * 65536
SPARSE = b"a" * 512 + bytes(HOLE) + b"z" * 512
PATH_MAX = 4096
NAME_MAX = 240
DIR_NAME_MAX = 239
SCHEME_PATH = len("/scheme/file/")


def sparse_archive():
    info = tarfile.TarInfo("sparse")
    info.type = tarfile.GNUTYPE_SPARSE
    info.size = 1024
    info.mode = 0o640
    info.mtime = MTIME
    header = bytearray(info.tobuf(format=tarfile.GNU_FORMAT))
    for pos, value in [(386, 0), (398, 512), (410, HOLE + 512), (422, 512), (483, len(SPARSE))]:
        header[pos:pos + 12] = f"{value:011o}\0".encode()
    header[148:156] = b" " * 8
    header[148:156] = f"{sum(header):06o}\0 ".encode()
    return bytes(header) + SPARSE[:512] + SPARSE[-512:] + bytes(1024)


def archive_bytes(fmt, entries, style):
    output = io.BytesIO()
    if style == "sparse":
        return sparse_archive()
    if fmt == "zip":
        with zipfile.ZipFile(output, "w") as archive:
            for name, kind, value, mode in entries:
                info = zipfile.ZipInfo(name, STAMP)
                info.create_system = 3
                info.external_attr = (kind | mode) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, value)
    else:
        encoding = tarfile.GNU_FORMAT if style == "gnu" else tarfile.PAX_FORMAT
        headers = {"comment": "generated"} if style == "global" else None
        with tarfile.open(fileobj=output, mode="w", format=encoding, pax_headers=headers) as archive:
            for name, kind, value, mode in entries:
                info = tarfile.TarInfo(name)
                info.mode = mode
                info.mtime = MTIME
                if style == "pax":
                    info.pax_headers["mtime"] = f"{MTIME}.123456789"
                info.type = {stat.S_IFDIR: tarfile.DIRTYPE, stat.S_IFLNK: tarfile.SYMTYPE,
                             stat.S_IFREG: tarfile.REGTYPE, 0: tarfile.LNKTYPE}[kind]
                if kind in (stat.S_IFLNK, 0):
                    info.linkname = value
                if kind == stat.S_IFREG:
                    info.size = len(value.encode())
                archive.addfile(info, io.BytesIO(value.encode()))
    data = output.getvalue()
    if style == "global":
        header = bytearray(data[:512])
        header[:100] = b"/tmp/GlobalHead.1".ljust(100, b"\0")
        header[148:156] = b" " * 8
        header[148:156] = f"{sum(header):06o}\0 ".encode()
        data = bytes(header) + data[512:]
    if fmt == "tar.gz":
        return gzip.compress(data, mtime=0)
    if fmt == "tar.bz2":
        return bz2.compress(data)
    return data


def regular(name, value="payload", mode=0o640):
    return name, stat.S_IFREG, value, mode


def directory(name, mode=0o755):
    return name + "/", stat.S_IFDIR, "", mode


def link(name, value):
    return name, stat.S_IFLNK, value, 0o777


def long_path(root, target):
    parent = "/".join(["d" * DIR_NAME_MAX] * 16)
    cut = PATH_MAX - SCHEME_PATH - len(root) - len(parent) - 1
    if not 8 < cut < NAME_MAX:
        raise ValueError("case directory does not fit the path case")
    item = f"{parent}/{'a' * NAME_MAX}/guard"
    links = [link(f"{parent}/{'a' * size}", target) for size in range(cut - 4, cut + 5)]
    return links + [regular(item), regular(item)]


def make_cases(base, ramfs):
    early = regular("first")
    ordinary = [directory("tree"), directory("tree/empty"), regular("tree/read me"), regular("tree/.hidden", "ok", 0o751)]
    for tool, fmt in (("tar", "tar"), ("unzip", "zip"), ("files-zip", "zip"), ("files-tar", "tar")):
        zip_format = fmt == "zip"
        ok = "File 0 extracted" if tool == "unzip" else ""
        error = 2 if tool == "tar" else 1
        previous = "absent out/first" if zip_format else "regular out/first payload 640"
        absolute = f"{base}/cases/{tool}-absolute/absolute"
        command = {"tar": "tar -xf ../input", "unzip": "unzip ../input",
                   "files-zip": "extract-probe ../input .", "files-tar": "extract-probe ../input ."}[tool]

        def case(label, entries, check, status=0, message=None, setup=":", extension=fmt, override=None,
                 trim=0, style=""):
            data = archive_bytes(extension, entries, style)
            if trim:
                data = data[:trim]
            invoke = (override or command).replace("../input", "../input." + extension)
            return (tool + "-" + label, extension, data, setup, invoke, status, ok if message is None else message, check)

        def refusal(label, entries, message, check=":", setup=":"):
            return case(label, [early] + entries, previous + " && " + check, error, message, setup)

        yield refusal("parent", [regular("../above")], "../above", "absent out/above")
        yield refusal("absolute", [regular(absolute)], absolute, f"absent out/absolute && absent out{absolute}")
        yield refusal("middle", [regular("child/../above")], "child/../above", "absent out/child && absent out/above")
        alias = "absent out/alias" if zip_format else "same_link out/alias ../other"
        yield refusal("outside", [link("alias", "../other"), regular("alias/item")],
                      "alias" if zip_format else "alias/item", alias)
        yield refusal("existing", [regular("alias/item")], "alias/item",
                      "same_link out/alias ../other", "ln -s ../other out/alias")
        yield refusal("local-alias", [regular("alias/item")], "alias/item",
                      "absent out/tree/item && same_link out/alias tree", "mkdir out/tree && ln -s tree out/alias")
        yield refusal("scheme", [regular("folder/a:b")], "folder/a:b", "absent out/folder")
        inside = ("same_link out/tree/deeper/current ../info && regular out/tree/info payload 640 && "
                  '[[ $(cat out/tree/deeper/current) == payload ]]')
        if tool != "unzip":
            inside += f' && [[ $(stat -c %Y out/tree/deeper/current) == {MTIME} ]]'
        yield case("inside", [directory("tree"), regular("tree/info"), directory("tree/deeper"),
                              link("tree/deeper/current", "../info")], inside)
        yield case("special", [regular("program", "run", 0o7751), directory("folder", 0o3755)],
                   'regular out/program run 751 && [[ $(stat -c %a out/folder) == 755 ]]')
        tree = ('regular "out/tree/read me" payload 640 && regular out/tree/.hidden ok 751 && '
                '[[ -d out/tree/empty && $(stat -c %a out/tree) == 755 ]]')
        if tool != "unzip":
            tree += f' && [[ $(stat -c %Y "out/tree/read me") == {MTIME} ]]'
        yield case("ordinary", ordinary, tree)
        yield case("readonly", [directory("tree", 0o555), regular("tree/info")],
                   'regular out/tree/info payload 640 && [[ $(stat -c %a out/tree) == 555 ]]')
        yield case("replace", [regular("item")], "regular out/item payload 640", setup="printf old > out/item && chmod 640 out/item")
        yield case("replace-link", [regular("item")], "regular out/item payload 640", setup="ln -s ../other/guard out/item")
        yield case("replace-hard", [regular("item")], "regular out/item payload 640 && [[ ! out/item -ef other/guard ]]",
                   setup="ln other/guard out/item")
        if tool.startswith("files-"):
            yield case("new", ordinary, tree.replace("out/tree", "out/new/tree"), override="extract-probe ../input new")
        if zip_format:
            yield refusal("long", [link("alias", "a" * 4096)], "PATH_MAX", "absent out/alias")
            yield refusal("target-link", [link("alias", "existing/guard")], "alias",
                          "absent out/alias && same_link out/existing ../other", "ln -s ../other out/existing")
            yield case("chain", [regular("tree/item"), link("folder", "tree"), link("alias", "folder/item")],
                       'same_link out/alias folder/item && same_link out/folder tree && [[ $(cat out/alias) == payload ]]')
            yield refusal("chain-existing", [link("folder", "tree"), link("alias", "folder/old/guard")],
                          "alias", "absent out/alias && absent out/folder && same_link out/tree/old ../../other",
                          "mkdir out/tree && ln -s ../../other out/tree/old")
            yield refusal("absolute-link", [link("alias", absolute)], "alias", "absent out/alias")
            yield refusal("interior-parent", [link("alias", "sub/../info")], "alias", "absent out/alias")
            yield refusal("link-parent", [link("alias", "tree"), regular("alias/item")],
                          "alias/item", "absent out/alias && absent out/tree")
            if tool == "files-zip":
                yield case("backslash", [regular("tree\\info")], "regular out/tree/info payload 640")
                yield case("preflight", [early, regular("../above")], "absent out/new", error,
                           "../above", override="extract-probe ../input new")
        else:
            yield case("gzip", ordinary, tree, extension="tar.gz")
            yield case("hard", [regular("tree/info"), ("second", 0, "tree/info", 0o640)],
                       "regular out/tree/info payload 640 && [[ out/tree/info -ef out/second ]]")
            yield refusal("hard-out", [("second", 0, "../other/guard", 0o640)], "second", "absent out/second")
            yield refusal("hard-via-link", [("second", 0, "alias/guard", 0o640)],
                          "second", "absent out/second", "ln -s ../other out/alias")
            yield refusal("hard-leaf", [("second", 0, "alias", 0o640)], "second",
                          "absent out/second && same_link out/alias first", "ln -s first out/alias")
            yield refusal("dir-link", [directory("alias", 0o700), link("alias", "../other")],
                          "alias", "[[ -d out/alias && ! -L out/alias ]]")
            yield refusal("link-dir", [link("alias", "../other"), directory("alias", 0o700)],
                          "alias", "same_link out/alias ../other")
            yield case("external-text", [link("alias", "../other"), link("absolute-link", absolute)],
                       "same_link out/alias ../other && same_link out/absolute-link " + absolute)
            for style in ("gnu", "pax"):
                name = "long/" + style * 45
                yield case(style, [regular(name)], f"regular out/{name} payload 640 && "
                           f'[[ $(stat -c %Y out/{name}) == {MTIME} ]]', style=style)
            place = f"{base}/cases/{tool}-long-path"
            yield refusal("long-path", long_path(place + "/out", place + "/other"), "PATH_MAX")
            yield case("global", ordinary, tree, style="global")
            bits = 755 if tool == "tar" else 777
            yield case("open-dir", [directory("tree", 0o777), regular("tree/info")],
                       f"regular out/tree/info payload 640 && [[ $(stat -c %a out/tree) == {bits} ]]")
            digest = hashlib.sha256(SPARSE).hexdigest()
            yield case("sparse", [], f'[[ $(sha256sum out/sparse) == {digest}* && $(stat -c %a out/sparse) == 640 ]]',
                       style="sparse")
            if tool == "tar":
                yield case("strip", [regular("root/tree/info"), ("root/second", 0, "root/tree/info", 0o640)],
                           "regular out/tree/info payload 640 && [[ out/tree/info -ef out/second ]]",
                           override="tar -xf ../input --strip-components=1")
                yield case("strip-refuse", [regular("../above")], "absent out/above", error, "../above",
                           override="tar -xf ../input --strip-components=1")
                yield case("bz2", ordinary, tree, extension="tar.bz2", override="extract-probe --watch-tar ../input")
                yield case("short-bz2", [regular("item")], "absent out/item", error, "EOF reached",
                           extension="tar.bz2", override="extract-probe --watch-tar ../input", trim=14)
                yield case("trailer-bz2", [regular("item")], "regular out/item payload 640", error, "EOF reached",
                           extension="tar.bz2", override="extract-probe --watch-tar ../input", trim=-4)
        if ramfs:
            run = command.replace("../input", '"$base/cases/$label/input.' + fmt + '"')
            yield case("ramfs", [regular("item")], 'absent "$ram/item" && absent out/item', error,
                       "os error 13", 'rm -f "$ram/item" && where=$ram', override=run)


DRIVER = r'''set -euo pipefail
umask 022
export TZ=UTC
base=$PWD
mkdir cases
failed=0
absent() { [[ ! -e "$1" && ! -L "$1" ]]; }
same_link() { [[ -L "$1" && $(readlink "$1") == "$2" ]]; }
regular() { [[ -f "$1" && ! -L "$1" && $(cat "$1") == "$2" && $(stat -c %a "$1") == "$3" ]]; }
snapshot() { stat -c '%i %a %s %Y' other other/guard; }
begin_case() {
    label=$1
    cd "$base/cases"
    mkdir "$label"
    cd "$label"
    mkdir out other
    where=out
    printf guard > other/guard
    chmod 640 other/guard
    printf %s "$3" | base64 -d > "input.$2"
}
run_case() {
    before=$(snapshot)
    rc=0
    (cd "$where" && "$@") >message 2>&1 || rc=$?
    msg=$(<message)
}
verdict() {
    state=outside
    if absent above && absent absolute && absent other/item && regular other/guard guard 640 &&
        [[ "$before" == "$(snapshot)" ]]; then
        state=inside
        if verify_case; then
            state=ok
        fi
    fi
    if [[ "$state" == ok && "$rc" == "$1" && ( ( -z "$2" && -z "$msg" ) || ( -n "$2" && "$msg" == *"$2"* ) ) ]]; then
        printf 'PASS %s rc=%s\n' "$label" "$rc"
    else
        printf 'FAIL %s state=%s rc=%s expected=%s message=%.220s\n' "$label" "$state" "$rc" "$1" "$msg"
        failed=1
    fi
}
'''


def make_script(base, ramfs=False):
    lines = [DRIVER]
    labels = []
    cases = sorted(make_cases(base, ramfs), key=lambda entry: entry[0].endswith("-ramfs"))
    for label, fmt, data, setup, command, code, message, checks in cases:
        if label == "tar-ramfs":
            lines.extend(['ram=$(mktemp -d /scheme/logging/ferrion-archive.XXXXXXXX)',
                          """trap 'rm -f "$ram/item"; rmdir "$ram"' EXIT"""])
        if len(labels) >= MAX_CASES or label in labels:
            raise ValueError("duplicate or excess archive case")
        labels.append(label)
        encoded = base64.b64encode(data).decode()
        lines.extend([f"begin_case {label} {fmt} {encoded}", setup, f"run_case {command}",
                      f"verify_case() {{ {checks}; }}", f"verdict {code} {shlex.quote(message)}"])
    lines.append('exit "$failed"')
    return "\n".join(lines) + "\n", labels
