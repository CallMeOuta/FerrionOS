#!/usr/bin/env python3
import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
import tomllib
from typing import Any, Sequence

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from tls_test_chains import (
    CertKeyPair,
    generate_ec_key,
    generate_leaf_cert,
    generate_test_chains,
    write_pem_bundle,
)

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_ENDPOINTS_FILE = REPO_ROOT / "scripts" / "tls-endpoints.toml"
DEFAULT_CA_BUNDLE = (
    REPO_ROOT
    / "recipes"
    / "data"
    / "ca-certificates"
    / "target"
    / "x86_64-unknown-redox"
    / "stage"
    / "etc"
    / "ssl"
    / "certs"
    / "ca-certificates.crt"
)
CA_COOK_CMD = "CI=1 COOKBOOK_LOGS=true make r.ca-certificates"

MIN_OPENSSL_VERSION = (3, 5, 0)
HYBRID_GROUP = "X25519MLKEM768"
MAX_HOSTS = 32
MAX_HOSTNAME_LEN = 253
MAX_CHAIN_CERTS = 16
MAX_BUNDLE_CERTS = 1024
MAX_PROBE_OUTPUT_BYTES = 2 * 1024 * 1024
PROBE_TIMEOUT_S = 15
SERVER_READY_MAX_ITERS = 100
SERVER_READY_SLEEP_S = 0.05
SERVER_CONNECT_TIMEOUT_S = 0.2
SERVER_STOP_TIMEOUT_S = 3

RE_HOSTNAME = re.compile(
    r"^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?"
    r"(?:\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)+$"
)

RE_OPENSSL_VER = re.compile(r"^OpenSSL\s+(\d+)\.(\d+)\.(\d+)")
RE_PEM_CERT = re.compile(
    r"-----BEGIN CERTIFICATE-----\r?\n.*?\r?\n-----END CERTIFICATE-----",
    re.DOTALL,
)
RE_STOREUTL_HEADER = re.compile(r"^(\d+): Certificate$", re.MULTILINE)
RE_STOREUTL_TOTAL = re.compile(r"^Total found:\s*(\d+)\s*$", re.MULTILINE)
RE_SUBJECT = re.compile(r"^\s+Subject:\s*(.+)$", re.MULTILINE)
RE_ISSUER = re.compile(r"^\s+Issuer:\s*(.+)$", re.MULTILINE)
RE_PUBKEY_ALG = re.compile(r"^\s+Public Key Algorithm:\s*(\S+)\s*$", re.MULTILINE)
RE_RSA_BITS = re.compile(r"^\s+Public-Key:\s*\((\d+)\s+bit\)", re.MULTILINE)
RE_ASN1_OID = re.compile(r"^\s+ASN1 OID:\s*(\S+)\s*$", re.MULTILINE)
RE_NIST_CURVE = re.compile(r"^\s+NIST CURVE:\s*(\S+)\s*$", re.MULTILINE)
RE_BASIC_CA = re.compile(
    r"X509v3 Basic Constraints:[^\n]*\n\s+([^\n]+)",
)
RE_SKI = re.compile(
    r"X509v3 Subject Key Identifier:[^\n]*\n\s+([0-9A-Fa-f:]+)",
)
RE_AKI = re.compile(
    r"X509v3 Authority Key Identifier:[^\n]*\n\s+(?:keyid:)?([0-9A-Fa-f:]+)",
)
RE_CONNECTED = re.compile(r"^CONNECTED\(", re.MULTILINE)
RE_NEW_CIPHER = re.compile(r"^New,\s*(\S+),\s*Cipher is\s*(\S+)\s*$", re.MULTILINE)
RE_PROTOCOL = re.compile(r"^\s*Protocol\s*:\s*(\S+)\s*$", re.MULTILINE)
RE_TLS13_GROUP = re.compile(r"^Negotiated TLS1\.3 group:\s*(\S+)\s*$", re.MULTILINE)
RE_TLS13_GROUP_NID0 = re.compile(r"^Negotiated TLS1\.3 group NID:\s*0\s*$", re.MULTILINE)
RE_VERIFY_RC = re.compile(r"^\s*Verify return code:\s*(\d+)\s*\((.+)\)\s*$", re.MULTILINE)
RE_VERIFY_CHAIN_LINE = re.compile(
    r"^depth=(\d+):\s*(.+?)(\s+\(untrusted\))?\s*$",
    re.MULTILINE,
)

HYBRID_REJECT_MARKERS = (
    "New, (NONE), Cipher is (NONE)",
    "no peer certificate available",
    "tls alert",
    "handshake failure",
    "no suitable key share",
    "illegal parameter",
    "protocol version",
    "unexpected eof",
    "SSL alert number",
    "SSL routines:",
)

CURVE_NAMES = {
    "prime256v1": "EC P-256",
    "P-256": "EC P-256",
    "secp256r1": "EC P-256",
    "secp384r1": "EC P-384",
    "P-384": "EC P-384",
    "secp521r1": "EC P-521",
    "P-521": "EC P-521",
}


class ParseError(RuntimeError):
    pass


@dataclass(frozen=True)
class CertInfo:
    subject: str
    issuer: str
    ski: str | None
    aki: str | None
    is_ca: bool
    key_type: str
    is_p256: bool


@dataclass(frozen=True)
class ChainCertRecord:
    depth: int
    source: str
    subject: str
    key_type: str
    is_ca: bool
    is_p256: bool


