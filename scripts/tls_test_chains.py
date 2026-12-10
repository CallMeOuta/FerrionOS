#!/usr/bin/env python3
from dataclasses import dataclass
import os
from pathlib import Path
import subprocess
from typing import Sequence

REPO_ROOT = Path(__file__).resolve().parent.parent
ALLOWED_IN_REPO_DIR = REPO_ROOT / "build"
OPENSSL_TIMEOUT_S = 30
MAX_SAN_ENTRIES = 16
MAX_CHAIN_PEM_BYTES = 1024 * 1024
ALLOWED_CURVES = frozenset({"P-256", "P-384"})


@dataclass(frozen=True)
class CertKeyPair:
    cert: Path
    key: Path


@dataclass(frozen=True)
class EndpointChain:
    name: str
    leaf_cert: Path
    key: Path
    intermediates_cert: Path | None
    chain_cert: Path


@dataclass(frozen=True)
class TestChains:
    out_dir: Path
    p384_root: CertKeyPair
    p256_root: CertKeyPair
    p256_int: CertKeyPair
    p384_int: CertKeyPair
    roots_bundle: Path
    endpoints: dict[str, EndpointChain]


def _create_private_key_file(path: Path) -> None:
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    os.close(fd)
    os.chmod(path, 0o600)


def _run_openssl(args: Sequence[str], openssl_bin: str = "openssl") -> None:
    proc = subprocess.run(
        [openssl_bin, *args],
        capture_output=True,
        text=True,
        timeout=OPENSSL_TIMEOUT_S,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"openssl {' '.join(args[:2])} failed (rc={proc.returncode}): {proc.stderr.strip()}"
        )


def assert_safe_output_dir(out_dir: Path) -> None:
    resolved = out_dir.resolve()
    repo_root = REPO_ROOT.resolve()
    allowed_build = ALLOWED_IN_REPO_DIR.resolve()
    try:
        resolved.relative_to(repo_root)
    except ValueError:
        return
    try:
        resolved.relative_to(allowed_build)
    except ValueError as exc:
        raise ValueError(
            f"in-repo-dir-refused: refusing to write private keys inside repository tree: {out_dir}"
        ) from exc


def generate_ec_key(path: Path, curve: str, openssl_bin: str = "openssl") -> Path:
    assert_safe_output_dir(path.parent)
    if curve not in ALLOWED_CURVES:
        raise ValueError(f"unsupported curve: {curve}")
    _create_private_key_file(path)
    _run_openssl(
        [
            "genpkey",
            "-algorithm",
            "EC",
            "-pkeyopt",
            f"ec_paramgen_curve:{curve}",
            "-out",
            str(path),
        ],
        openssl_bin=openssl_bin,
    )
    os.chmod(path, 0o600)
    return path


def generate_root_ca(
    out_dir: Path,
    stem: str,
    curve: str,
    subject: str,
    *,
    days: int = 1,
    openssl_bin: str = "openssl",
) -> CertKeyPair:
    if days < 1 or days > 3650:
        raise ValueError(f"invalid validity days: {days}")
    key = generate_ec_key(out_dir / f"{stem}.key", curve, openssl_bin=openssl_bin)
    cert = out_dir / f"{stem}.pem"
    _run_openssl(
        [
            "req",
            "-x509",
            "-new",
            "-key",
            str(key),
            "-sha384" if curve == "P-384" else "-sha256",
            "-days",
            str(days),
            "-subj",
            subject,
            "-addext",
            "basicConstraints=critical,CA:TRUE",
            "-addext",
            "keyUsage=critical,keyCertSign,cRLSign",
            "-addext",
            "subjectKeyIdentifier=hash",
            "-addext",
            "authorityKeyIdentifier=keyid:always",
            "-out",
            str(cert),
        ],
        openssl_bin=openssl_bin,
    )
    return CertKeyPair(cert=cert, key=key)


def generate_intermediate_ca(
    out_dir: Path,
    stem: str,
    curve: str,
    subject: str,
    issuer: CertKeyPair,
    *,
    days: int = 1,
    openssl_bin: str = "openssl",
) -> CertKeyPair:
    if days < 1 or days > 3650:
        raise ValueError(f"invalid validity days: {days}")
    key = generate_ec_key(out_dir / f"{stem}.key", curve, openssl_bin=openssl_bin)
    csr = out_dir / f"{stem}.csr"
    ext = out_dir / f"{stem}.ext"
    cert = out_dir / f"{stem}.pem"
    _run_openssl(
        ["req", "-new", "-key", str(key), "-subj", subject, "-out", str(csr)],
        openssl_bin=openssl_bin,
    )
    ext.write_text(
        "basicConstraints=critical,CA:TRUE,pathlen:0\n"
        "keyUsage=critical,keyCertSign,cRLSign\n"
        "subjectKeyIdentifier=hash\n"
        "authorityKeyIdentifier=keyid:always\n",
        encoding="utf-8",
    )
    _run_openssl(
        [
            "x509",
            "-req",
            "-in",
            str(csr),
            "-CA",
            str(issuer.cert),
            "-CAkey",
            str(issuer.key),
            "-CAcreateserial",
            "-days",
            str(days),
            "-extfile",
            str(ext),
            "-out",
            str(cert),
        ],
        openssl_bin=openssl_bin,
    )
    return CertKeyPair(cert=cert, key=key)


