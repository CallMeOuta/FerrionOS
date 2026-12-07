
boot_die() {
    echo "$BOOT_PROG: $*" >&2
    exit "${BOOT_EXIT:-1}"
}

boot_need() {
    command -v "$1" >/dev/null || BOOT_EXIT=2 boot_die "$1 is missing; install $2"
}

boot_default_dev_keys() {
    printf '%s\n' "${FERRION_DEV_KEYS:-${XDG_DATA_HOME:-$HOME/.local/share}/ferrionos/dev-keys}"
}

boot_resolve_path() {
    python3 -c 'import os, sys; print(os.path.realpath(os.path.abspath(sys.argv[1])))' "$1"
}

boot_refuse_container_key_files() {
    if [ -f /run/.containerenv ]; then
        BOOT_EXIT=2 boot_die "refusing to create or read private signing key files inside a container (/run/.containerenv present); run on the host with FSTOOLS_IN_PODMAN=0"
    fi
}

boot_refuse_in_checkout() {
    local target="$1"
    local resolved
    resolved="$(boot_resolve_path "$target")"
    python3 - "$resolved" "$PWD" <<'EOF' || BOOT_EXIT=2 boot_die "refusing key directory inside checkout: $resolved; set FERRION_DEV_KEYS outside the checkout (default: \$XDG_DATA_HOME/ferrionos/dev-keys or ~/.local/share/ferrionos/dev-keys)"
import os
import subprocess
import sys

resolved = os.path.realpath(os.path.abspath(sys.argv[1]))
cwd = os.path.realpath(os.path.abspath(sys.argv[2]))
roots = set()
for base in (cwd, os.path.dirname(resolved)):
    cur = base
    for _ in range(64):
        if os.path.exists(os.path.join(cur, ".git")) and os.path.isfile(os.path.join(cur, "mk", "config.mk")):
            roots.add(os.path.realpath(cur))
            break
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent
for args in (["git", "rev-parse", "--show-toplevel"], ["git", "rev-parse", "--git-common-dir"]):
    try:
        top = subprocess.run(args, cwd=cwd, capture_output=True, text=True, check=False)
        if top.returncode == 0 and top.stdout.strip():
            p = os.path.realpath(os.path.join(cwd, top.stdout.strip()))
            if os.path.basename(p) == ".git":
                p = os.path.dirname(p)
            if os.path.isfile(os.path.join(p, "mk", "config.mk")):
                roots.add(p)
    except OSError:
        pass
for root in list(roots):
    roots.add(os.path.realpath(os.path.join(root, "build", "podman")))
for root in roots:
    if resolved == root or resolved.startswith(root + os.sep):
        sys.exit(1)
EOF
}

boot_ensure_key_dir_0700() {
    local dir="$1"
    if [ ! -d "$dir" ]; then
        local parent
        parent="$(dirname "$dir")"
        if [ ! -d "$parent" ]; then
            install -d -m 0700 "$parent"
        fi
        install -d -m 0700 "$dir"
    fi
    local mode
    mode="$(stat -c '%a' "$dir")"
    if [ "$mode" != "700" ]; then
        BOOT_EXIT=2 boot_die "key directory $dir has mode $mode, expected 0700; run: chmod 0700 \"$dir\""
    fi
}

boot_check_key_file_0600() {
    local file="$1"
    if [ -f "$file" ]; then
        local mode
        mode="$(stat -c '%a' "$file")"
        if [ "$mode" != "600" ]; then
            BOOT_EXIT=2 boot_die "private key $file has mode $mode, expected 0600; run: chmod 0600 \"$file\""
        fi
    fi
}

if command -v fusermount3 >/dev/null; then
    BOOT_FUMOUNT="fusermount3 -u"
else
    BOOT_FUMOUNT="fusermount -u"
fi

BOOT_MOUNT_TRIES=100
BOOT_UNMOUNT_TRIES=20
BOOT_MOUNT_STATE=none
BOOT_MOUNT_DIR=
BOOT_MOUNT_PID=

boot_assert_mount_state() {
    case "$BOOT_MOUNT_STATE" in
        none|mounting|mounted) ;;
        *) boot_die "assertion failed: invalid BOOT_MOUNT_STATE '$BOOT_MOUNT_STATE'" ;;
    esac
}

boot_is_mounted() {
    local dir="$1"
    [ -d "$dir" ] || return 1
    if command -v mountpoint >/dev/null 2>&1; then
        mountpoint -q "$dir"
        return $?
    fi
    local real
    real="$(cd "$dir" && pwd -P)"
    mount | grep -Fq " on ${real} "
}