@dataclass(frozen=True)
class HostResult:
    group: str
    host: str
    sni: str
    port: int
    tls_version: str | None
    hybrid_group: str | None
    hybrid_ok: bool
    verify_ok: bool
    verify_detail: str
    p256_ca_sources: list[str]
    failures: list[str]
    passed: bool
    served_chain: list[ChainCertRecord]
    verified_chain: list[ChainCertRecord]


def check_openssl_version(openssl_bin: str) -> str:
    proc = subprocess.run(
        [openssl_bin, "version"],
        capture_output=True,
        text=True,
        timeout=PROBE_TIMEOUT_S,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"openssl version failed (rc={proc.returncode}): {proc.stderr.strip()}")
    ver_line = proc.stdout.strip()
    match = RE_OPENSSL_VER.match(ver_line)
    if match is None:
        raise RuntimeError(f"cannot parse openssl version: {ver_line!r}")
    ver_tuple = (int(match.group(1)), int(match.group(2)), int(match.group(3)))
    if ver_tuple < MIN_OPENSSL_VERSION:
        req = ".".join(str(x) for x in MIN_OPENSSL_VERSION)
        raise RuntimeError(f"OpenSSL {req} or later required for ML-KEM; found {ver_line}")
    return ver_line


def _run_bounded(
    cmd: Sequence[str],
    *,
    input_text: str | None = None,
    timeout_s: int = PROBE_TIMEOUT_S,
) -> tuple[int, str, str]:
    proc = subprocess.run(
        list(cmd),
        input=input_text,
        capture_output=True,
        text=True,
        timeout=timeout_s,
        check=False,
    )
    out_bytes = len(proc.stdout.encode("utf-8", errors="replace"))
    err_bytes = len(proc.stderr.encode("utf-8", errors="replace"))
    if out_bytes + err_bytes > MAX_PROBE_OUTPUT_BYTES:
        raise ParseError(
            f"command output exceeded {MAX_PROBE_OUTPUT_BYTES} bytes: {out_bytes + err_bytes}"
        )
    return proc.returncode, proc.stdout, proc.stderr


def _parse_key_type(block: str) -> tuple[str, bool]:
    alg_match = RE_PUBKEY_ALG.search(block)
    if alg_match is None:
        raise ParseError("missing Public Key Algorithm")
    alg = alg_match.group(1)
    if alg == "id-ecPublicKey":
        nist_match = RE_NIST_CURVE.search(block)
        oid_match = RE_ASN1_OID.search(block)
        raw_curve = None
        if nist_match is not None:
            raw_curve = nist_match.group(1)
        elif oid_match is not None:
            raw_curve = oid_match.group(1)
        if raw_curve is None:
            raise ParseError("EC certificate missing ASN1 OID and NIST CURVE")
        normalized = CURVE_NAMES.get(raw_curve, f"EC {raw_curve}")
        is_p256 = normalized == "EC P-256"
        return normalized, is_p256
    if alg == "rsaEncryption":
        bits_match = RE_RSA_BITS.search(block)
        if bits_match is None:
            raise ParseError("RSA certificate missing Public-Key bit length")
        return f"RSA {bits_match.group(1)}", False
    if alg in ("ED25519", "ED448") or alg.startswith("ML-DSA-") or alg.startswith("SLH-DSA-"):
        return alg, False
    raise ParseError(f"unsupported or unparsed Public Key Algorithm: {alg}")


def _parse_cert_block(block: str) -> CertInfo:
    subj_match = RE_SUBJECT.search(block)
    iss_match = RE_ISSUER.search(block)
    if subj_match is None or iss_match is None:
        raise ParseError("certificate missing Subject or Issuer")
    key_type, is_p256 = _parse_key_type(block)
    bc_match = RE_BASIC_CA.search(block)
    is_ca = bc_match is not None and "CA:TRUE" in bc_match.group(1)
    ski_match = RE_SKI.search(block)
    aki_match = RE_AKI.search(block)
    ski = ski_match.group(1).upper() if ski_match is not None else None
    aki = aki_match.group(1).upper() if aki_match is not None else None
    return CertInfo(
        subject=subj_match.group(1).strip(),
        issuer=iss_match.group(1).strip(),
        ski=ski,
        aki=aki,
        is_ca=is_ca,
        key_type=key_type,
        is_p256=is_p256,
    )


def parse_certs_with_storeutl(
    pem_path: Path,
    *,
    max_certs: int,
    openssl_bin: str = "openssl",
) -> list[CertInfo]:
    rc, stdout, stderr = _run_bounded(
        [openssl_bin, "storeutl", "-noout", "-text", "-certs", str(pem_path)],
    )
    if rc != 0:
        raise ParseError(f"openssl storeutl failed on {pem_path}: {stderr.strip()}")
    total_match = RE_STOREUTL_TOTAL.search(stdout)
    if total_match is None:
        raise ParseError("openssl storeutl output missing Total found line")
    total_found = int(total_match.group(1))
    if total_found < 1 or total_found > max_certs:
        raise ParseError(f"certificate count {total_found} outside bounds 1..{max_certs}")
    headers = list(RE_STOREUTL_HEADER.finditer(stdout))
    if len(headers) != total_found:
        raise ParseError(
            f"storeutl header count {len(headers)} does not match Total found {total_found}"
        )
    certs: list[CertInfo] = []
    for idx, match in enumerate(headers):
        start = match.end()
        end = headers[idx + 1].start() if idx + 1 < len(headers) else total_match.start()
        certs.append(_parse_cert_block(stdout[start:end]))
    return certs


