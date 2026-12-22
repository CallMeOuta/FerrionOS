#!/usr/bin/env python3
# Lists every line of a tracked file (`git ls-files`) that contains the upstream project's
# name, case-insensitive, and classifies it by the exceptions in AGENTS.md "Naming":
#   legal        the LICENSE copyright line, license headers in code and patches, Cargo.toml authors
#   upstream     files applied byte-exact from upstream: *.patch and anything under a recipe's source/
#   identifier   every occurrence on the line is an identifier or a string other software matches
#   readme-fork  the one README.md sentence saying FerrionOS began as a fork
#   fail         anything else: text that should say "upstream" or "FerrionOS" instead
# Prints one JSON object per line with --json, a summary otherwise. Exits 1 when a `fail`
# line is missing from scripts/naming-check.baseline.jsonl. Run from the repository root.
# Python standard library only.

import json
import re
import subprocess
import sys
from collections import Counter
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from staged_files import staged_files

ROOT = Path(__file__).resolve().parent.parent
BASELINE = "scripts/naming-check.baseline.jsonl"
CLASSES = ("legal", "upstream", "identifier", "readme-fork", "fail")
USAGE = f"""Lists the lines of tracked files that name the upstream project, classified by AGENTS.md "Naming".

Usage: {sys.argv[0]} [--json] [--staged] [--root <repository>]
  --json    one JSON object per line: path, line, class, text
  --staged  only the files the next commit adds or changes, as they are staged
  --root    check another repository (ferrion-hardware) against its own baseline
Exit code 1 when a `fail` line is absent from the repository's {BASELINE}."""

NAME = re.compile(r"redox", re.IGNORECASE)

SKIP_PATHS = {"scripts/naming-check.py", "scripts/naming-check.baseline.jsonl"}


UPSTREAM_PATHS = [
    r"\.patch$",
    r"(^|/)recipes/.*/source/",
    r"^bin/config\.sub$",
]

LEGAL_LINES = [
    (r"^LICENSE$", r"(?i)copyright"),
    (r"", r"(?i)\b(copyright|spdx-license-identifier)\b|\(c\)\s*\d{4}"),
    (r"(^|/)Cargo\.toml$", r"^\s*authors\s*="),
]

README_FORK = [
    (r"^(README\.md|book/src/introduction\.md)$", r"(?i)\bfork\b.*\bnot affiliated\b|\bnot affiliated\b.*\bfork\b"),
]

IDENTIFIERS = [
    r"[\w$(){}.-]*-unknown-redox\b",
    r"\|redox>",
    r"\b\w+_unknown_redox\b",
    r"https?://[\w.-]*redox-os\.org[^\s\"'`)>\]]*",
    r"\b[\w.-]*redox-os\.org[^\s\"'`)>\]]*",
    r"https?://github\.com/redox-os/[^\s\"'`)>\]]*",
    r"\bredox-os/[\w.-]+",
    r"\bdocker\.io/redoxos/[\w$().-]*",
    r"\b[\w-]*redox[\w-]*\.(rs|toml|patch|sh|mk|py|md|img|iso|ion|ipxe|cmake|c|h|json|lock|zst)\b",
    r"[\w-]*redox-live\.iso",
    r"[\w.-]*Redox[\w.-]*\.patch\b",
    r"\b\w*redox_[\w$(@)]*",
    r"\b\w+_redox\b",
    r"\bredox-[a-z0-9][\w-]*",
    r"\b[a-z0-9][a-z0-9-]*-redox\b",
    r"\b(lib|is_os_)redox\w*\b",
    r"\bredox(fs|er|rt|os|0)[\w-]*",
    r"\b\w*_redoxer\w*",
    r"\bRedox(FS|er)\b",
    r"--[\w-]*redox[\w-]*",
    r"[\w./$()-]*/redox\b[\w./-]*",
    r"\bredox/[\w./-]*",
    r"\b[A-Z0-9_]*REDOX[A-Z0-9_]*\b",
    r"__redox__",
    r"\btarget_os\s*=\s*\\?\"redox\\?\"",
    r"\bshare=redox\b",
    r"\bfilter redox redox:ro\b",
    r"\bredox(=|:ro\b)",
    r"\bRedox[A-Z]\w*",
    r"\bredox\(\)",
    r"^\s*redox \"\$",
    r"\bcd redox\b",
    r"-C src redox\b",
    r"\*-redox\*",
    r"ID_LIKE=\"?redox[\w-]*\"?",
    r"[\"'][Rr]edox[\"']",
    r"\b[\w-]+=[Rr]edox\b(:\$\w+)?",
    r"\bredox\)",
    r",Redox\)",
    r"`[^`]*[Rr]edox[^`]*`",
]