boot_mount() {
    local redoxfs="$1" image="$2" dir="$3"
    boot_assert_mount_state
    [ "$BOOT_MOUNT_STATE" = none ] || boot_die "assertion failed: boot_mount called in state '$BOOT_MOUNT_STATE'"
    [ -x "$redoxfs" ] || BOOT_EXIT=2 boot_die "$redoxfs is not executable"
    mkdir -p "$dir"
    BOOT_MOUNT_DIR="$dir"
    BOOT_MOUNT_STATE=mounting
    local -a key_args=()
    if [ -n "${REDOXFS_KEY_FILE:-}" ]; then
        key_args=(--key-file "$REDOXFS_KEY_FILE")
    fi
    "$redoxfs" --flush-on-unmount "${key_args[@]}" "$image" "$dir" >"$dir.log" 2>&1 &
    BOOT_MOUNT_PID="$!"
    local step
    for ((step = 0; step < BOOT_MOUNT_TRIES; step++)); do
        if boot_is_mounted "$dir" && [ -f "$dir/usr/lib/boot/kernel" ]; then
            BOOT_MOUNT_STATE=mounted
            return 0
        fi
        sleep 0.1
    done
    cat "$dir.log" >&2
    boot_die "could not mount $image"
}

boot_unmount() {
    local dir="${1:-$BOOT_MOUNT_DIR}" step
    boot_assert_mount_state
    if [ -n "$dir" ] && boot_is_mounted "$dir"; then
        sync
        for ((step = 0; step < BOOT_UNMOUNT_TRIES; step++)); do
            $BOOT_FUMOUNT "$dir" 2>/dev/null || true
            if ! boot_is_mounted "$dir"; then
                break
            fi
            sleep 0.1
        done
        if boot_is_mounted "$dir"; then
            echo "$BOOT_PROG: could not unmount $dir after $BOOT_UNMOUNT_TRIES attempts" >&2
            return 1
        fi
    fi
    if [ -n "$dir" ] && [ -d "$dir" ]; then
        rmdir "$dir" 2>/dev/null || true
    fi
    BOOT_MOUNT_STATE=none
    BOOT_MOUNT_PID=
    return 0
}

boot_cleanup() {
    boot_assert_mount_state
    [ -n "${BOOT_WORK:-}" ] || return 0
    rm -f "$BOOT_WORK/redoxfs.key"
    local mnt="${BOOT_MOUNT_DIR:-$BOOT_WORK/mnt}"
    if ! boot_is_mounted "$mnt" && [ "$BOOT_MOUNT_STATE" = mounting ] && [ -n "$BOOT_MOUNT_PID" ]; then
        kill "$BOOT_MOUNT_PID" 2>/dev/null || true
        wait "$BOOT_MOUNT_PID" 2>/dev/null || true
    fi
    if boot_is_mounted "$mnt"; then
        if ! boot_unmount "$mnt"; then
            echo "$BOOT_PROG: refusing to remove $BOOT_WORK while $mnt is still mounted" >&2
            return 1
        fi
    elif [ -d "$mnt" ]; then
        rmdir "$mnt" 2>/dev/null || true
    fi
    BOOT_MOUNT_STATE=none
    BOOT_MOUNT_PID=
    rm -rf --one-file-system "$BOOT_WORK"
}

boot_esp_range() {
    python3 - "$1" "$BOOT_PROG" <<'EOF'
import struct, sys, uuid
ESP = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
image, prog = sys.argv[1:]
with open(image, "rb") as f:
    header = f.read(1024)[512:]
    if header[:8] != b"EFI PART":
        sys.exit(f"{prog}: no GPT in {image}")
    lba, count, size = struct.unpack_from("<QII", header, 72)
    f.seek(lba * 512)
    table = f.read(count * size)
for i in range(count):
    entry = table[i * size:(i + 1) * size]
    if uuid.UUID(bytes_le=entry[:16]) == ESP:
        first, last = struct.unpack_from("<QQ", entry, 32)
        print(first * 512, (last - first + 1) * 512)
        break
else:
    sys.exit(f"{prog}: no EFI system partition in {image}")
EOF
}