def index_bundle_certs(certs: Sequence[CertInfo]) -> dict[str, list[CertInfo]]:
    index: dict[str, list[CertInfo]] = {}
    for cert in certs:
        index.setdefault(cert.subject, []).append(cert)
    return index


def _parse_baseline_s_client(stdout: str, stderr: str) -> tuple[str | None, int | None, str, list[str], bool]:
    if RE_CONNECTED.search(stdout) is None:
        return None, None, "connection failed", [], False
    pems = RE_PEM_CERT.findall(stdout)
    new_match = RE_NEW_CIPHER.search(stdout)
    proto_match = RE_PROTOCOL.search(stdout)
    verify_match = RE_VERIFY_RC.search(stdout)
    if not pems and (new_match is None or new_match.group(2) == "(NONE)"):
        detail = stderr.strip().splitlines()[-1] if stderr.strip() else "no peer certificate"
        return None, None, detail, [], False
    if new_match is None or proto_match is None or verify_match is None:
        raise ParseError("baseline s_client output missing New/Protocol/Verify lines")
    if new_match.group(2) == "(NONE)":
        raise ParseError("baseline s_client returned Cipher is (NONE) with peer certificates")
    protocol = proto_match.group(1)
    verify_code = int(verify_match.group(1))
    verify_msg = verify_match.group(2).strip()
    return protocol, verify_code, verify_msg, pems, True


def _parse_hybrid_s_client(rc: int, stdout: str, stderr: str) -> tuple[bool, str | None, str | None]:
    if RE_CONNECTED.search(stdout) is None:
        return False, None, "connect-failed"
    group_match = RE_TLS13_GROUP.search(stdout)
    new_match = RE_NEW_CIPHER.search(stdout)
    proto_match = RE_PROTOCOL.search(stdout)
    if (
        rc == 0
        and group_match is not None
        and new_match is not None
        and new_match.group(2) != "(NONE)"
        and proto_match is not None
        and proto_match.group(1) == "TLSv1.3"
    ):
        group_name = group_match.group(1)
        if group_name == HYBRID_GROUP:
            return True, group_name, None
        return False, group_name, "no-hybrid"
    if RE_TLS13_GROUP_NID0.search(stdout) is not None:
        return False, None, "no-hybrid"
    combined = stdout + "\n" + stderr
    if any(marker in combined for marker in HYBRID_REJECT_MARKERS):
        return False, None, "no-hybrid"
    if group_match is not None and group_match.group(1) != HYBRID_GROUP:
        return False, group_match.group(1), "no-hybrid"
    raise ParseError(f"unparsed hybrid s_client output (rc={rc})")


def _resolve_cert_candidate(
    subject: str,
    child: CertInfo | None,
    candidates: Sequence[CertInfo],
    *,
    is_anchor: bool,
) -> tuple[CertInfo | None, str | None]:
    if not candidates:
        return None, "probe-unparsed"
    if len(candidates) == 1:
        return candidates[0], None
    if child is not None and child.aki is not None:
        by_ski = [c for c in candidates if c.ski is not None and c.ski == child.aki]
        if len(by_ski) == 1:
            return by_ski[0], None
    key_types = {(c.key_type, c.is_p256) for c in candidates}
    if len(key_types) == 1:
        return candidates[0], None
    if is_anchor:
        return None, "anchor-ambiguous"
    return None, "issuer-ambiguous"


def _add_unique(items: list[str], value: str) -> None:
    if value not in items:
        items.append(value)


