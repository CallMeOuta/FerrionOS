// SPDX-License-Identifier: MIT
pub const EDID_BASE_BLOCK_SIZE: usize = 128;
pub const MAX_EDID_BLOB_BYTES: usize = EDID_BASE_BLOCK_SIZE * 9;

const EDID_HEADER: [u8; 8] = [0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00];
const BASE_DESCRIPTOR_START: usize = 54;
const DESCRIPTOR_LEN: usize = 18;
const DESCRIPTOR_COUNT: usize = 4;
const TAG_MONITOR_NAME: u8 = 0xFC;
const TAG_SERIAL_STRING: u8 = 0xFF;
const TEXT_OFFSET: usize = 5;
const TEXT_LEN: usize = 13;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct EdidIdentity {
    pub make: Option<String>,
    pub model: Option<String>,
    pub serial: Option<String>,
}

impl EdidIdentity {
    pub fn has_any(&self) -> bool {
        self.make.is_some() || self.model.is_some() || self.serial.is_some()
    }

    pub fn format_make_model_serial(&self) -> Option<String> {
        if !self.has_any() {
            return None;
        }
        let make = self.make.as_deref().unwrap_or("Unknown");
        let model = self.model.as_deref().unwrap_or("Unknown");
        let serial = self.serial.as_deref().unwrap_or("Unknown");
        Some(format!("{make} {model} {serial}"))
    }
}

fn decode_edid_text(bytes: &[u8]) -> Option<String> {
    assert_eq!(bytes.len(), TEXT_LEN);
    let mut out = String::with_capacity(TEXT_LEN);
    for &byte in bytes {
        if byte == b'\n' || byte == 0 {
            break;
        }
        if !(0x20..=0x7E).contains(&byte) {
            return None;
        }
        out.push(byte as char);
    }
    let trimmed = out.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_owned())
    }
}

fn decode_pnp_make(hi: u8, lo: u8) -> Option<String> {
    let raw = u16::from_be_bytes([hi, lo]);
    let letters = [(raw >> 10) & 0x1F, (raw >> 5) & 0x1F, raw & 0x1F];
    let mut make = String::with_capacity(3);
    for value in letters {
        if !(1..=26).contains(&value) {
            return None;
        }
        make.push((value as u8 + b'@') as char);
    }
    Some(make)
}

pub fn parse_edid_identity(blob: &[u8]) -> EdidIdentity {
    if blob.len() < EDID_BASE_BLOCK_SIZE
        || blob.len() > MAX_EDID_BLOB_BYTES
        || blob.len() % EDID_BASE_BLOCK_SIZE != 0
    {
        return EdidIdentity::default();
    }
    let base = &blob[..EDID_BASE_BLOCK_SIZE];
    if base[..EDID_HEADER.len()] != EDID_HEADER {
        return EdidIdentity::default();
    }
    let checksum = base.iter().fold(0u8, |acc, &byte| acc.wrapping_add(byte));
    if checksum != 0 {
        return EdidIdentity::default();
    }

    let make = decode_pnp_make(base[8], base[9]);
    let mut model = None;
    let mut serial = None;
    for index in 0..DESCRIPTOR_COUNT {
        let start = BASE_DESCRIPTOR_START + index * DESCRIPTOR_LEN;
        let desc = &base[start..start + DESCRIPTOR_LEN];
        if desc[0] == 0 && desc[1] == 0 && desc[2] == 0 {
            let text_slice = &desc[TEXT_OFFSET..TEXT_OFFSET + TEXT_LEN];
            if desc[3] == TAG_MONITOR_NAME && model.is_none() {
                model = decode_edid_text(text_slice);
            } else if desc[3] == TAG_SERIAL_STRING && serial.is_none() {
                serial = decode_edid_text(text_slice);
            }
        }
    }
    if serial.is_none() {
        let numeric = u32::from_le_bytes([base[12], base[13], base[14], base[15]]);
        if numeric != 0 {
            serial = Some(numeric.to_string());
        }
    }
    EdidIdentity {
        make,
        model,
        serial,
    }
}