boot_esp_loader() {
    local found
    found="$(mdir -b -i "$1@@$2" ::/EFI/BOOT 2>/dev/null | grep -i -E '/BOOT[A-Z0-9]+\.EFI$' || true)"
    [ -n "$found" ] && [ "$(echo "$found" | wc -l)" -eq 1 ] \
        || boot_die "expected one EFI/BOOT/BOOT<arch>.EFI in the EFI system partition of $1"
    echo "$found"
}

boot_is_uri() {
    case "$1" in
        pkcs11:*) return 0 ;;
        *) return 1 ;;
    esac
}

boot_pkcs11_conf() {
    local modules provider conf="$BOOT_WORK/openssl-pkcs11.cnf"
    modules="${OPENSSL_MODULES:-$(openssl version -m | sed -e 's/^MODULESDIR: "//' -e 's/"$//')}"
    provider="$modules/pkcs11.so"
    [ -f "$provider" ] || BOOT_EXIT=2 boot_die "the OpenSSL pkcs11 provider is not at $provider; install pkcs11-provider, or set OPENSSL_MODULES to its directory"
    cat > "$conf" <<EOF
openssl_conf = openssl_init
[openssl_init]
providers = provider_sect
[provider_sect]
default = default_sect
pkcs11 = pkcs11_sect
[default_sect]
activate = 1
[pkcs11_sect]
module = $provider
pkcs11-module-block-operations = digest
pkcs11-module-quirks = no-deinit
activate = 1
EOF
    echo "$conf"
}

boot_with_key() {
    local key="$1"
    shift
    if boot_is_uri "$key"; then
        OPENSSL_CONF="$(boot_pkcs11_conf)" "$@"
    else
        "$@"
    fi
}

boot_sign_manifest() {
    boot_with_key "$1" openssl pkeyutl -sign -rawin -inkey "$1" -in "$2" -out "$3"
}

boot_public_pem() {
    boot_with_key "$1" openssl pkey -in "$1" -pubout -out "$2"
}

sb_find_signer() {
    if command -v sbsign >/dev/null; then
        SB_SIGNER=sbsign
    elif command -v osslsigncode >/dev/null; then
        SB_SIGNER=osslsigncode
    else
        BOOT_EXIT=2 boot_die "no signer; install sbsigntools (Arch, Fedora; sbsigntool on Debian and Ubuntu) or osslsigncode"
    fi
}

sb_make_cert() {
    local dir="$1" name="$2" subject="$3" key="${4:-}"
    [ -f "$dir/$name.crt" ] && return 0
    if [ -n "$key" ]; then
        boot_with_key "$key" openssl req -new -x509 -sha256 -days 3650 -key "$key" \
            -subj "$subject" -out "$dir/$name.crt"
    else
        (umask 077 && openssl req -quiet -new -x509 -newkey rsa:2048 -sha256 -days 3650 -nodes \
            -subj "$subject" -keyout "$dir/$name.key" -out "$dir/$name.crt" 2>"$dir/$name.log") \
            || { cat "$dir/$name.log" >&2; rm -f "$dir/$name.log"; boot_die "could not make $name"; }
        rm -f "$dir/$name.log"
    fi
}

sb_sign_efi() {
    local key="$1" cert="$2" in="$3" out="$4"
    if [ "$SB_SIGNER" = sbsign ]; then
        boot_with_key "$key" sbsign --key "$key" --cert "$cert" --output "$out" "$in" 2>"$out.log" \
            || { cat "$out.log" >&2; rm -f "$out.log"; boot_die "sbsign could not sign $in with $key"; }
        rm -f "$out.log"
    else
        boot_is_uri "$key" && BOOT_EXIT=2 boot_die "signing with a token key needs sbsign (sbsigntools)"
        osslsigncode sign -certs "$cert" -key "$key" -h sha256 -in "$in" -out "$out" >/dev/null
    fi
}

sb_is_signed() {
    python3 - "$1" <<'EOF'
import struct, sys
data = open(sys.argv[1], "rb").read()
pe = struct.unpack_from("<I", data, 0x3c)[0]
optional = pe + 24
# PE32+ (0x20b) keeps its data directories 16 bytes further on than PE32 (0x10b).
directories = optional + (112 if struct.unpack_from("<H", data, optional)[0] == 0x20b else 96)
size = struct.unpack_from("<I", data, directories + 4 * 8 + 4)[0]
sys.exit(0 if size else 1)
EOF
}

sb_verify_efi() {
    if [ "$SB_SIGNER" = sbsign ]; then
        sbverify --cert "$1" "$2" >/dev/null
    else
        osslsigncode verify -CAfile "$1" -in "$2" >/dev/null
    fi
}