def probe_host(
    *,
    group: str,
    host: str,
    connect_host: str,
    sni: str,
    port: int,
    ca_bundle: Path,
    bundle_index: dict[str, list[CertInfo]],
    work_dir: Path,
    openssl_bin: str = "openssl",
) -> HostResult:
    failures: list[str] = []
    p256_ca_sources: list[str] = []
    served_records: list[ChainCertRecord] = []
    verified_records: list[ChainCertRecord] = []
    tls_version: str | None = None
    hybrid_group: str | None = None
    hybrid_ok = False
    verify_ok = False
    verify_detail = ""

    try:
        _, base_out, base_err = _run_bounded(
            [
                openssl_bin,
                "s_client",
                "-connect",
                f"{connect_host}:{port}",
                "-servername",
                sni,
                "-showcerts",
                "-verify_hostname",
                sni,
                "-no-CApath",
                "-no-CAstore",
                "-CAfile",
                str(ca_bundle),
            ],
            input_text="",
        )
    except subprocess.TimeoutExpired:
        return HostResult(
            group=group,
            host=host,
            sni=sni,
            port=port,
            tls_version=None,
            hybrid_group=None,
            hybrid_ok=False,
            verify_ok=False,
            verify_detail="timeout",
            p256_ca_sources=[],
            failures=["connect-failed"],
            passed=False,
            served_chain=[],
            verified_chain=[],
        )
    except ParseError as exc:
        return HostResult(
            group=group,
            host=host,
            sni=sni,
            port=port,
            tls_version=None,
            hybrid_group=None,
            hybrid_ok=False,
            verify_ok=False,
            verify_detail=str(exc),
            p256_ca_sources=[],
            failures=["probe-unparsed"],
            passed=False,
            served_chain=[],
            verified_chain=[],
        )

    try:
        tls_version, s_client_vcode, s_client_vmsg, pems, connected = _parse_baseline_s_client(
            base_out,
            base_err,
        )
    except ParseError as exc:
        return HostResult(
            group=group,
            host=host,
            sni=sni,
            port=port,
            tls_version=None,
            hybrid_group=None,
            hybrid_ok=False,
            verify_ok=False,
            verify_detail=str(exc),
            p256_ca_sources=[],
            failures=["probe-unparsed"],
            passed=False,
            served_chain=[],
            verified_chain=[],
        )

    if not connected:
        return HostResult(
            group=group,
            host=host,
            sni=sni,
            port=port,
            tls_version=None,
            hybrid_group=None,
            hybrid_ok=False,
            verify_ok=False,
            verify_detail=s_client_vmsg,
            p256_ca_sources=[],
            failures=["connect-failed"],
            passed=False,
            served_chain=[],
            verified_chain=[],
        )

    if tls_version != "TLSv1.3":
        _add_unique(failures, "not-tls13")

    if len(pems) < 1 or len(pems) > MAX_CHAIN_CERTS:
        _add_unique(failures, "probe-unparsed")
    else:
        served_pem_path = work_dir / "served.pem"
        leaf_pem_path = work_dir / "leaf.pem"
        untrusted_pem_path = work_dir / "untrusted.pem"
        served_pem_path.write_text("\n".join(pems) + "\n", encoding="utf-8")
        leaf_pem_path.write_text(pems[0] + "\n", encoding="utf-8")
        if len(pems) > 1:
            untrusted_pem_path.write_text("\n".join(pems[1:]) + "\n", encoding="utf-8")
        elif untrusted_pem_path.exists():
            untrusted_pem_path.unlink()

        try:
            served_certs = parse_certs_with_storeutl(
                served_pem_path,
                max_certs=MAX_CHAIN_CERTS,
                openssl_bin=openssl_bin,
            )
        except ParseError as exc:
            served_certs = []
            verify_detail = str(exc)
            _add_unique(failures, "probe-unparsed")

        if served_certs:
            for depth, cert in enumerate(served_certs):
                served_records.append(
                    ChainCertRecord(
                        depth=depth,
                        source="served",
                        subject=cert.subject,
                        key_type=cert.key_type,
                        is_ca=cert.is_ca,
                        is_p256=cert.is_p256,
                    )
                )
                if (depth >= 1 or cert.is_ca) and cert.is_p256:
                    _add_unique(p256_ca_sources, "served")
                    _add_unique(failures, "ca-key-p256")

            verify_cmd = [
                openssl_bin,
                "verify",
                "-show_chain",
                "-purpose",
                "sslserver",
                "-no-CApath",
                "-no-CAstore",
                "-CAfile",
                str(ca_bundle),
            ]
            if len(pems) > 1:
                verify_cmd.extend(["-untrusted", str(untrusted_pem_path)])
            verify_cmd.append(str(leaf_pem_path))

            try:
                v_rc, v_out, v_err = _run_bounded(verify_cmd)
            except (subprocess.TimeoutExpired, ParseError) as exc:
                v_rc = -1
                v_out = ""
                v_err = str(exc)
                _add_unique(failures, "probe-unparsed")

            s_client_ok = s_client_vcode == 0
            verify_cmd_ok = v_rc == 0
            verify_ok = s_client_ok and verify_cmd_ok
            if not s_client_ok:
                verify_detail = f"s_client verify {s_client_vcode} ({s_client_vmsg})"
                _add_unique(failures, "verify-failed")
            elif not verify_cmd_ok:
                err_lines = [ln.strip() for ln in (v_err + "\n" + v_out).splitlines() if ln.strip()]
                verify_detail = err_lines[-1] if err_lines else f"verify rc={v_rc}"
                _add_unique(failures, "verify-failed")
            else:
                verify_detail = "ok"

            if verify_cmd_ok:
                chain_matches = list(RE_VERIFY_CHAIN_LINE.finditer(v_out))
                if "Chain:" not in v_out or not chain_matches:
                    _add_unique(failures, "probe-unparsed")
                else:
                    served_by_subject: dict[str, list[CertInfo]] = {}
                    for sc in served_certs[1:]:
                        served_by_subject.setdefault(sc.subject, []).append(sc)
                    prev_cert: CertInfo | None = None
                    for match in chain_matches:
                        depth = int(match.group(1))
                        subj = match.group(2).strip()
                        is_untrusted = match.group(3) is not None
                        if depth == 0:
                            cert_info = served_certs[0]
                            verified_records.append(
                                ChainCertRecord(
                                    depth=0,
                                    source="verified",
                                    subject=cert_info.subject,
                                    key_type=cert_info.key_type,
                                    is_ca=cert_info.is_ca,
                                    is_p256=cert_info.is_p256,
                                )
                            )
                            prev_cert = cert_info
                        elif is_untrusted:
                            resolved, err_code = _resolve_cert_candidate(
                                subj,
                                prev_cert,
                                served_by_subject.get(subj, []),
                                is_anchor=False,
                            )
                            if err_code is not None or resolved is None:
                                _add_unique(failures, err_code or "probe-unparsed")
                                prev_cert = None
                                continue
                            verified_records.append(
                                ChainCertRecord(
                                    depth=depth,
                                    source="verified",
                                    subject=resolved.subject,
                                    key_type=resolved.key_type,
                                    is_ca=resolved.is_ca,
                                    is_p256=resolved.is_p256,
                                )
                            )
                            if resolved.is_p256:
                                _add_unique(p256_ca_sources, "verified")
                                _add_unique(failures, "ca-key-p256")
                            prev_cert = resolved
                        else:
                            resolved, err_code = _resolve_cert_candidate(
                                subj,
                                prev_cert,
                                bundle_index.get(subj, []),
                                is_anchor=True,
                            )
                            if err_code is not None or resolved is None:
                                _add_unique(failures, err_code or "probe-unparsed")
                                prev_cert = None
                                continue
                            verified_records.append(
                                ChainCertRecord(
                                    depth=depth,
                                    source="verified-anchor",
                                    subject=resolved.subject,
                                    key_type=resolved.key_type,
                                    is_ca=resolved.is_ca,
                                    is_p256=resolved.is_p256,
                                )
                            )
                            if resolved.is_p256:
                                _add_unique(p256_ca_sources, "verified-anchor")
                                _add_unique(failures, "ca-key-p256")
                            prev_cert = resolved

    try:
        hyb_rc, hyb_out, hyb_err = _run_bounded(
            [
                openssl_bin,
                "s_client",
                "-connect",
                f"{connect_host}:{port}",
                "-servername",
                sni,
                "-tls1_3",
                "-groups",
                HYBRID_GROUP,
                "-no-CApath",
                "-no-CAstore",
                "-CAfile",
                str(ca_bundle),
            ],
            input_text="",
        )
        hybrid_ok, hybrid_group, hyb_fail = _parse_hybrid_s_client(hyb_rc, hyb_out, hyb_err)
        if hyb_fail is not None:
            _add_unique(failures, hyb_fail)
    except subprocess.TimeoutExpired:
        _add_unique(failures, "connect-failed")
    except ParseError:
        _add_unique(failures, "probe-unparsed")

    return HostResult(
        group=group,
        host=host,
        sni=sni,
        port=port,
        tls_version=tls_version,
        hybrid_group=hybrid_group,
        hybrid_ok=hybrid_ok,
        verify_ok=verify_ok,
        verify_detail=verify_detail,
        p256_ca_sources=p256_ca_sources,
        failures=failures,
        passed=len(failures) == 0,
        served_chain=served_records,
        verified_chain=verified_records,
    )


