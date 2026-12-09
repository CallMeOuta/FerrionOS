use std::fmt;
use std::sync::Arc;

#[cfg(feature = "ureq-connector")]
pub mod ureq_connector;

use ml_kem::kem::{Decapsulate, Encapsulate, Kem};
use ml_kem::{Ciphertext, DecapsulationKey, EncapsulationKey, Key, KeyExport, MlKem768};
use rustls::client::{
    ClientSessionMemoryCache, ClientSessionStore, Tls12ClientSessionValue, Tls13ClientSessionValue,
};
use rustls::crypto::ring;
use rustls::crypto::{
    ActiveKeyExchange, CompletedKeyExchange, CryptoProvider, SharedSecret, SupportedKxGroup,
};
use rustls::ffdhe_groups::FfdheGroup;
use rustls::pki_types::ServerName;
use rustls::{Error, NamedGroup, PeerMisbehaved, ProtocolVersion};
use zeroize::Zeroize;

pub const MLKEM768_EK_LEN: usize = 1184;
pub const MLKEM768_CT_LEN: usize = 1088;
pub const MLKEM768_SS_LEN: usize = 32;
pub const X25519_PUBKEY_LEN: usize = 32;
pub const X25519_SS_LEN: usize = 32;
pub const CLIENT_SHARE_LEN: usize = MLKEM768_EK_LEN + X25519_PUBKEY_LEN;
pub const SERVER_SHARE_LEN: usize = MLKEM768_CT_LEN + X25519_PUBKEY_LEN;
pub const COMBINED_SS_LEN: usize = MLKEM768_SS_LEN + X25519_SS_LEN;
pub const CLIENT_SESSION_CACHE_CAPACITY: usize = 256;

#[derive(Debug)]
struct X25519MlKem768Group;

static X25519MLKEM768_GROUP: X25519MlKem768Group = X25519MlKem768Group;

struct ActiveX25519MlKem768 {
    dk: DecapsulationKey<MlKem768>,
    classical: Box<dyn ActiveKeyExchange>,
    combined_pub_key: Vec<u8>,
}

impl fmt::Debug for ActiveX25519MlKem768 {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ActiveX25519MlKem768")
            .field("group", &NamedGroup::X25519MLKEM768)
            .finish()
    }
}

fn combine_secrets(pq: &[u8], classical: &[u8]) -> Result<SharedSecret, Error> {
    if pq.len() != MLKEM768_SS_LEN || classical.len() != X25519_SS_LEN {
        return Err(Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare));
    }
    let mut combined = [0u8; COMBINED_SS_LEN];
    combined[..MLKEM768_SS_LEN].copy_from_slice(pq);
    combined[MLKEM768_SS_LEN..].copy_from_slice(classical);
    let secret = SharedSecret::from(&combined[..]);
    combined.zeroize();
    Ok(secret)
}

impl ActiveKeyExchange for ActiveX25519MlKem768 {
    fn complete(self: Box<Self>, peer_pub_key: &[u8]) -> Result<SharedSecret, Error> {
        if peer_pub_key.len() != SERVER_SHARE_LEN {
            return Err(Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare));
        }
        let (pq_ct, cl_pk) = peer_pub_key.split_at(MLKEM768_CT_LEN);
        let ct = Ciphertext::<MlKem768>::try_from(pq_ct)
            .map_err(|_| Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare))?;
        let cl_ss = self.classical.complete(cl_pk)?;
        let mut pq_ss = self.dk.decapsulate(&ct);
        let res = combine_secrets(pq_ss.as_slice(), cl_ss.secret_bytes());
        pq_ss.zeroize();
        res
    }

    fn hybrid_component(&self) -> Option<(NamedGroup, &[u8])> {
        Some((NamedGroup::X25519, self.classical.pub_key()))
    }

    fn complete_hybrid_component(
        self: Box<Self>,
        peer_pub_key: &[u8],
    ) -> Result<SharedSecret, Error> {
        self.classical.complete(peer_pub_key)
    }

    fn pub_key(&self) -> &[u8] {
        &self.combined_pub_key
    }

    fn ffdhe_group(&self) -> Option<FfdheGroup<'static>> {
        None
    }

    fn group(&self) -> NamedGroup {
        NamedGroup::X25519MLKEM768
    }
}

impl SupportedKxGroup for X25519MlKem768Group {
    fn start(&self) -> Result<Box<dyn ActiveKeyExchange>, Error> {
        let classical = ring::kx_group::X25519.start()?;
        if classical.pub_key().len() != X25519_PUBKEY_LEN {
            return Err(Error::General("unexpected X25519 public key length".into()));
        }
        let (dk, ek) = MlKem768::generate_keypair();
        let ek_bytes = ek.to_bytes();
        if ek_bytes.len() != MLKEM768_EK_LEN {
            return Err(Error::General(
                "unexpected ML-KEM-768 encapsulation key length".into(),
            ));
        }
        let mut combined_pub_key = Vec::with_capacity(CLIENT_SHARE_LEN);
        combined_pub_key.extend_from_slice(ek_bytes.as_slice());
        combined_pub_key.extend_from_slice(classical.pub_key());
        assert_eq!(combined_pub_key.len(), CLIENT_SHARE_LEN);
        Ok(Box::new(ActiveX25519MlKem768 {
            dk,
            classical,
            combined_pub_key,
        }))
    }

