use std::collections::BTreeSet;
use std::fmt;
use std::fs;
use std::io::Read;
use std::path::Path;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

pub const TABLE_PATH: &str = "/usr/share/ferrion/ops.json";
pub const FORMAT_VERSION: u32 = 1;
pub const MAX_TABLE_BYTES: usize = 64 * 1024;
pub const MAX_OPERATIONS: usize = 256;
pub const MIN_ID_LEN: usize = 3;
pub const MAX_ID_LEN: usize = 64;
pub const MIN_DESC_LEN: usize = 8;
pub const MAX_DESC_LEN: usize = 160;
pub const MIN_NAME_LEN: usize = 1;
pub const MAX_NAME_LEN: usize = 64;
pub const MAX_AFFECTS_IDS: usize = 16;
pub const MAX_AFFECTS_SERVICES: usize = 16;
pub const MAX_CHECKS: usize = 16;
pub const MAX_CLI_VERBS: usize = 8;
pub const MAX_CLI_VERB_LEN: usize = 64;
pub const MAX_SCHEMA_DEPTH: usize = 8;
pub const MAX_SCHEMA_NODES: usize = 128;
pub const MAX_UNREGISTERED_VERBS: usize = 64;

pub const ALLOWED_SCHEMA_KEYWORDS: &[&str] = &[
    "type",
    "enum",
    "const",
    "oneOf",
    "minimum",
    "maximum",
    "minLength",
    "maxLength",
    "required",
    "properties",
    "additionalProperties",
    "default",
    "description",
];

pub const KNOWN_CHECKS: &[&str] = &[
    "audio.status",
    "network.default-route",
    "display.frame-presented",
    "display.person-keep",
];

pub const FORBIDDEN_AREAS: &[&str] = &[
    "ops",
    "broker-policy",
    "grants",
    "sheet",
    "settings-service",
    "update-keys",
    "record",
];

pub const FORBIDDEN_ID_PREFIXES: &[&str] = &[
    "ops.",
    "broker.",
    "grant.",
    "grants.",
    "sheet.",
    "settings-service.",
    "update-keys.",
    "record.",
];

pub const RISKY_AREAS: &[&str] = &[
    "security-policy",
    "boot",
    "disk-encryption",
    "accounts",
    "network-exposure",
    "update-channel",
    "broker-grants",
];

pub const ORDINARY_AREAS: &[&str] = &[
    "desktop", "display", "audio", "input", "locale", "timezone", "power", "network", "packages",
];

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct OpsError {
    pub code: &'static str,
    pub message: String,
}

impl OpsError {
    pub fn new(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
}

impl fmt::Display for OpsError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}: {}", self.code, self.message)
    }
}

