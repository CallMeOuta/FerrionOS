import subprocess


def staged_files(root):
    """(path, bytes) of each regular file the next commit adds or changes, as staged, not as on disk."""
    raw = subprocess.run(["git", "-C", str(root), "diff", "--cached", "--raw", "--no-abbrev", "--no-renames", "-z",
                          "--diff-filter=ACMT"], check=True, capture_output=True).stdout.decode()
    fields = raw.split("\0")
    entries = [(path, meta.split(" ")) for meta, path in zip(fields[::2], fields[1::2])]
    blobs = [(path, meta[3]) for path, meta in entries if meta[1].startswith("100")]
    if not blobs:
        return []
    out = subprocess.run(["git", "-C", str(root), "cat-file", "--batch"], check=True, capture_output=True,
                         input="".join(f"{blob}\n" for _, blob in blobs).encode()).stdout
    files, at = [], 0
    for path, _ in blobs:
        end = out.index(b"\n", at)
        size = int(out[at:end].split(b" ")[2])
        files.append((path, out[end + 1:end + 1 + size]))
        at = end + size + 2
    return files
