// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2019 Martin Algesten
// Licensed under the MIT License or Apache License, Version 2.0.
// Derived from ureq 3.4.2 src/tls/rustls.rs.

use std::collections::hash_map::DefaultHasher;
use std::convert::TryInto;
use std::fmt;
use std::hash::{Hash, Hasher};
use std::io::{Read, Write};
use std::sync::{Arc, OnceLock};

use rustls::client::Resumption;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::{ALL_VERSIONS, ClientConfig, ClientConnection, RootCertStore, StreamOwned};
use rustls_pki_types::{
    CertificateDer, PrivateKeyDer, PrivatePkcs1KeyDer, PrivatePkcs8KeyDer, PrivateSec1KeyDer,
    ServerName,
};
use ureq::Agent;
use ureq::config::Config;
use ureq::tls::{RootCerts, TlsConfig, TlsProvider};
use ureq::unversioned::resolver::DefaultResolver;
use ureq::unversioned::transport::{
    Buffers, ConnectProxyConnector, ConnectionDetails, Connector, Either, LazyBuffers, NextTimeout,
    TcpConnector, Transport, TransportAdapter,
};

#[derive(Default)]
pub struct FerrionRustlsConnector {
    config: OnceLock<CachedRustlsConfig>,
}

struct CachedRustlsConfig {
    config_hash: u64,
    rustls_config: Arc<ClientConfig>,
}

fn tls_config_hash(tls_config: &TlsConfig) -> u64 {
    let mut hasher = DefaultHasher::new();
    tls_config.hash(&mut hasher);
    hasher.finish()
}

fn host_bare(host: &str) -> &str {
    host.strip_prefix('[')
        .and_then(|s| s.strip_suffix(']'))
        .unwrap_or(host)
}

impl<In: Transport> Connector<In> for FerrionRustlsConnector {
    type Out = Either<In, FerrionRustlsTransport>;

    fn connect(
        &self,
        details: &ConnectionDetails,
        chained: Option<In>,
    ) -> Result<Option<Self::Out>, ureq::Error> {
        let Some(transport) = chained else {
            panic!("FerrionRustlsConnector requires a chained transport");
        };

        if !details.needs_tls() || transport.is_tls() {
            return Ok(Some(Either::A(transport)));
        }

        if details.config.tls_config().provider() != TlsProvider::Rustls {
            return Ok(Some(Either::A(transport)));
        }

        let config = self.get_cached_config(details)?;

        let authority = details
            .uri
            .authority()
            .ok_or(ureq::Error::Tls("Rustls missing uri authority"))?;
        let name_borrowed: ServerName<'_> = host_bare(authority.host())
            .try_into()
            .map_err(|_| ureq::Error::Tls("Rustls invalid dns name error"))?;
        let name = name_borrowed.to_owned();

        let mut conn = ClientConnection::new(config, name)?;
        let mut sock = TransportAdapter::new(transport.boxed());
        sock.set_timeout(details.timeout);
        conn.complete_io(&mut sock)?;
        let stream = StreamOwned { conn, sock };

        let buffers = LazyBuffers::new(
            details.config.input_buffer_size(),
            details.config.output_buffer_size(),
        );

        let transport = FerrionRustlsTransport { buffers, stream };
        Ok(Some(Either::B(transport)))
    }
}

impl FerrionRustlsConnector {
    fn get_cached_config(
        &self,
        details: &ConnectionDetails,
    ) -> Result<Arc<ClientConfig>, ureq::Error> {
        let tls_config = details.config.tls_config();

        if details.request_level {
            let want_hash = tls_config_hash(tls_config);
            if let Some(cached) = self.config.get() {
                if cached.config_hash == want_hash {
                    return Ok(cached.rustls_config.clone());
                }
            }
            return Ok(build_config(tls_config)?.rustls_config);
        }

        if let Some(config_ref) = self.config.get() {
            Ok(config_ref.rustls_config.clone())
        } else {
            let config = build_config(tls_config)?;
            let arc = config.rustls_config.clone();
            let _ = self.config.set(config);
            Ok(self
                .config
                .get()
                .map(|c| c.rustls_config.clone())
                .unwrap_or(arc))
        }
    }
}

