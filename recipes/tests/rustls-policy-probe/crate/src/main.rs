use std::env;
use std::fs::File;
use std::io::{BufReader, Read, Write};
use std::net::{IpAddr, TcpStream};
use std::process::ExitCode;
use std::sync::Arc;
use std::time::Duration;

use rustls::crypto::{CryptoProvider, ring};
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, ServerName};
use rustls::{ClientConfig, ClientConnection, Error, PeerMisbehaved, RootCertStore, StreamOwned};

const MAX_CA_BYTES: usize = 262_144;
const MAX_RESP_BYTES: usize = 65_536;
const MAX_READ_ITERS: usize = 256;
const IO_TIMEOUT_SECS: u64 = 10;

fn load_roots(path: &str) -> Result<RootCertStore, String> {
    let file = File::open(path).map_err(|e| format!("open {path}: {e}"))?;
    let meta = file.metadata().map_err(|e| format!("stat {path}: {e}"))?;
    if meta.len() as usize > MAX_CA_BYTES {
        return Err(format!("{path}: exceeds MAX_CA_BYTES ({MAX_CA_BYTES})"));
    }
    let mut reader = BufReader::new(file);
    let mut store = RootCertStore::empty();
    let mut count = 0usize;
    for item in CertificateDer::pem_reader_iter(&mut reader) {
        let cert = item.map_err(|e| format!("parse {path}: {e}"))?;
        store
            .add(cert)
            .map_err(|e| format!("add cert from {path}: {e}"))?;
        count += 1;
        if count > 256 {
            return Err("CA bundle exceeds 256 certificates".into());
        }
    }
    if count == 0 {
        return Err(format!("{path}: no PEM certificates found"));
    }
    Ok(store)
}

fn select_provider(name: &str) -> Result<Arc<CryptoProvider>, String> {
    match name {
        "policy" => Ok(ferrion_rustls_policy::provider()),
        "policy-aes" => Ok(ferrion_rustls_policy::provider_with_aes_first(true)),
        "policy-chacha" => Ok(ferrion_rustls_policy::provider_with_aes_first(false)),
        "ring" => Ok(Arc::new(ring::default_provider())),
        other => Err(format!("unknown provider: {other}")),
    }
}

fn parse_server_name(addr: &str) -> Result<ServerName<'static>, String> {
    let host = addr
        .rsplit_once(':')
        .map(|(h, _)| h)
        .ok_or_else(|| format!("missing port in {addr}"))?;
    if let Ok(ip) = host.parse::<IpAddr>() {
        Ok(ServerName::from(ip))
    } else {
        ServerName::try_from(host.to_owned())
            .map_err(|e| format!("invalid server name {host}: {e}"))
    }
}

fn build_client_config(ca_path: &str, provider_name: &str) -> Result<Arc<ClientConfig>, String> {
    let provider = select_provider(provider_name)?;
    let roots = load_roots(ca_path)?;
    let mut config = ClientConfig::builder_with_provider(provider)
        .with_protocol_versions(rustls::ALL_VERSIONS)
        .map_err(|e| format!("protocol config: {e}"))?
        .with_root_certificates(roots)
        .with_no_client_auth();
    if provider_name != "ring" {
        config.resumption =
            rustls::client::Resumption::store(ferrion_rustls_policy::session_store());
    }
    Ok(Arc::new(config))
}