def format_san(dns_names: Sequence[str], ip_addrs: Sequence[str]) -> str:
    entries: list[str] = []
    for name in dns_names:
        entries.append(f"DNS:{name}")
    for addr in ip_addrs:
        entries.append(f"IP:{addr}")
    if not entries:
        raise ValueError("at least one DNS or IP SAN is required")
    if len(entries) > MAX_SAN_ENTRIES:
        raise ValueError(f"too many SAN entries: {len(entries)} > {MAX_SAN_ENTRIES}")
    return ",".join(entries)


def generate_leaf_cert(
    out_dir: Path,
    stem: str,
    curve: str,
    cn: str,
    issuer: CertKeyPair,
    *,
    dns_names: Sequence[str] = (),
    ip_addrs: Sequence[str] = (),
    extended_key_usage: str = "serverAuth",
    days: int = 1,
    openssl_bin: str = "openssl",
) -> CertKeyPair:
    if days < 1 or days > 3650:
        raise ValueError(f"invalid validity days: {days}")
    san = format_san(dns_names, ip_addrs)
    key = generate_ec_key(out_dir / f"{stem}.key", curve, openssl_bin=openssl_bin)
    csr = out_dir / f"{stem}.csr"
    ext = out_dir / f"{stem}.ext"
    cert = out_dir / f"{stem}.pem"
    _run_openssl(
        ["req", "-new", "-key", str(key), "-subj", f"/CN={cn}", "-out", str(csr)],
        openssl_bin=openssl_bin,
    )
    ext_lines = [
        "basicConstraints=critical,CA:FALSE",
        "keyUsage=critical,digitalSignature",
        f"extendedKeyUsage={extended_key_usage}",
        "subjectKeyIdentifier=hash",
        "authorityKeyIdentifier=keyid:always",
        f"subjectAltName={san}",
    ]
    ext.write_text("\n".join(ext_lines) + "\n", encoding="utf-8")
    _run_openssl(
        [
            "x509",
            "-req",
            "-in",
            str(csr),
            "-CA",
            str(issuer.cert),
            "-CAkey",
            str(issuer.key),
            "-CAcreateserial",
            "-days",
            str(days),
            "-extfile",
            str(ext),
            "-out",
            str(cert),
        ],
        openssl_bin=openssl_bin,
    )
    return CertKeyPair(cert=cert, key=key)


def write_pem_bundle(dest: Path, sources: Sequence[Path]) -> Path:
    parts: list[str] = []
    total_bytes = 0
    for src in sources:
        data = src.read_text(encoding="utf-8")
        total_bytes += len(data.encode("utf-8"))
        if total_bytes > MAX_CHAIN_PEM_BYTES:
            raise ValueError(f"PEM bundle exceeds {MAX_CHAIN_PEM_BYTES} bytes")
        parts.append(data.rstrip("\n") + "\n")
    dest.write_text("".join(parts), encoding="utf-8")
    return dest


def generate_test_chains(
    out_dir: Path,
    *,
    cn: str = "fixture.test",
    dns_names: Sequence[str] = ("fixture.test",),
    ip_addrs: Sequence[str] = ("127.0.0.1",),
    days: int = 1,
    openssl_bin: str = "openssl",
) -> TestChains:
    assert_safe_output_dir(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    p384_root = generate_root_ca(
        out_dir,
        "root-p384",
        "P-384",
        "/O=FerrionOS Test/CN=FerrionOS Test Root P-384",
        days=days,
        openssl_bin=openssl_bin,
    )
    p256_root = generate_root_ca(
        out_dir,
        "root-p256",
        "P-256",
        "/O=FerrionOS Test/CN=FerrionOS Test Root P-256",
        days=days,
        openssl_bin=openssl_bin,
    )
    p256_int = generate_intermediate_ca(
        out_dir,
        "int-p256",
        "P-256",
        "/O=FerrionOS Test/CN=FerrionOS Test Int P-256",
        p384_root,
        days=days,
        openssl_bin=openssl_bin,
    )
    p384_int = generate_intermediate_ca(
        out_dir,
        "int-p384",
        "P-384",
        "/O=FerrionOS Test/CN=FerrionOS Test Int P-384",
        p384_root,
        days=days,
        openssl_bin=openssl_bin,
    )
    roots_bundle = write_pem_bundle(
        out_dir / "roots.pem",
        [p384_root.cert, p256_root.cert],
    )

    specs = (
        ("ca256-int", "P-384", p256_int, [p256_int.cert]),
        ("ca256-root", "P-384", p256_root, []),
        ("leaf256", "P-256", p384_int, [p384_int.cert]),
        ("p384-clean", "P-384", p384_int, [p384_int.cert]),
    )
    endpoints: dict[str, EndpointChain] = {}
    for name, leaf_curve, issuer, intermediates in specs:
        leaf = generate_leaf_cert(
            out_dir,
            f"leaf-{name}",
            leaf_curve,
            cn,
            issuer,
            dns_names=dns_names,
            ip_addrs=ip_addrs,
            days=days,
            openssl_bin=openssl_bin,
        )
        intermediates_cert: Path | None = None
        if intermediates:
            intermediates_cert = write_pem_bundle(
                out_dir / f"intermediates-{name}.pem",
                intermediates,
            )
        chain_cert = write_pem_bundle(
            out_dir / f"chain-{name}.pem",
            [leaf.cert, *intermediates],
        )
        endpoints[name] = EndpointChain(
            name=name,
            leaf_cert=leaf.cert,
            key=leaf.key,
            intermediates_cert=intermediates_cert,
            chain_cert=chain_cert,
        )

    return TestChains(
        out_dir=out_dir,
        p384_root=p384_root,
        p256_root=p256_root,
        p256_int=p256_int,
        p384_int=p384_int,
        roots_bundle=roots_bundle,
        endpoints=endpoints,
    )