def format_readable_line(res: HostResult) -> str:
    verdict = "PASS" if res.passed else "FAIL"
    tls_str = res.tls_version or "none"
    hyb_str = "yes" if res.hybrid_ok else "no"
    ver_str = "ok" if res.verify_ok else "fail"
    p256_str = ",".join(res.p256_ca_sources) if res.p256_ca_sources else "none"
    fail_str = ",".join(res.failures) if res.failures else "none"
    served_str = ";".join(f"{c.depth}:{c.source}:{c.key_type}" for c in res.served_chain)
    verified_str = ";".join(f"{c.depth}:{c.source}:{c.key_type}" for c in res.verified_chain)
    return (
        f"[{res.group}] {res.host} {verdict} "
        f"tls={tls_str} hybrid={hyb_str} verify={ver_str} "
        f"p256-ca={p256_str} failures={fail_str} "
        f"served=[{served_str}] verified=[{verified_str}]"
    )


def load_endpoints(path: Path) -> list[tuple[str, str]]:
    with path.open("rb") as fh:
        data = tomllib.load(fh)
    entries: list[tuple[str, str]] = []
    seen: set[str] = set()
    for group in ("operated", "depended"):
        section = data.get(group)
        if not isinstance(section, dict) or not isinstance(section.get("hosts"), list):
            raise ValueError(f"missing [{group}].hosts list in {path}")
        for host in section["hosts"]:
            if (
                not isinstance(host, str)
                or len(host) > MAX_HOSTNAME_LEN
                or RE_HOSTNAME.match(host) is None
            ):
                raise ValueError(f"invalid hostname in {path}: {host!r}")
            folded = host.lower()
            if folded in seen:
                raise ValueError(f"duplicate host in {path}: {host!r}")
            seen.add(folded)
            entries.append((group, host))
    if not entries or len(entries) > MAX_HOSTS:
        raise ValueError(f"endpoint count {len(entries)} outside bounds 1..{MAX_HOSTS}")
    return entries


def _pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _wait_server_ready(port: int, proc: subprocess.Popen[str]) -> None:
    for _ in range(SERVER_READY_MAX_ITERS):
        if proc.poll() is not None:
            stderr = proc.stderr.read() if proc.stderr is not None else ""
            raise RuntimeError(f"fixture s_server exited early (rc={proc.returncode}): {stderr.strip()}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=SERVER_CONNECT_TIMEOUT_S):
                return
        except OSError:
            time.sleep(SERVER_READY_SLEEP_S)
    raise RuntimeError(f"fixture s_server on port {port} did not become ready within bound")


def _stop_servers(procs: Sequence[subprocess.Popen[str]]) -> None:
    for proc in procs:
        if proc.poll() is None:
            proc.terminate()
    for proc in procs:
        if proc.poll() is None:
            try:
                proc.wait(timeout=SERVER_STOP_TIMEOUT_S)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=SERVER_STOP_TIMEOUT_S)
        if proc.stdout is not None:
            proc.stdout.close()
        if proc.stderr is not None:
            proc.stderr.close()