    fn start_and_complete(&self, client_share: &[u8]) -> Result<CompletedKeyExchange, Error> {
        if client_share.len() != CLIENT_SHARE_LEN {
            return Err(Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare));
        }
        let (pq_ek, cl_pk) = client_share.split_at(MLKEM768_EK_LEN);
        let ek_key = Key::<EncapsulationKey<MlKem768>>::try_from(pq_ek)
            .map_err(|_| Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare))?;
        let ek = EncapsulationKey::<MlKem768>::new(&ek_key)
            .map_err(|_| Error::PeerMisbehaved(PeerMisbehaved::InvalidKeyShare))?;
        let cl = ring::kx_group::X25519.start_and_complete(cl_pk)?;
        let (ct, mut pq_ss) = ek.encapsulate();
        let secret = combine_secrets(pq_ss.as_slice(), cl.secret.secret_bytes());
        pq_ss.zeroize();
        let secret = secret?;
        let mut pub_key = Vec::with_capacity(SERVER_SHARE_LEN);
        pub_key.extend_from_slice(ct.as_slice());
        pub_key.extend_from_slice(&cl.pub_key);
        assert_eq!(pub_key.len(), SERVER_SHARE_LEN);
        Ok(CompletedKeyExchange {
            group: NamedGroup::X25519MLKEM768,
            pub_key,
            secret,
        })
    }

    fn ffdhe_group(&self) -> Option<FfdheGroup<'static>> {
        None
    }

    fn name(&self) -> NamedGroup {
        NamedGroup::X25519MLKEM768
    }

    fn usable_for_version(&self, version: ProtocolVersion) -> bool {
        version == ProtocolVersion::TLSv1_3
    }
}

pub fn x25519_mlkem768() -> &'static dyn SupportedKxGroup {
    &X25519MLKEM768_GROUP
}

pub fn has_hardware_aes() -> bool {
    #[cfg(target_arch = "x86_64")]
    {
        std::is_x86_feature_detected!("aes") && std::is_x86_feature_detected!("pclmulqdq")
    }
    #[cfg(not(target_arch = "x86_64"))]
    {
        false
    }
}

fn build_provider(aes_first: bool) -> CryptoProvider {
    let mut base = ring::default_provider();
    base.cipher_suites = if aes_first {
        vec![
            ring::cipher_suite::TLS13_AES_256_GCM_SHA384,
            ring::cipher_suite::TLS13_CHACHA20_POLY1305_SHA256,
        ]
    } else {
        vec![
            ring::cipher_suite::TLS13_CHACHA20_POLY1305_SHA256,
            ring::cipher_suite::TLS13_AES_256_GCM_SHA384,
        ]
    };
    base.kx_groups = vec![
        x25519_mlkem768(),
        ring::kx_group::X25519,
        ring::kx_group::SECP256R1,
        ring::kx_group::SECP384R1,
    ];
    base
}

pub fn provider_with_aes_first(aes_first: bool) -> Arc<CryptoProvider> {
    Arc::new(build_provider(aes_first))
}

pub fn provider() -> Arc<CryptoProvider> {
    provider_with_aes_first(has_hardware_aes())
}

pub fn install_default() -> Result<(), Arc<CryptoProvider>> {
    build_provider(has_hardware_aes()).install_default()
}

#[derive(Debug)]
pub struct NoKxHintSessionStore {
    inner: ClientSessionMemoryCache,
}

impl NoKxHintSessionStore {
    pub fn new() -> Self {
        Self {
            inner: ClientSessionMemoryCache::new(CLIENT_SESSION_CACHE_CAPACITY),
        }
    }
}

impl Default for NoKxHintSessionStore {
    fn default() -> Self {
        Self::new()
    }
}

impl ClientSessionStore for NoKxHintSessionStore {
    fn set_kx_hint(&self, _server_name: ServerName<'static>, _group: NamedGroup) {}

    fn kx_hint(&self, _server_name: &ServerName<'_>) -> Option<NamedGroup> {
        None
    }

    fn set_tls12_session(
        &self,
        _server_name: ServerName<'static>,
        _value: Tls12ClientSessionValue,
    ) {
    }

    fn tls12_session(&self, _server_name: &ServerName<'_>) -> Option<Tls12ClientSessionValue> {
        None
    }

    fn remove_tls12_session(&self, _server_name: &ServerName<'static>) {}

    fn insert_tls13_ticket(
        &self,
        server_name: ServerName<'static>,
        value: Tls13ClientSessionValue,
    ) {
        self.inner.insert_tls13_ticket(server_name, value);
    }

    fn take_tls13_ticket(
        &self,
        server_name: &ServerName<'static>,
    ) -> Option<Tls13ClientSessionValue> {
        self.inner.take_tls13_ticket(server_name)
    }
}

pub fn session_store() -> Arc<dyn ClientSessionStore> {
    Arc::new(NoKxHintSessionStore::new())
}