fn build_config(tls_config: &TlsConfig) -> Result<CachedRustlsConfig, ureq::Error> {
    let provider = tls_config
        .unversioned_rustls_crypto_provider()
        .clone()
        .or_else(|| rustls::crypto::CryptoProvider::get_default().cloned())
        .ok_or(ureq::Error::Tls(
            "No CryptoProvider configured for FerrionRustlsConnector",
        ))?;

    let builder = ClientConfig::builder_with_provider(provider)
        .with_protocol_versions(ALL_VERSIONS)
        .map_err(|_| ureq::Error::Tls("Rustls protocol configuration error"))?;

    let builder = if tls_config.disable_verification() {
        builder
            .dangerous()
            .with_custom_certificate_verifier(Arc::new(DisabledVerifier))
    } else {
        match tls_config.root_certs() {
            RootCerts::Specific(certs) => {
                let root_certs = certs.iter().map(|c| CertificateDer::from(c.der()));
                let mut root_store = RootCertStore::empty();
                let _ = root_store.add_parsable_certificates(root_certs);
                builder.with_root_certificates(root_store)
            }
            RootCerts::WebPki => {
                let root_store = RootCertStore {
                    roots: webpki_roots::TLS_SERVER_ROOTS.to_vec(),
                };
                builder.with_root_certificates(root_store)
            }
            _ => {
                return Err(ureq::Error::Tls(
                    "Unsupported RootCerts variant in FerrionRustlsConnector",
                ));
            }
        }
    };

    let mut config = if let Some(certs_and_key) = tls_config.client_cert() {
        let cert_chain = certs_and_key
            .certs()
            .iter()
            .map(|c| CertificateDer::from(c.der()).into_owned())
            .collect();
        let key = certs_and_key.private_key();
        let key_der = match format!("{:?}", key.kind()).as_str() {
            "Pkcs1" => PrivateKeyDer::Pkcs1(PrivatePkcs1KeyDer::from(key.der())),
            "Pkcs8" => PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(key.der())),
            "Sec1" => PrivateKeyDer::Sec1(PrivateSec1KeyDer::from(key.der())),
            _ => {
                return Err(ureq::Error::Tls(
                    "Unsupported client key kind in FerrionRustlsConnector",
                ));
            }
        }
        .clone_key();
        builder
            .with_client_auth_cert(cert_chain, key_der)
            .map_err(|_| ureq::Error::Tls("Invalid client auth certificate"))?
    } else {
        builder.with_no_client_auth()
    };

    config.enable_sni = tls_config.use_sni();
    config.resumption = Resumption::store(crate::session_store());

    Ok(CachedRustlsConfig {
        config_hash: tls_config_hash(tls_config),
        rustls_config: Arc::new(config),
    })
}

pub struct FerrionRustlsTransport {
    buffers: LazyBuffers,
    stream: StreamOwned<ClientConnection, TransportAdapter>,
}

impl Transport for FerrionRustlsTransport {
    fn buffers(&mut self) -> &mut dyn Buffers {
        &mut self.buffers
    }

    fn transmit_output(&mut self, amount: usize, timeout: NextTimeout) -> Result<(), ureq::Error> {
        self.stream.get_mut().set_timeout(timeout);
        let output = &self.buffers.output()[..amount];
        self.stream.write_all(output)?;
        Ok(())
    }

    fn await_input(&mut self, timeout: NextTimeout) -> Result<bool, ureq::Error> {
        self.stream.get_mut().set_timeout(timeout);
        let input = self.buffers.input_append_buf();
        let amount = self.stream.read(input)?;
        self.buffers.input_appended(amount);
        Ok(amount > 0)
    }

    fn is_open(&mut self) -> bool {
        self.stream.get_mut().get_mut().is_open()
    }

    fn is_tls(&self) -> bool {
        true
    }
}

#[derive(Debug)]
struct DisabledVerifier;

impl ServerCertVerifier for DisabledVerifier {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: rustls_pki_types::UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &rustls::DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &rustls::DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        vec![
            rustls::SignatureScheme::ECDSA_NISTP256_SHA256,
            rustls::SignatureScheme::ECDSA_NISTP384_SHA384,
            rustls::SignatureScheme::ECDSA_NISTP521_SHA512,
            rustls::SignatureScheme::RSA_PSS_SHA256,
            rustls::SignatureScheme::RSA_PSS_SHA384,
            rustls::SignatureScheme::RSA_PSS_SHA512,
            rustls::SignatureScheme::ED25519,
            rustls::SignatureScheme::ED448,
        ]
    }
}

impl fmt::Debug for FerrionRustlsConnector {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("FerrionRustlsConnector").finish()
    }
}

impl fmt::Debug for FerrionRustlsTransport {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("FerrionRustlsTransport")
            .field("chained", &self.stream.sock.inner())
            .finish()
    }
}

pub fn connector() -> impl Connector<()> {
    ().chain(ConnectProxyConnector::default())
        .chain(TcpConnector::default())
        .chain(FerrionRustlsConnector::default())
}

pub fn new_agent(config: Config) -> Agent {
    Agent::with_parts(config, connector(), DefaultResolver::default())
}