def _generate_no_ski_root(
    out_dir: Path,
    stem: str,
    curve: str,
    subject: str,
    openssl_bin: str,
) -> CertKeyPair:
    key = generate_ec_key(out_dir / f"{stem}.key", curve, openssl_bin=openssl_bin)
    cert = out_dir / f"{stem}.pem"
    cfg = out_dir / f"{stem}.cnf"
    cfg.write_text(
        "[req]\n"
        "distinguished_name = dn\n"
        "x509_extensions = v3_ca\n"
        "prompt = no\n"
        "[dn]\n"
        "O = FerrionOS Test\n"
        f"CN = {subject}\n"
        "[v3_ca]\n"
        "basicConstraints = critical,CA:TRUE\n"
        "keyUsage = critical,keyCertSign,cRLSign\n",
        encoding="utf-8",
    )
    rc, _, err = _run_bounded(
        [
            openssl_bin,
            "req",
            "-x509",
            "-new",
            "-key",
            str(key),
            "-sha384" if curve == "P-384" else "-sha256",
            "-days",
            "1",
            "-config",
            str(cfg),
            "-out",
            str(cert),
        ],
    )
    if rc != 0:
        raise RuntimeError(f"failed to generate ambiguous root {stem}: {err.strip()}")
    return CertKeyPair(cert=cert, key=key)


def _generate_no_aki_leaf(
    out_dir: Path,
    stem: str,
    issuer: CertKeyPair,
    openssl_bin: str,
) -> CertKeyPair:
    key = generate_ec_key(out_dir / f"{stem}.key", "P-384", openssl_bin=openssl_bin)
    csr = out_dir / f"{stem}.csr"
    ext = out_dir / f"{stem}.ext"
    cert = out_dir / f"{stem}.pem"
    rc, _, err = _run_bounded(
        [openssl_bin, "req", "-new", "-key", str(key), "-subj", "/CN=fixture.test", "-out", str(csr)],
    )
    if rc != 0:
        raise RuntimeError(f"failed to generate csr {stem}: {err.strip()}")
    ext.write_text(
        "basicConstraints=critical,CA:FALSE\n"
        "keyUsage=critical,digitalSignature\n"
        "extendedKeyUsage=serverAuth\n"
        "subjectAltName=DNS:fixture.test,IP:127.0.0.1\n",
        encoding="utf-8",
    )
    rc, _, err = _run_bounded(
        [
            openssl_bin,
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
            "1",
            "-extfile",
            str(ext),
            "-out",
            str(cert),
        ],
    )
    if rc != 0:
        raise RuntimeError(f"failed to sign leaf {stem}: {err.strip()}")
    return CertKeyPair(cert=cert, key=key)


def _verify_unparsed_guards() -> None:
    try:
        _parse_baseline_s_client(
            "CONNECTED(00000003)\n-----BEGIN CERTIFICATE-----\nAA==\n-----END CERTIFICATE-----\n",
            "",
        )
        raise AssertionError("baseline parser accepted missing Protocol/Verify lines")
    except ParseError:
        pass
    try:
        _parse_hybrid_s_client(0, "CONNECTED(00000003)\nProtocol: TLSv1.3\n", "")
        raise AssertionError("hybrid parser accepted missing Negotiated TLS1.3 group")
    except ParseError:
        pass
    try:
        _parse_cert_block("        Subject: CN=x\n        Issuer: CN=x\n")
        raise AssertionError("cert block parser accepted missing Public Key Algorithm")
    except ParseError:
        pass