UPSTREAM_RE = [re.compile(p) for p in UPSTREAM_PATHS]
LEGAL_RE = [(re.compile(p), re.compile(l)) for p, l in LEGAL_LINES]
README_RE = [(re.compile(p), re.compile(l)) for p, l in README_FORK]
IDENT_RE = [re.compile(p) for p in IDENTIFIERS]


def all_identifiers(text):
    covered = [False] * len(text)
    for rx in IDENT_RE:
        for m in rx.finditer(text):
            for i in range(m.start(), m.end()):
                covered[i] = True
    return all(all(covered[m.start():m.end()]) for m in NAME.finditer(text))


def classify(path, text):
    if any(rx.search(path) for rx in UPSTREAM_RE):
        return "upstream"
    if any(p.search(path) and l.search(text) for p, l in LEGAL_RE):
        return "legal"
    if any(p.search(path) and l.search(text) for p, l in README_RE):
        return "readme-fork"
    if all_identifiers(text):
        return "identifier"
    return "fail"


def tracked_files(root):
    files = subprocess.run(["git", "ls-files", "-z"], cwd=root, check=True,
                           capture_output=True).stdout.decode().split("\0")
    for path in sorted(f for f in files if f):
        try:
            yield path, (root / path).read_bytes()
        except (IsADirectoryError, FileNotFoundError):
            continue


def scan(files):
    out = []
    for path, data in files:
        if path in SKIP_PATHS:
            continue
        if b"\0" in data or not NAME.search(data.decode("utf-8", "replace")):
            continue
        for num, text in enumerate(data.decode("utf-8", "replace").splitlines(), 1):
            if NAME.search(text):
                out.append({"path": path, "line": num, "class": classify(path, text),
                            "text": text.strip()})
    return out


def main(argv):
    as_json = staged = False
    root = ROOT
    args = iter(argv)
    for arg in args:
        if arg == "--json":
            as_json = True
        elif arg == "--staged":
            staged = True
        elif arg == "--root" and (value := next(args, None)):
            root = Path(value).resolve()
        else:
            print(USAGE, file=sys.stderr)
            return 0 if arg in ("-h", "--help") else 2
    results = scan(staged_files(root) if staged else tracked_files(root))

    known = set()
    baseline = root / BASELINE
    if baseline.exists():
        for raw in baseline.read_text().splitlines():
            if raw.strip():
                b = json.loads(raw)
                if b["class"] == "fail":
                    known.add((b["path"], b["text"]))
    new = [r for r in results if r["class"] == "fail" and (r["path"], r["text"]) not in known]

    if as_json:
        for r in results:
            print(json.dumps(r, ensure_ascii=False))
    else:
        counts = Counter(r["class"] for r in results)
        print(", ".join(f"{c} {counts[c]}" for c in CLASSES))
        for r in new:
            print(f"NEW FAIL {r['path']}:{r['line']}: {r['text']}")
        if new:
            print('Write "upstream" for the project FerrionOS forked, or "FerrionOS" for this one. '
                  'FerrionOS\'s AGENTS.md, Naming, lists the exceptions.')
        else:
            print("No fail outside the baseline. Details: --json")
    return 1 if new else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