fn connect_with_config(
    config: Arc<ClientConfig>,
    addr: &str,
) -> Result<(String, String, String, usize), String> {
    let server_name = parse_server_name(addr)?;
    let tcp = TcpStream::connect(addr).map_err(|e| format!("tcp connect {addr}: {e}"))?;
    let timeout = Some(Duration::from_secs(IO_TIMEOUT_SECS));
    tcp.set_read_timeout(timeout)
        .map_err(|e| format!("set_read_timeout: {e}"))?;
    tcp.set_write_timeout(timeout)
        .map_err(|e| format!("set_write_timeout: {e}"))?;

    let conn = ClientConnection::new(config, server_name)
        .map_err(|e| format!("ClientConnection::new: {e}"))?;
    let mut tls = StreamOwned::new(conn, tcp);
    tls.write_all(b"GET / HTTP/1.0\r\nHost: localhost\r\n\r\n")
        .map_err(|e| format!("tls handshake/write: {e}"))?;
    tls.flush().map_err(|e| format!("tls flush: {e}"))?;

    let mut buf = [0u8; 4096];
    let mut total = 0usize;
    for _ in 0..MAX_READ_ITERS {
        match tls.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                total = total.saturating_add(n);
                if total >= MAX_RESP_BYTES {
                    break;
                }
            }
            Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => break,
            Err(e) => return Err(format!("tls read: {e}")),
        }
    }

    let proto = tls
        .conn
        .protocol_version()
        .map(|v| format!("{v:?}"))
        .unwrap_or_else(|| "none".into());
    let suite = tls
        .conn
        .negotiated_cipher_suite()
        .map(|s| format!("{:?}", s.suite()))
        .unwrap_or_else(|| "none".into());
    let group = tls
        .conn
        .negotiated_key_exchange_group()
        .map(|g| format!("{:?}", g.name()))
        .unwrap_or_else(|| "none".into());
    Ok((proto, suite, group, total))
}

fn run_connect(addr: &str, ca_path: &str, provider_name: &str) -> Result<(), String> {
    let config = build_client_config(ca_path, provider_name)?;
    let (proto, suite, group, total) = connect_with_config(config, addr)?;
    println!(
        "provider={provider_name} hw_aes={} protocol={proto} suite={suite} group={group} bytes={total}",
        ferrion_rustls_policy::has_hardware_aes()
    );
    Ok(())
}

fn run_kx_hint_persistence(
    addr_a: &str,
    addr_b: &str,
    ca_path: &str,
    provider_name: &str,
) -> Result<(), String> {
    let config = build_client_config(ca_path, provider_name)?;
    let (proto_a, suite_a, group_a, bytes_a) = connect_with_config(Arc::clone(&config), addr_a)?;
    println!(
        "first addr={addr_a} provider={provider_name} protocol={proto_a} suite={suite_a} group={group_a} bytes={bytes_a}"
    );
    let (proto_b, suite_b, group_b, bytes_b) = connect_with_config(config, addr_b)?;
    println!(
        "second addr={addr_b} provider={provider_name} protocol={proto_b} suite={suite_b} group={group_b} bytes={bytes_b}"
    );
    Ok(())
}

fn run_kx_edge_cases() -> Result<(), String> {
    let kx = ferrion_rustls_policy::x25519_mlkem768();
    for bad_len in [0usize, 1119usize, 1121usize] {
        let active = kx
            .start()
            .map_err(|e| format!("start failed for len {bad_len}: {e}"))?;
        let bad = vec![0u8; bad_len];
        match active.complete(&bad) {
            Err(Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare)) => {
                println!("kx-edge len={bad_len} ok=InvalidKeyShare");
            }
            Err(other) => {
                return Err(format!("len={bad_len}: unexpected error {other:?}"));
            }
            Ok(_) => {
                return Err(format!("len={bad_len}: unexpectedly succeeded"));
            }
        }
    }
    Ok(())
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    if args.len() == 2 && args[1] == "kx-edge-cases" {
        return match run_kx_edge_cases() {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("error: {e}");
                ExitCode::FAILURE
            }
        };
    }
    if args.len() >= 4 && args[1] == "connect" {
        let provider = args
            .get(4)
            .and_then(|s| s.strip_prefix("--provider="))
            .unwrap_or("policy");
        return match run_connect(&args[2], &args[3], provider) {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("error: {e}");
                ExitCode::FAILURE
            }
        };
    }
    if args.len() >= 5 && args[1] == "kx-hint-persistence" {
        let provider = args
            .get(5)
            .and_then(|s| s.strip_prefix("--provider="))
            .unwrap_or("policy");
        return match run_kx_hint_persistence(&args[2], &args[3], &args[4], provider) {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("error: {e}");
                ExitCode::FAILURE
            }
        };
    }
    eprintln!(
        "usage: rustls-policy-probe connect <host:port> <ca.pem> [--provider=policy|policy-aes|policy-chacha|ring]"
    );
    eprintln!(
        "       rustls-policy-probe kx-hint-persistence <host:portA> <host:portB> <ca.pem> [--provider=policy|policy-aes|policy-chacha|ring]"
    );
    eprintln!("       rustls-policy-probe kx-edge-cases");
    ExitCode::from(2)
}