def run_fixtures(openssl_bin: str, openssl_version: str) -> tuple[dict[str, Any], list[str], int]:
    _verify_unparsed_guards()
    prev_sigint = signal.getsignal(signal.SIGINT)
    prev_sigterm = signal.getsignal(signal.SIGTERM)

    def _raise_interrupt(_signum: int, _frame: Any) -> None:
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, _raise_interrupt)
    signal.signal(signal.SIGTERM, _raise_interrupt)

    procs: list[subprocess.Popen[str]] = []
    results: list[HostResult] = []
    mismatches: list[str] = []

    try:
        with tempfile.TemporaryDirectory(prefix="ferrion-tls-fixtures-") as tmp_root:
            out_dir = Path(tmp_root)
            chains = generate_test_chains(
                out_dir,
                cn="fixture.test",
                dns_names=("fixture.test",),
                ip_addrs=("127.0.0.1",),
                openssl_bin=openssl_bin,
            )
            non_server_leaf = generate_leaf_cert(
                out_dir,
                "leaf-non-server",
                "P-384",
                "fixture.test",
                chains.p384_int,
                dns_names=("fixture.test",),
                ip_addrs=("127.0.0.1",),
                extended_key_usage="clientAuth",
                openssl_bin=openssl_bin,
            )
            skipped_int_chain = write_pem_bundle(
                out_dir / "intermediates-skipped-p256.pem",
                [chains.p384_int.cert, chains.p256_int.cert],
            )
            ambig_root_a = _generate_no_ski_root(
                out_dir,
                "root-ambig-a",
                "P-384",
                "FerrionOS Test Ambiguous Root",
                openssl_bin,
            )
            ambig_root_b = _generate_no_ski_root(
                out_dir,
                "root-ambig-b",
                "P-256",
                "FerrionOS Test Ambiguous Root",
                openssl_bin,
            )
            ambig_leaf = _generate_no_aki_leaf(out_dir, "leaf-ambig", ambig_root_a, openssl_bin)
            ambig_bundle = write_pem_bundle(
                out_dir / "roots-ambig.pem",
                [ambig_root_a.cert, ambig_root_b.cert],
            )

            base_bundle_certs = parse_certs_with_storeutl(
                chains.roots_bundle,
                max_certs=MAX_BUNDLE_CERTS,
                openssl_bin=openssl_bin,
            )
            base_bundle_index = index_bundle_certs(base_bundle_certs)
            ambig_bundle_certs = parse_certs_with_storeutl(
                ambig_bundle,
                max_certs=MAX_BUNDLE_CERTS,
                openssl_bin=openssl_bin,
            )
            ambig_bundle_index = index_bundle_certs(ambig_bundle_certs)

            clean_ep = chains.endpoints["p384-clean"]
            fixture_specs: list[dict[str, Any]] = [
                {
                    "name": "ca256-int",
                    "leaf": chains.endpoints["ca256-int"].leaf_cert,
                    "key": chains.endpoints["ca256-int"].key,
                    "intermediates": chains.endpoints["ca256-int"].intermediates_cert,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519:secp384r1"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["ca-key-p256"],
                    "expected_p256_sources": ["served", "verified"],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "ca256-root",
                    "leaf": chains.endpoints["ca256-root"].leaf_cert,
                    "key": chains.endpoints["ca256-root"].key,
                    "intermediates": None,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519:secp384r1"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["ca-key-p256"],
                    "expected_p256_sources": ["verified-anchor"],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "leaf256",
                    "leaf": chains.endpoints["leaf256"].leaf_cert,
                    "key": chains.endpoints["leaf256"].key,
                    "intermediates": chains.endpoints["leaf256"].intermediates_cert,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519:secp384r1"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": [],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-256",
                },
                {
                    "name": "no-hybrid",
                    "leaf": clean_ep.leaf_cert,
                    "key": clean_ep.key,
                    "intermediates": clean_ep.intermediates_cert,
                    "server_args": ["-tls1_3", "-groups", "X25519"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["no-hybrid"],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "tls12",
                    "leaf": clean_ep.leaf_cert,
                    "key": clean_ep.key,
                    "intermediates": clean_ep.intermediates_cert,
                    "server_args": ["-no_tls1_3"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["not-tls13", "no-hybrid"],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "wrong-host",
                    "leaf": clean_ep.leaf_cert,
                    "key": clean_ep.key,
                    "intermediates": clean_ep.intermediates_cert,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519"],
                    "sni": "wrong.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["verify-failed"],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "non-server",
                    "leaf": non_server_leaf.cert,
                    "key": non_server_leaf.key,
                    "intermediates": chains.p384_int.cert,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["verify-failed"],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "skipped-p256-int",
                    "leaf": clean_ep.leaf_cert,
                    "key": clean_ep.key,
                    "intermediates": skipped_int_chain,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519"],
                    "sni": "fixture.test",
                    "bundle": chains.roots_bundle,
                    "index": base_bundle_index,
                    "expected_failures": ["ca-key-p256"],
                    "expected_p256_sources": ["served"],
                    "expected_leaf_key": "EC P-384",
                },
                {
                    "name": "anchor-ambiguous",
                    "leaf": ambig_leaf.cert,
                    "key": ambig_leaf.key,
                    "intermediates": None,
                    "server_args": ["-tls1_3", "-groups", f"{HYBRID_GROUP}:X25519"],
                    "sni": "fixture.test",
                    "bundle": ambig_bundle,
                    "index": ambig_bundle_index,
                    "expected_failures": ["anchor-ambiguous"],
                    "expected_p256_sources": [],
                    "expected_leaf_key": "EC P-384",
                },
            ]

            probe_work = out_dir / "probe-work"
            probe_work.mkdir(exist_ok=True)
            for spec in fixture_specs:
                port = _pick_free_port()
                cmd = [
                    openssl_bin,
                    "s_server",
                    "-accept",
                    f"127.0.0.1:{port}",
                    "-cert",
                    str(spec["leaf"]),
                    "-key",
                    str(spec["key"]),
                    *spec["server_args"],
                    "-www",
                ]
                if spec["intermediates"] is not None:
                    cmd.extend(["-cert_chain", str(spec["intermediates"])])
                proc = subprocess.Popen(
                    cmd,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                procs.append(proc)
                _wait_server_ready(port, proc)

                res = probe_host(
                    group="fixture",
                    host=spec["name"],
                    connect_host="127.0.0.1",
                    sni=spec["sni"],
                    port=port,
                    ca_bundle=spec["bundle"],
                    bundle_index=spec["index"],
                    work_dir=probe_work,
                    openssl_bin=openssl_bin,
                )
                results.append(res)

                if sorted(res.failures) != sorted(spec["expected_failures"]):
                    mismatches.append(
                        f"{spec['name']}: expected failures {spec['expected_failures']}, got {res.failures}"
                    )
                if sorted(res.p256_ca_sources) != sorted(spec["expected_p256_sources"]):
                    mismatches.append(
                        f"{spec['name']}: expected p256_ca_sources {spec['expected_p256_sources']}, "
                        f"got {res.p256_ca_sources}"
                    )
                if not res.served_chain or res.served_chain[0].key_type != spec["expected_leaf_key"]:
                    got_leaf = res.served_chain[0].key_type if res.served_chain else "none"
                    mismatches.append(
                        f"{spec['name']}: expected leaf key {spec['expected_leaf_key']}, got {got_leaf}"
                    )

            closed_port = _pick_free_port()
            conn_fail_res = probe_host(
                group="fixture",
                host="connect-failed",
                connect_host="127.0.0.1",
                sni="fixture.test",
                port=closed_port,
                ca_bundle=chains.roots_bundle,
                bundle_index=base_bundle_index,
                work_dir=probe_work,
                openssl_bin=openssl_bin,
            )
            results.append(conn_fail_res)
            if conn_fail_res.failures != ["connect-failed"]:
                mismatches.append(
                    f"connect-failed: expected failures ['connect-failed'], got {conn_fail_res.failures}"
                )

            forbidden_dir = REPO_ROOT / "scripts" / "forbidden-tls-key-dir"
            in_repo_failures: list[str] = []
            in_repo_detail = ""
            try:
                generate_test_chains(forbidden_dir, openssl_bin=openssl_bin)
                in_repo_detail = "unexpectedly allowed in-repo key directory"
            except ValueError as exc:
                in_repo_detail = str(exc)
                if "in-repo-dir-refused" in in_repo_detail and not forbidden_dir.exists():
                    in_repo_failures.append("in-repo-dir-refused")
            in_repo_res = HostResult(
                group="fixture",
                host="refuse-in-repo",
                sni="fixture.test",
                port=0,
                tls_version=None,
                hybrid_group=None,
                hybrid_ok=False,
                verify_ok=False,
                verify_detail=in_repo_detail,
                p256_ca_sources=[],
                failures=in_repo_failures,
                passed=False,
                served_chain=[],
                verified_chain=[],
            )
            results.append(in_repo_res)
            if in_repo_res.failures != ["in-repo-dir-refused"]:
                mismatches.append(
                    f"refuse-in-repo: expected failures ['in-repo-dir-refused'], got {in_repo_res.failures}"
                )
    finally:
        _stop_servers(procs)
        signal.signal(signal.SIGINT, prev_sigint)
        signal.signal(signal.SIGTERM, prev_sigterm)

    lines = [
        f"openssl: {openssl_version}",
        f"fixtures: {len(results)} cases, {len(mismatches)} mismatches",
    ]
    lines.extend(format_readable_line(r) for r in results)
    lines.extend(f"MISMATCH: {m}" for m in mismatches)

    payload = {
        "mode": "fixtures",
        "openssl_version": openssl_version,
        "mismatches": mismatches,
        "results": [asdict(r) for r in results],
    }
    return payload, lines, 0 if not mismatches else 1


def _display_path(path: Path) -> str:
    try:
        return str(path.resolve().relative_to(REPO_ROOT))
    except ValueError:
        return str(path)


def run_live(
    *,
    endpoints_file: Path,
    ca_bundle: Path,
    openssl_bin: str,
    openssl_version: str,
) -> tuple[dict[str, Any], list[str], int]:
    if not ca_bundle.is_file():
        raise FileNotFoundError(
            f"staged FerrionOS CA bundle not found at {_display_path(ca_bundle)}; cook it first with: {CA_COOK_CMD}"
        )
    bundle_certs = parse_certs_with_storeutl(
        ca_bundle,
        max_certs=MAX_BUNDLE_CERTS,
        openssl_bin=openssl_bin,
    )
    bundle_index = index_bundle_certs(bundle_certs)
    endpoints = load_endpoints(endpoints_file)

    results: list[HostResult] = []
    with tempfile.TemporaryDirectory(prefix="ferrion-tls-live-") as tmp_root:
        work_dir = Path(tmp_root)
        for group, host in endpoints:
            res = probe_host(
                group=group,
                host=host,
                connect_host=host,
                sni=host,
                port=443,
                ca_bundle=ca_bundle,
                bundle_index=bundle_index,
                work_dir=work_dir,
                openssl_bin=openssl_bin,
            )
            results.append(res)

    operated_failures = [r.host for r in results if r.group == "operated" and not r.passed]
    ca_display = _display_path(ca_bundle)
    ep_display = _display_path(endpoints_file)
    lines = [
        f"openssl: {openssl_version}",
        f"ca-bundle: {ca_display} ({len(bundle_certs)} certs)",
    ]
    lines.extend(format_readable_line(r) for r in results)

    payload = {
        "mode": "live",
        "openssl_version": openssl_version,
        "endpoints_file": ep_display,
        "ca_bundle": ca_display,
        "ca_bundle_cert_count": len(bundle_certs),
        "operated_failures": operated_failures,
        "results": [asdict(r) for r in results],
    }
    return payload, lines, 0 if not operated_failures else 1


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check TLS 1.3, hybrid ML-KEM, and P-256 CA readiness for FerrionOS endpoints."
    )
    parser.add_argument(
        "--fixtures",
        action="store_true",
        help="Run self-contained local openssl s_server fixtures instead of live endpoints.",
    )
    parser.add_argument(
        "--endpoints",
        type=Path,
        default=DEFAULT_ENDPOINTS_FILE,
        help="Path to the endpoints TOML file.",
    )
    parser.add_argument(
        "--ca-bundle",
        type=Path,
        default=DEFAULT_CA_BUNDLE,
        help="Path to FerrionOS's staged CA bundle.",
    )
    parser.add_argument(
        "--json",
        dest="json_out",
        default=None,
        help="Write JSON output to PATH, or '-' to write JSON only to stdout.",
    )
    parser.add_argument(
        "--openssl",
        default="openssl",
        help="Path to the openssl binary (3.5 or later required).",
    )
    args = parser.parse_args(argv)

    try:
        openssl_version = check_openssl_version(args.openssl)
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    try:
        if args.fixtures:
            payload, lines, rc = run_fixtures(args.openssl, openssl_version)
        else:
            payload, lines, rc = run_live(
                endpoints_file=args.endpoints,
                ca_bundle=args.ca_bundle,
                openssl_bin=args.openssl,
                openssl_version=openssl_version,
            )
    except FileNotFoundError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    json_text = json.dumps(payload, indent=2) + "\n"
    if args.json_out == "-":
        sys.stdout.write(json_text)
    else:
        for line in lines:
            print(line)
        if args.json_out is not None:
            out_path = Path(args.json_out)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(json_text, encoding="utf-8")
    return rc


if __name__ == "__main__":
    sys.exit(main())