impl std::error::Error for OpsError {}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum OpKind {
    Setting,
    Package,
    Service,
    Account,
    Release,
    Boot,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum OpEffect {
    Live,
    ServiceRestart,
    NewGeneration,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum OpRisk {
    Ordinary,
    Risky,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum OpBacking {
    FilesOnly,
    RuntimeOnly,
    SettingsService,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum CheckStatus {
    Planned,
    Active,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HealthCheck {
    pub id: String,
    pub status: CheckStatus,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct OpAffects {
    pub ids: Vec<String>,
    pub services: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Operation {
    pub id: String,
    pub kind: OpKind,
    pub description: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub key: Option<Value>,
    pub schema: Value,
    pub default: Value,
    pub owner: String,
    pub effect: OpEffect,
    pub affects: OpAffects,
    pub area: String,
    pub risk: OpRisk,
    pub checks: Vec<HealthCheck>,
    pub backing: OpBacking,
    pub cli_verbs: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct OperationTable {
    pub format: u32,
    pub operations: Vec<Operation>,
}

impl OperationTable {
    pub fn find(&self, id: &str) -> Option<&Operation> {
        self.operations.iter().find(|op| op.id == id)
    }
}

pub fn load_table(path: &Path) -> Result<OperationTable, OpsError> {
    let mut bytes = Vec::new();
    fs::File::open(path)
        .and_then(|file| {
            file.take(MAX_TABLE_BYTES as u64 + 1)
                .read_to_end(&mut bytes)
        })
        .map_err(|err| OpsError::new("io-error", err.to_string()))?;
    parse_table_bytes(&bytes)
}

pub fn parse_table_bytes(bytes: &[u8]) -> Result<OperationTable, OpsError> {
    if bytes.len() > MAX_TABLE_BYTES {
        return Err(OpsError::new(
            "too-large",
            format!("table exceeds {MAX_TABLE_BYTES} bytes"),
        ));
    }
    let text = std::str::from_utf8(bytes)
        .map_err(|_| OpsError::new("invalid-utf8", "operation table is not valid UTF-8"))?;
    parse_table_str(text)
}

fn parse_table_str(text: &str) -> Result<OperationTable, OpsError> {
    let table: OperationTable =
        serde_json::from_str(text).map_err(|err| OpsError::new("invalid-json", err.to_string()))?;
    validate_table(&table)?;
    Ok(table)
}

pub fn validate_table(table: &OperationTable) -> Result<(), OpsError> {
    assert!(MAX_OPERATIONS > 0);
    assert!(MAX_SCHEMA_DEPTH > 0);
    assert!(MAX_SCHEMA_NODES > 0);
    if table.format != FORMAT_VERSION {
        return Err(OpsError::new(
            "bad-format",
            format!(
                "unsupported format {}; expected {FORMAT_VERSION}",
                table.format
            ),
        ));
    }
    if table.operations.is_empty() {
        return Err(OpsError::new(
            "empty-table",
            "operation table contains no entries",
        ));
    }
    if table.operations.len() > MAX_OPERATIONS {
        return Err(OpsError::new(
            "too-many-ops",
            format!(
                "operation count {} exceeds limit {MAX_OPERATIONS}",
                table.operations.len()
            ),
        ));
    }

    let mut seen_ids = BTreeSet::new();
    let mut seen_verbs = BTreeSet::new();
    let mut prev_id: Option<&str> = None;

    for op in &table.operations {
        validate_operation(op, &mut seen_verbs)?;
        if !seen_ids.insert(op.id.as_str()) {
            return Err(OpsError::new(
                "duplicate-id",
                format!("duplicate operation id {}", op.id),
            ));
        }
        if let Some(prev) = prev_id
            && prev >= op.id.as_str()
        {
            return Err(OpsError::new(
                "unsorted-ops",
                format!("operations must be sorted by id ({} after {prev})", op.id),
            ));
        }
        prev_id = Some(op.id.as_str());
    }

    assert!(seen_ids.len() == table.operations.len());
    Ok(())
}

fn validate_operation(op: &Operation, seen_verbs: &mut BTreeSet<String>) -> Result<(), OpsError> {
    validate_op_id(&op.id)?;
    if op.id == "ops"
        || FORBIDDEN_ID_PREFIXES
            .iter()
            .any(|prefix| op.id.starts_with(prefix))
    {
        return Err(OpsError::new(
            "forbidden-op-id",
            format!("operation id {} targets a non-grantable surface", op.id),
        ));
    }
    if FORBIDDEN_AREAS.contains(&op.area.as_str()) {
        return Err(OpsError::new(
            "forbidden-op-id",
            format!("operation area {} is never grantable", op.area),
        ));
    }
    if op.owner == "ferrion-ops" {
        return Err(OpsError::new(
            "forbidden-op-id",
            "the operation table itself cannot be an operation owner",
        ));
    }
    validate_description(&op.description)?;
    validate_service_name(&op.owner, "invalid-owner")?;
    validate_area_and_risk(&op.area, op.risk)?;
    validate_affects(&op.id, &op.affects)?;
    validate_checks(&op.checks)?;
    validate_cli_verbs(&op.cli_verbs, seen_verbs)?;
    if let Some(key_schema) = &op.key {
        validate_schema(key_schema)?;
    }
    validate_schema(&op.schema)?;
    if !value_matches_schema(&op.default, &op.schema, 0) {
        return Err(OpsError::new(
            "invalid-default",
            format!("default for {} does not satisfy its schema", op.id),
        ));
    }
    Ok(())
}

fn validate_op_id(id: &str) -> Result<(), OpsError> {
    if id.len() < MIN_ID_LEN || id.len() > MAX_ID_LEN {
        return Err(OpsError::new(
            "invalid-id",
            format!("operation id length must be {MIN_ID_LEN}..={MAX_ID_LEN}"),
        ));
    }
    let mut parts = id.split('.');
    let Some(first) = parts.next() else {
        return Err(OpsError::new("invalid-id", "empty operation id"));
    };
    let mut segment_count = 1usize;
    if !valid_token(first) {
        return Err(OpsError::new(
            "invalid-id",
            format!("invalid first segment in operation id {id}"),
        ));
    }
    for segment in parts {
        segment_count += 1;
        if !valid_token(segment) {
            return Err(OpsError::new(
                "invalid-id",
                format!("invalid segment in operation id {id}"),
            ));
        }
    }
    if segment_count < 2 {
        return Err(OpsError::new(
            "invalid-id",
            format!("operation id {id} must be dotted (<area>.<name>)"),
        ));
    }
    Ok(())
}

fn valid_token(s: &str) -> bool {
    !s.is_empty()
        && s.bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
        && !s.starts_with('-')
        && !s.ends_with('-')
}

fn validate_description(desc: &str) -> Result<(), OpsError> {
    if desc.len() < MIN_DESC_LEN || desc.len() > MAX_DESC_LEN {
        return Err(OpsError::new(
            "invalid-description",
            format!("description length must be {MIN_DESC_LEN}..={MAX_DESC_LEN}"),
        ));
    }
    if desc.trim() != desc || desc.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Err(OpsError::new(
            "invalid-description",
            "description must be single-line plain text without leading or trailing space",
        ));
    }
    Ok(())
}

fn validate_service_name(name: &str, code: &'static str) -> Result<(), OpsError> {
    if name.len() < MIN_NAME_LEN || name.len() > MAX_NAME_LEN || !valid_token(name) {
        return Err(OpsError::new(code, format!("invalid service name {name}")));
    }
    Ok(())
}

fn validate_area_and_risk(area: &str, risk: OpRisk) -> Result<(), OpsError> {
    if RISKY_AREAS.contains(&area) {
        if risk != OpRisk::Risky {
            return Err(OpsError::new(
                "risk-mismatch",
                format!("area {area} must be marked risky"),
            ));
        }
        return Ok(());
    }
    if ORDINARY_AREAS.contains(&area) {
        return Ok(());
    }
    Err(OpsError::new(
        "invalid-area",
        format!("unknown area {area}"),
    ))
}

fn validate_affects(op_id: &str, affects: &OpAffects) -> Result<(), OpsError> {
    if affects.ids.len() > MAX_AFFECTS_IDS {
        return Err(OpsError::new(
            "too-many-affects",
            format!("affects.ids exceeds limit {MAX_AFFECTS_IDS}"),
        ));
    }
    if affects.services.len() > MAX_AFFECTS_SERVICES {
        return Err(OpsError::new(
            "too-many-affects",
            format!("affects.services exceeds limit {MAX_AFFECTS_SERVICES}"),
        ));
    }
    for id in &affects.ids {
        validate_op_id(id)?;
        if id == op_id {
            return Err(OpsError::new(
                "self-affecting-id",
                format!("operation {op_id} must not list itself in affects.ids"),
            ));
        }
    }
    for svc in &affects.services {
        validate_service_name(svc, "invalid-affects")?;
    }
    Ok(())
}

fn validate_checks(checks: &[HealthCheck]) -> Result<(), OpsError> {
    if checks.is_empty() {
        return Err(OpsError::new(
            "empty-checks",
            "every operation must declare at least one health check",
        ));
    }
    if checks.len() > MAX_CHECKS {
        return Err(OpsError::new(
            "too-many-checks",
            format!("health checks count exceeds limit {MAX_CHECKS}"),
        ));
    }
    let mut seen = BTreeSet::new();
    for check in checks {
        if !KNOWN_CHECKS.contains(&check.id.as_str()) {
            return Err(OpsError::new(
                "unknown-check",
                format!("unknown health check {}", check.id),
            ));
        }
        if !seen.insert(check.id.as_str()) {
            return Err(OpsError::new(
                "duplicate-check",
                format!("duplicate health check {}", check.id),
            ));
        }
    }
    Ok(())
}

fn validate_cli_verbs(verbs: &[String], seen_verbs: &mut BTreeSet<String>) -> Result<(), OpsError> {
    if verbs.len() > MAX_CLI_VERBS {
        return Err(OpsError::new(
            "too-many-verbs",
            format!("cli_verbs count exceeds limit {MAX_CLI_VERBS}"),
        ));
    }
    for verb in verbs {
        if verb.is_empty() || verb.len() > MAX_CLI_VERB_LEN || verb.trim() != verb {
            return Err(OpsError::new(
                "invalid-cli-verb",
                format!("invalid cli verb {verb:?}"),
            ));
        }
        let mut words = verb.split_whitespace();
        let Some(first) = words.next() else {
            return Err(OpsError::new("invalid-cli-verb", "empty cli verb"));
        };
        if first == "ops" {
            return Err(OpsError::new(
                "forbidden-cli-verb",
                format!("ops verb {verb:?} cannot be a mutating operation"),
            ));
        }
        let valid_word = |w: &str| {
            !w.is_empty()
                && w.bytes()
                    .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
        };
        if !valid_word(first) || !words.all(valid_word) {
            return Err(OpsError::new(
                "invalid-cli-verb",
                format!("invalid characters in cli verb {verb:?}"),
            ));
        }
        if !seen_verbs.insert(verb.clone()) {
            return Err(OpsError::new(
                "duplicate-cli-verb",
                format!("cli verb {verb:?} is mapped by more than one operation"),
            ));
        }
    }
    Ok(())
}

pub fn validate_schema(schema: &Value) -> Result<(), OpsError> {
    let mut nodes: usize = 0;
    validate_schema_node(schema, 0, &mut nodes)
}

fn validate_schema_node(schema: &Value, depth: usize, nodes: &mut usize) -> Result<(), OpsError> {
    if depth > MAX_SCHEMA_DEPTH {
        return Err(OpsError::new(
            "invalid-schema",
            format!("schema depth exceeds {MAX_SCHEMA_DEPTH}"),
        ));
    }
    *nodes += 1;
    if *nodes > MAX_SCHEMA_NODES {
        return Err(OpsError::new(
            "invalid-schema",
            format!("schema exceeds {MAX_SCHEMA_NODES} nodes"),
        ));
    }
    let Some(obj) = schema.as_object() else {
        return Err(OpsError::new(
            "invalid-schema",
            "schema must be a JSON object",
        ));
    };
    for key in obj.keys() {
        if !ALLOWED_SCHEMA_KEYWORDS.contains(&key.as_str()) {
            return Err(OpsError::new(
                "unsupported-schema-keyword",
                format!("unsupported schema keyword {key:?}"),
            ));
        }
    }
    if !schema_has_keyword(obj) {
        return Err(OpsError::new(
            "invalid-schema",
            "schema object must declare type, enum, const, or oneOf",
        ));
    }
    if let Some(t) = obj.get("type") {
        let Some(kind) = t.as_str() else {
            return Err(OpsError::new("invalid-schema", "type must be a string"));
        };
        if !matches!(
            kind,
            "integer" | "number" | "string" | "boolean" | "object" | "array"
        ) {
            return Err(OpsError::new(
                "invalid-schema",
                format!("unsupported schema type {kind:?}"),
            ));
        }
    }
    if let Some(opts) = obj.get("enum") {
        let Some(arr) = opts.as_array() else {
            return Err(OpsError::new("invalid-schema", "enum must be an array"));
        };
        if arr.is_empty() {
            return Err(OpsError::new("invalid-schema", "enum must not be empty"));
        }
        count_json_nodes(opts, depth + 1, nodes)?;
    }
    if let Some(c) = obj.get("const") {
        count_json_nodes(c, depth + 1, nodes)?;
    }
    if let Some(d) = obj.get("default") {
        count_json_nodes(d, depth + 1, nodes)?;
    }
    if let Some(desc) = obj.get("description") {
        if !desc.is_string() {
            return Err(OpsError::new(
                "invalid-schema",
                "schema description must be a string",
            ));
        }
    }
    if let Some(min) = obj.get("minimum") {
        if !min.as_f64().is_some_and(f64::is_finite) {
            return Err(OpsError::new(
                "invalid-schema",
                "minimum must be a finite number",
            ));
        }
    }
    if let Some(max) = obj.get("maximum") {
        if !max.as_f64().is_some_and(f64::is_finite) {
            return Err(OpsError::new(
                "invalid-schema",
                "maximum must be a finite number",
            ));
        }
    }
    if let (Some(min), Some(max)) = (
        obj.get("minimum").and_then(Value::as_f64),
        obj.get("maximum").and_then(Value::as_f64),
    ) && min > max
    {
        return Err(OpsError::new(
            "invalid-schema",
            "minimum must not exceed maximum",
        ));
    }
    if let Some(min) = obj.get("minLength") {
        if min.as_u64().is_none() {
            return Err(OpsError::new(
                "invalid-schema",
                "minLength must be a non-negative integer",
            ));
        }
    }
    if let Some(max) = obj.get("maxLength") {
        if max.as_u64().is_none() {
            return Err(OpsError::new(
                "invalid-schema",
                "maxLength must be a non-negative integer",
            ));
        }
    }
    if let (Some(min), Some(max)) = (
        obj.get("minLength").and_then(Value::as_u64),
        obj.get("maxLength").and_then(Value::as_u64),
    ) && min > max
    {
        return Err(OpsError::new(
            "invalid-schema",
            "minLength must not exceed maxLength",
        ));
    }
    if let Some(req) = obj.get("required") {
        let Some(arr) = req.as_array() else {
            return Err(OpsError::new(
                "invalid-schema",
                "required must be an array of strings",
            ));
        };
        for item in arr {
            if !item.is_string() {
                return Err(OpsError::new(
                    "invalid-schema",
                    "required entries must be strings",
                ));
            }
        }
        count_json_nodes(req, depth + 1, nodes)?;
    }
    if let Some(add) = obj.get("additionalProperties") {
        if !add.is_boolean() {
            return Err(OpsError::new(
                "invalid-schema",
                "additionalProperties must be a boolean",
            ));
        }
    }
    if let Some(one_of) = obj.get("oneOf") {
        let Some(branches) = one_of.as_array() else {
            return Err(OpsError::new("invalid-schema", "oneOf must be an array"));
        };
        if branches.is_empty() {
            return Err(OpsError::new("invalid-schema", "oneOf must not be empty"));
        }
        for branch in branches {
            validate_schema_node(branch, depth + 1, nodes)?;
        }
    }
    if let Some(props) = obj.get("properties") {
        let Some(map) = props.as_object() else {
            return Err(OpsError::new(
                "invalid-schema",
                "properties must be an object",
            ));
        };
        for prop_schema in map.values() {
            validate_schema_node(prop_schema, depth + 1, nodes)?;
        }
    }
    Ok(())
}

fn count_json_nodes(value: &Value, depth: usize, nodes: &mut usize) -> Result<(), OpsError> {
    let mut stack = vec![(value, depth)];
    while let Some((node, d)) = stack.pop() {
        if d > MAX_SCHEMA_DEPTH {
            return Err(OpsError::new(
                "invalid-schema",
                format!("schema depth exceeds {MAX_SCHEMA_DEPTH}"),
            ));
        }
        *nodes += 1;
        if *nodes > MAX_SCHEMA_NODES {
            return Err(OpsError::new(
                "invalid-schema",
                format!("schema exceeds {MAX_SCHEMA_NODES} nodes"),
            ));
        }
        match node {
            Value::Array(items) => {
                for item in items {
                    stack.push((item, d + 1));
                }
            }
            Value::Object(map) => {
                for val in map.values() {
                    stack.push((val, d + 1));
                }
            }
            _ => {}
        }
    }
    Ok(())
}

fn schema_has_keyword(obj: &Map<String, Value>) -> bool {
    obj.contains_key("type")
        || obj.contains_key("enum")
        || obj.contains_key("const")
        || obj.contains_key("oneOf")
}

pub fn value_matches_schema(value: &Value, schema: &Value, depth: usize) -> bool {
    if depth > MAX_SCHEMA_DEPTH {
        return false;
    }
    let Some(obj) = schema.as_object() else {
        return false;
    };
    if let Some(expected) = obj.get("const") {
        return value == expected;
    }
    if let Some(Value::Array(options)) = obj.get("enum") {
        if !options.iter().any(|opt| opt == value) {
            return false;
        }
    }
    if let Some(Value::Array(branches)) = obj.get("oneOf") {
        let matches = branches
            .iter()
            .filter(|branch| value_matches_schema(value, branch, depth + 1))
            .count();
        if matches != 1 {
            return false;
        }
    }
    if let Some(Value::String(kind)) = obj.get("type") {
        match kind.as_str() {
            "integer" => {
                let Some(num) = value.as_i64() else {
                    return false;
                };
                if let Some(min) = obj.get("minimum").and_then(Value::as_f64)
                    && (num as f64) < min
                {
                    return false;
                }
                if let Some(max) = obj.get("maximum").and_then(Value::as_f64)
                    && (num as f64) > max
                {
                    return false;
                }
            }
            "number" => {
                let Some(num) = value.as_f64() else {
                    return false;
                };
                if !num.is_finite() {
                    return false;
                }
                if let Some(min) = obj.get("minimum").and_then(Value::as_f64)
                    && num < min
                {
                    return false;
                }
                if let Some(max) = obj.get("maximum").and_then(Value::as_f64)
                    && num > max
                {
                    return false;
                }
            }
            "string" => {
                let Some(text) = value.as_str() else {
                    return false;
                };
                let len = text.chars().count();
                if let Some(min) = obj.get("minLength").and_then(Value::as_u64)
                    && (len as u64) < min
                {
                    return false;
                }
                if let Some(max) = obj.get("maxLength").and_then(Value::as_u64)
                    && (len as u64) > max
                {
                    return false;
                }
            }
            "boolean" => {
                if !value.is_boolean() {
                    return false;
                }
            }
            "object" => {
                let Some(map) = value.as_object() else {
                    return false;
                };
                if let Some(Value::Array(req)) = obj.get("required") {
                    for key in req {
                        let Some(k) = key.as_str() else {
                            return false;
                        };
                        if !map.contains_key(k) {
                            return false;
                        }
                    }
                }
                let props = obj.get("properties").and_then(Value::as_object);
                let forbid_extra =
                    obj.get("additionalProperties").and_then(Value::as_bool) == Some(false);
                for (k, v) in map {
                    if let Some(prop_schema) = props.and_then(|p| p.get(k)) {
                        if !value_matches_schema(v, prop_schema, depth + 1) {
                            return false;
                        }
                    } else if forbid_extra {
                        return false;
                    }
                }
            }
            "array" => {
                if !value.is_array() {
                    return false;
                }
            }
            _ => return false,
        }
    }
    true
}
