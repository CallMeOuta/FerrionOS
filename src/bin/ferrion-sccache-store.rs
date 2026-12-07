use std::collections::{HashMap, VecDeque};
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufRead, BufReader, ErrorKind, Read, Seek, SeekFrom, Write};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const MAX_DATA_WORKERS: usize = 32;
const MAX_HEALTH_WORKERS: usize = 8;
const MAX_PENDING_CONNS: usize = 128;
const MAX_HEALTH_PENDING_CONNS: usize = 32;
const MAX_KEEPALIVE_REQUESTS: usize = 1024;
const MAX_REQUEST_LINE_BYTES: usize = 2048;
const MAX_HEADER_BYTES: usize = 16 * 1024;
const MAX_HEADERS: usize = 64;
const MAX_PATH_BYTES: usize = 256;
const MAX_PATH_DEPTH: usize = 6;
const MAX_OBJECT_BYTES: u64 = 512 * 1024 * 1024;
const MAX_PROPFIND_BODY_BYTES: u64 = 4096;
const MAX_TOKEN_BYTES: usize = 256;
const MAX_INDEX_ENTRIES: usize = 2_000_000;
const MAX_INDEX_DEPTH: usize = 8;
const MAX_EVICT_STEPS: usize = 65_536;
const IO_CHUNK_BYTES: usize = 64 * 1024;
const DATA_IO_TIMEOUT: Duration = Duration::from_secs(10);
const HEALTH_IO_TIMEOUT: Duration = Duration::from_secs(2);
const DEFAULT_MAX_BYTES: u64 = 40 * 1024 * 1024 * 1024;
const EXIT_ADDR_IN_USE: u8 = 98;

struct EntryMeta {
    size: u64,
    last_used: u64,
}

struct StoreIndex {
    entries_root: PathBuf,
    max_bytes: u64,
    total_bytes: u64,
    clock: u64,
    entries: HashMap<String, EntryMeta>,
    in_flight: HashMap<String, usize>,
}

impl StoreIndex {
    fn load(entries_root: PathBuf, max_bytes: u64, read_only: bool) -> io::Result<(Self, u64)> {
        assert!(max_bytes > 0);
        if !read_only {
            fs::create_dir_all(&entries_root)?;
        }
        let started = Instant::now();
        let mut collected: Vec<(u64, String, u64)> = Vec::new();
        let mut stack: Vec<(PathBuf, usize)> = if entries_root.exists() {
            vec![(entries_root.clone(), 0)]
        } else {
            Vec::new()
        };
        while let Some((dir, depth)) = stack.pop() {
            if depth > MAX_INDEX_DEPTH {
                return Err(io::Error::other(format!(
                    "store directory depth exceeded bound {}",
                    MAX_INDEX_DEPTH
                )));
            }
            for item in fs::read_dir(&dir)? {
                let entry = item?;
                let path = entry.path();
                let meta = fs::symlink_metadata(&path)?;
                if meta.file_type().is_symlink() {
                    continue;
                }
                if meta.is_dir() {
                    stack.push((path, depth + 1));
                    continue;
                }
                if !meta.is_file() {
                    continue;
                }
                let name = entry.file_name();
                let name_str = name.to_string_lossy();
                if name_str.starts_with(".tmp.") {
                    if !read_only {
                        let _ = fs::remove_file(&path);
                    }
                    continue;
                }
                if collected.len() >= MAX_INDEX_ENTRIES {
                    return Err(io::Error::other(format!(
                        "store entry count exceeded bound {}",
                        MAX_INDEX_ENTRIES
                    )));
                }
                let rel = path
                    .strip_prefix(&entries_root)
                    .map_err(|_| io::Error::other("strip_prefix failed"))?
                    .to_string_lossy()
                    .replace('\\', "/");
                let mtime = meta
                    .modified()
                    .ok()
                    .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                    .map(|d| d.as_secs())
                    .unwrap_or(0);
                collected.push((mtime, rel, meta.len()));
            }
        }
        collected.sort_by_key(|(mtime, _, _)| *mtime);
        let mut store = Self {
            entries_root,
            max_bytes,
            total_bytes: 0,
            clock: 0,
            entries: HashMap::with_capacity(collected.len()),
            in_flight: HashMap::new(),
        };
        for (_, rel, size) in collected {
            if !read_only && size > store.max_bytes {
                let _ = fs::remove_file(store.entry_path(&rel));
                continue;
            }
            store.clock += 1;
            let tick = store.clock;
            store.entries.insert(
                rel,
                EntryMeta {
                    size,
                    last_used: tick,
                },
            );
            store.total_bytes = store
                .total_bytes
                .checked_add(size)
                .expect("store byte overflow");
        }
        if !read_only {
            store.evict_to_cap();
        }
        store.assert_invariants();
        let elapsed_ms = started.elapsed().as_millis() as u64;
        Ok((store, elapsed_ms))
    }

    fn new(entries_root: PathBuf, max_bytes: u64) -> io::Result<(Self, u64)> {
        Self::load(entries_root, max_bytes, false)
    }

    fn scan_readonly(entries_root: PathBuf) -> io::Result<(Self, u64)> {
        Self::load(entries_root, u64::MAX, true)
    }

    fn entry_path(&self, rel: &str) -> PathBuf {
        self.entries_root.join(rel)
    }

    fn assert_invariants(&self) {
        assert!(self.entries.len() <= MAX_INDEX_ENTRIES);
        assert!(self.in_flight.len() <= self.entries.len() + MAX_DATA_WORKERS + 1);
    }

    fn evict_to_cap(&mut self) {
        let mut steps = 0usize;
        while (self.total_bytes > self.max_bytes || self.entries.len() > MAX_INDEX_ENTRIES)
            && steps < MAX_EVICT_STEPS
        {
            steps += 1;
            let victim = self
                .entries
                .iter()
                .filter(|(k, _)| self.in_flight.get(*k).copied().unwrap_or(0) == 0)
                .min_by_key(|(_, meta)| meta.last_used)
                .map(|(k, _)| k.clone());
            let Some(key) = victim else {
                break;
            };
            if let Some(meta) = self.entries.remove(&key) {
                self.total_bytes = self.total_bytes.saturating_sub(meta.size);
                let _ = fs::remove_file(self.entry_path(&key));
            }
        }
    }

    fn ensure_slot(&mut self) -> bool {
        if self.entries.len() < MAX_INDEX_ENTRIES {
            return true;
        }
        let victim = self
            .entries
            .iter()
            .filter(|(k, _)| self.in_flight.get(*k).copied().unwrap_or(0) == 0)
            .min_by_key(|(_, meta)| meta.last_used)
            .map(|(k, _)| k.clone());
        let Some(key) = victim else {
            return false;
        };
        if let Some(meta) = self.entries.remove(&key) {
            self.total_bytes = self.total_bytes.saturating_sub(meta.size);
            let _ = fs::remove_file(self.entry_path(&key));
        }
        self.entries.len() < MAX_INDEX_ENTRIES
    }

    fn pin_and_touch(&mut self, rel: &str) -> Option<(PathBuf, u64)> {
        let meta = self.entries.get_mut(rel)?;
        self.clock += 1;
        meta.last_used = self.clock;
        let size = meta.size;
        *self.in_flight.entry(rel.to_string()).or_insert(0) += 1;
        Some((self.entry_path(rel), size))
    }

    fn unpin(&mut self, rel: &str) {
        if let Some(count) = self.in_flight.get_mut(rel) {
            assert!(*count > 0);
            *count -= 1;
            if *count == 0 {
                self.in_flight.remove(rel);
            }
        }
    }

    fn existing_size(&self, rel: &str) -> Option<u64> {
        self.entries.get(rel).map(|m| m.size)
    }

    fn commit_write_once(
        &mut self,
        rel: String,
        size: u64,
        tmp_path: &Path,
    ) -> io::Result<Option<u64>> {
        assert!(size <= self.max_bytes);
        if let Some(old) = self.entries.get(&rel) {
            let _ = fs::remove_file(tmp_path);
            return Ok(Some(old.size));
        }
        if !self.ensure_slot() {
            let _ = fs::remove_file(tmp_path);
            return Err(io::Error::other("store entry limit reached"));
        }
        let dest = self.entry_path(&rel);
        match fs::hard_link(tmp_path, &dest) {
            Ok(()) => {
                let _ = fs::remove_file(tmp_path);
            }
            Err(e) if e.kind() == ErrorKind::AlreadyExists => {
                let _ = fs::remove_file(tmp_path);
                let stored = fs::metadata(&dest).map(|m| m.len()).unwrap_or(size);
                self.clock += 1;
                let tick = self.clock;
                self.entries.insert(
                    rel,
                    EntryMeta {
                        size: stored,
                        last_used: tick,
                    },
                );
                self.total_bytes = self
                    .total_bytes
                    .checked_add(stored)
                    .expect("store byte overflow");
                self.evict_to_cap();
                self.assert_invariants();
                return Ok(Some(stored));
            }
            Err(e) => {
                let _ = fs::remove_file(tmp_path);
                return Err(e);
            }
        }
        self.clock += 1;
        let tick = self.clock;
        self.entries.insert(
            rel,
            EntryMeta {
                size,
                last_used: tick,
            },
        );
        self.total_bytes = self
            .total_bytes
            .checked_add(size)
            .expect("store byte overflow");
        self.evict_to_cap();
        self.assert_invariants();
        Ok(None)
    }

    fn remove_missing(&mut self, rel: &str) {
        if let Some(old) = self.entries.remove(rel) {
            self.total_bytes = self.total_bytes.saturating_sub(old.size);
        }
    }
}

struct PinGuard {
    index: Arc<Mutex<StoreIndex>>,
    rel: String,
}

impl Drop for PinGuard {
    fn drop(&mut self) {
        if let Ok(mut guard) = self.index.lock() {
            guard.unpin(&self.rel);
        }
    }
}

struct SharedState {
    index: Arc<Mutex<StoreIndex>>,
    entries_root: PathBuf,
    max_bytes: u64,
    token: Vec<u8>,
    nonce: String,
    tmp_seq: AtomicU64,
}

struct ConnQueue {
    inner: Mutex<VecDeque<TcpStream>>,
    ready: Condvar,
    limit: usize,
}

impl ConnQueue {
    fn new(limit: usize) -> Self {
        assert!(limit > 0);
        Self {
            inner: Mutex::new(VecDeque::with_capacity(limit)),
            ready: Condvar::new(),
            limit,
        }
    }

    fn try_push(&self, stream: TcpStream) -> Result<(), TcpStream> {
        let mut q = self.inner.lock().unwrap();
        if q.len() >= self.limit {
            return Err(stream);
        }
        q.push_back(stream);
        self.ready.notify_one();
        Ok(())
    }

    fn pop(&self) -> TcpStream {
        let mut q = self.inner.lock().unwrap();
        loop {
            if let Some(stream) = q.pop_front() {
                return stream;
            }
            q = self.ready.wait(q).unwrap();
        }
    }
}

fn constant_time_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff: u8 = 0;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

fn drain_exact<R: Read>(reader: &mut R, mut remaining: u64, buf: &mut [u8]) -> bool {
    while remaining > 0 {
        let want = (remaining as usize).min(buf.len());
        match reader.read(&mut buf[..want]) {
            Ok(0) => return false,
            Ok(n) => remaining -= n as u64,
            Err(_) => return false,
        }
    }
    true
}

fn read_bounded_line<R: BufRead>(
    reader: &mut R,
    max_len: usize,
    out: &mut String,
) -> io::Result<Option<usize>> {
    out.clear();
    let mut total = 0usize;
    loop {
        let buf = reader.fill_buf()?;
        if buf.is_empty() {
            if total == 0 {
                return Ok(None);
            }
            return Err(io::Error::new(ErrorKind::UnexpectedEof, "truncated header"));
        }
        let mut newline_idx = None;
        for (i, &b) in buf.iter().enumerate() {
            if b == b'\n' {
                newline_idx = Some(i);
                break;
            }
        }
        let take = match newline_idx {
            Some(idx) => idx + 1,
            None => buf.len(),
        };
        if total + take > max_len {
            return Err(io::Error::new(ErrorKind::InvalidData, "line too long"));
        }
        let chunk = std::str::from_utf8(&buf[..take])
            .map_err(|_| io::Error::new(ErrorKind::InvalidData, "non-utf8 header"))?;
        out.push_str(chunk);
        total += take;
        reader.consume(take);
        if newline_idx.is_some() {
            return Ok(Some(total));
        }
    }
}

struct ParsedRequest {
    method: String,
    target: String,
    http_1_1: bool,
    keep_alive: bool,
    auth_bearer: Option<String>,
    content_length: Option<u64>,
    has_transfer_encoding: bool,
    range: Option<String>,
    depth: Option<String>,
    bad_content_length: bool,
    expect_100_continue: bool,
}

enum ParseError {
    Eof,
    BadRequest,
    UriTooLong,
    HeadersTooLarge,
}

fn parse_request<R: BufRead>(reader: &mut R) -> Result<ParsedRequest, ParseError> {
    let mut line = String::new();
    match read_bounded_line(reader, MAX_REQUEST_LINE_BYTES, &mut line) {
        Ok(None) => return Err(ParseError::Eof),
        Ok(Some(_)) => {}
        Err(e) if e.kind() == ErrorKind::InvalidData => return Err(ParseError::UriTooLong),
        Err(_) => return Err(ParseError::Eof),
    }
    let (method, target, http_1_1) = {
        let trimmed = line.trim_end_matches(['\r', '\n']);
        let mut parts = trimmed.split(' ');
        let method = parts.next().ok_or(ParseError::BadRequest)?;
        let target = parts.next().ok_or(ParseError::BadRequest)?;
        let version = parts.next().ok_or(ParseError::BadRequest)?;
        if parts.next().is_some() || method.is_empty() || target.is_empty() {
            return Err(ParseError::BadRequest);
        }
        let http_1_1 = match version {
            "HTTP/1.1" => true,
            "HTTP/1.0" => false,
            _ => return Err(ParseError::BadRequest),
        };
        (method.to_string(), target.to_string(), http_1_1)
    };

    let mut header_bytes = 0usize;
    let mut header_count = 0usize;
    let mut connection_close = false;
    let mut connection_keep_alive = false;
    let mut auth_bearer = None;
    let mut content_length: Option<u64> = None;
    let mut bad_content_length = false;
    let mut has_transfer_encoding = false;
    let mut range = None;
    let mut depth = None;
    let mut expect_100_continue = false;

    loop {
        match read_bounded_line(reader, MAX_HEADER_BYTES, &mut line) {
            Ok(None) => return Err(ParseError::BadRequest),
            Ok(Some(n)) => {
                header_bytes += n;
                if header_bytes > MAX_HEADER_BYTES {
                    return Err(ParseError::HeadersTooLarge);
                }
            }
            Err(e) if e.kind() == ErrorKind::InvalidData => {
                return Err(ParseError::HeadersTooLarge);
            }
            Err(_) => return Err(ParseError::BadRequest),
        }
        let hline = line.trim_end_matches(['\r', '\n']);
        if hline.is_empty() {
            break;
        }
        header_count += 1;
        if header_count > MAX_HEADERS {
            return Err(ParseError::HeadersTooLarge);
        }
        let Some((name, val)) = hline.split_once(':') else {
            return Err(ParseError::BadRequest);
        };
        let lname = name.trim().to_ascii_lowercase();
        let val = val.trim();
        match lname.as_str() {
            "connection" => {
                for tok in val.split(',') {
                    let t = tok.trim().to_ascii_lowercase();
                    if t == "close" {
                        connection_close = true;
                    } else if t == "keep-alive" {
                        connection_keep_alive = true;
                    }
                }
            }
            "authorization" => {
                if let Some(rest) = val.strip_prefix("Bearer ") {
                    auth_bearer = Some(rest.to_string());
                }
            }
            "content-length" => match val.parse::<u64>() {
                Ok(n) => {
                    if let Some(prev) = content_length {
                        if prev != n {
                            bad_content_length = true;
                        }
                    } else {
                        content_length = Some(n);
                    }
                }
                Err(_) => bad_content_length = true,
            },
            "transfer-encoding" => {
                has_transfer_encoding = true;
            }
            "range" => {
                range = Some(val.to_string());
            }
            "depth" => {
                depth = Some(val.to_string());
            }
            "expect" => {
                if val.eq_ignore_ascii_case("100-continue") {
                    expect_100_continue = true;
                }
            }
            _ => {}
        }
    }

    let keep_alive = if http_1_1 {
        !connection_close
    } else {
        connection_keep_alive && !connection_close
    };

    Ok(ParsedRequest {
        method,
        target,
        http_1_1,
        keep_alive,
        auth_bearer,
        content_length,
        has_transfer_encoding,
        range,
        depth,
        bad_content_length,
        expect_100_continue,
    })
}

fn validate_rel_path(target: &str, allow_trailing_slash: bool) -> Option<String> {
    if !target.starts_with('/') || target.len() > MAX_PATH_BYTES || target.contains('?') {
        return None;
    }
    let raw = target.strip_prefix('/')?;
    let trimmed = if allow_trailing_slash {
        raw.trim_end_matches('/')
    } else {
        raw
    };
    if trimmed.is_empty() {
        return if allow_trailing_slash {
            Some(String::new())
        } else {
            None
        };
    }
    let mut segments = Vec::new();
    for seg in trimmed.split('/') {
        if seg.is_empty() || seg == "." || seg == ".." {
            return None;
        }
        if segments.len() >= MAX_PATH_DEPTH {
            return None;
        }
        if seg == ".sccache_check" {
            if !segments.is_empty() {
                return None;
            }
            segments.push(seg);
            continue;
        }
        if !seg
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
        {
            return None;
        }
        segments.push(seg);
    }
    if segments.len() > 1 && segments[0] == ".sccache_check" {
        return None;
    }
    Some(segments.join("/"))
}

fn write_simple_response(
    stream: &mut TcpStream,
    status: &str,
    keep_alive: bool,
    extra_headers: &[(&str, &str)],
    content_length: u64,
) -> io::Result<()> {
    let conn = if keep_alive { "keep-alive" } else { "close" };
    let mut hdr = format!(
        "HTTP/1.1 {}\r\nContent-Length: {}\r\nConnection: {}\r\n",
        status, content_length, conn
    );
    for (k, v) in extra_headers {
        hdr.push_str(k);
        hdr.push_str(": ");
        hdr.push_str(v);
        hdr.push_str("\r\n");
    }
    hdr.push_str("\r\n");
    stream.write_all(hdr.as_bytes())
}

fn parse_byte_range(header: &str, file_size: u64) -> Option<(u64, u64)> {
    let spec = header.strip_prefix("bytes=")?;
    if spec.contains(',') {
        return None;
    }
    let (start_s, end_s) = spec.split_once('-')?;
    if start_s.is_empty() {
        let suffix: u64 = end_s.parse().ok()?;
        if suffix == 0 || file_size == 0 {
            return None;
        }
        let start = file_size.saturating_sub(suffix);
        return Some((start, file_size - 1));
    }
    let start: u64 = start_s.parse().ok()?;
    if start >= file_size {
        return None;
    }
    let end = if end_s.is_empty() {
        file_size - 1
    } else {
        end_s.parse::<u64>().ok()?.min(file_size - 1)
    };
    if end < start {
        return None;
    }
    Some((start, end))
}

fn handle_health_conn(stream: TcpStream, token: &[u8], nonce: &str) {
    let _ = stream.set_read_timeout(Some(HEALTH_IO_TIMEOUT));
    let _ = stream.set_write_timeout(Some(HEALTH_IO_TIMEOUT));
    let mut writer = match stream.try_clone() {
        Ok(s) => s,
        Err(_) => return,
    };
    let mut reader = BufReader::with_capacity(4096, stream);
    for _ in 0..MAX_KEEPALIVE_REQUESTS {
        let req = match parse_request(&mut reader) {
            Ok(r) => r,
            Err(ParseError::Eof) => return,
            Err(ParseError::BadRequest) => {
                let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                return;
            }
            Err(ParseError::UriTooLong) => {
                let _ = write_simple_response(&mut writer, "414 URI Too Long", false, &[], 0);
                return;
            }
            Err(ParseError::HeadersTooLarge) => {
                let _ = write_simple_response(
                    &mut writer,
                    "431 Request Header Fields Too Large",
                    false,
                    &[],
                    0,
                );
                return;
            }
        };
        let keep_alive = req.keep_alive && req.http_1_1;
        let authed = req
            .auth_bearer
            .as_deref()
            .is_some_and(|b| constant_time_eq(b.as_bytes(), token));
        if !authed {
            let _ = write_simple_response(&mut writer, "401 Unauthorized", false, &[], 0);
            return;
        }
        if req.method != "HEAD" {
            let _ = write_simple_response(
                &mut writer,
                "405 Method Not Allowed",
                keep_alive,
                &[("Allow", "HEAD")],
                0,
            );
        } else if req.target != "/.sccache_check" {
            let _ = write_simple_response(&mut writer, "404 Not Found", keep_alive, &[], 0);
        } else {
            let _ = write_simple_response(
                &mut writer,
                "200 OK",
                keep_alive,
                &[("X-Ferrion-Store-Nonce", nonce)],
                0,
            );
        }
        let _ = writer.flush();
        if !keep_alive {
            return;
        }
    }
}

fn handle_data_conn(stream: TcpStream, state: &SharedState) {
    let _ = stream.set_read_timeout(Some(DATA_IO_TIMEOUT));
    let _ = stream.set_write_timeout(Some(DATA_IO_TIMEOUT));
    let mut writer = match stream.try_clone() {
        Ok(s) => s,
        Err(_) => return,
    };
    let mut reader = BufReader::with_capacity(IO_CHUNK_BYTES, stream);
    let mut buf = vec![0u8; IO_CHUNK_BYTES];

    for _ in 0..MAX_KEEPALIVE_REQUESTS {
        let req = match parse_request(&mut reader) {
            Ok(r) => r,
            Err(ParseError::Eof) => return,
            Err(ParseError::BadRequest) => {
                let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                return;
            }
            Err(ParseError::UriTooLong) => {
                let _ = write_simple_response(&mut writer, "414 URI Too Long", false, &[], 0);
                return;
            }
            Err(ParseError::HeadersTooLarge) => {
                let _ = write_simple_response(
                    &mut writer,
                    "431 Request Header Fields Too Large",
                    false,
                    &[],
                    0,
                );
                return;
            }
        };

        if req.has_transfer_encoding || req.bad_content_length {
            let status = if req.method == "PUT" && req.content_length.is_none() {
                "411 Length Required"
            } else {
                "400 Bad Request"
            };
            let _ = write_simple_response(&mut writer, status, false, &[], 0);
            return;
        }

        let authed = req
            .auth_bearer
            .as_deref()
            .is_some_and(|b| constant_time_eq(b.as_bytes(), &state.token));
        if !authed {
            let _ = write_simple_response(&mut writer, "401 Unauthorized", false, &[], 0);
            return;
        }

        let keep_alive = req.keep_alive;
        match req.method.as_str() {
            "HEAD" => {
                if req.content_length.unwrap_or(0) > 0 {
                    let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                    return;
                }
                let Some(rel) = validate_rel_path(&req.target, false) else {
                    let _ =
                        write_simple_response(&mut writer, "400 Bad Request", keep_alive, &[], 0);
                    if !keep_alive {
                        return;
                    }
                    continue;
                };
                if rel == ".sccache_check" {
                    if write_simple_response(
                        &mut writer,
                        "200 OK",
                        keep_alive,
                        &[("X-Ferrion-Store-Nonce", &state.nonce)],
                        0,
                    )
                    .is_err()
                    {
                        return;
                    }
                } else {
                    let size = state.index.lock().unwrap().existing_size(&rel);
                    match size {
                        Some(n) => {
                            if write_simple_response(
                                &mut writer,
                                "200 OK",
                                keep_alive,
                                &[("X-Ferrion-Store-Nonce", &state.nonce)],
                                n,
                            )
                            .is_err()
                            {
                                return;
                            }
                        }
                        None => {
                            if write_simple_response(
                                &mut writer,
                                "404 Not Found",
                                keep_alive,
                                &[],
                                0,
                            )
                            .is_err()
                            {
                                return;
                            }
                        }
                    }
                }
            }
            "GET" => {
                if req.content_length.unwrap_or(0) > 0 {
                    let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                    return;
                }
                let Some(rel) = validate_rel_path(&req.target, false) else {
                    let _ =
                        write_simple_response(&mut writer, "400 Bad Request", keep_alive, &[], 0);
                    if !keep_alive {
                        return;
                    }
                    continue;
                };
                let pinned = state.index.lock().unwrap().pin_and_touch(&rel);
                let Some((path, _)) = pinned else {
                    if write_simple_response(&mut writer, "404 Not Found", keep_alive, &[], 0)
                        .is_err()
                    {
                        return;
                    }
                    if !keep_alive {
                        return;
                    }
                    continue;
                };
                let _guard = PinGuard {
                    index: Arc::clone(&state.index),
                    rel: rel.clone(),
                };
                let mut file = match File::open(&path) {
                    Ok(f) => f,
                    Err(_) => {
                        state.index.lock().unwrap().remove_missing(&rel);
                        if write_simple_response(&mut writer, "404 Not Found", keep_alive, &[], 0)
                            .is_err()
                        {
                            return;
                        }
                        if !keep_alive {
                            return;
                        }
                        continue;
                    }
                };
                let Ok(meta) = file.metadata() else {
                    let _ = write_simple_response(
                        &mut writer,
                        "500 Internal Server Error",
                        false,
                        &[],
                        0,
                    );
                    return;
                };
                let file_size = meta.len();
                let (status, start, remaining, range_hdr) = if let Some(ref rh) = req.range {
                    match parse_byte_range(rh, file_size) {
                        Some((s, e)) => (
                            "206 Partial Content",
                            s,
                            e - s + 1,
                            Some(format!("bytes {}-{}/{}", s, e, file_size)),
                        ),
                        None => {
                            let cr = format!("bytes */{}", file_size);
                            let _ = write_simple_response(
                                &mut writer,
                                "416 Range Not Satisfiable",
                                keep_alive,
                                &[("Content-Range", &cr)],
                                0,
                            );
                            if !keep_alive {
                                return;
                            }
                            continue;
                        }
                    }
                } else {
                    ("200 OK", 0, file_size, None)
                };
                if start > 0 && file.seek(SeekFrom::Start(start)).is_err() {
                    let _ = write_simple_response(
                        &mut writer,
                        "500 Internal Server Error",
                        false,
                        &[],
                        0,
                    );
                    return;
                }
                let hdr_res = match range_hdr.as_deref() {
                    Some(cr) => write_simple_response(
                        &mut writer,
                        status,
                        keep_alive,
                        &[("Content-Range", cr)],
                        remaining,
                    ),
                    None => write_simple_response(&mut writer, status, keep_alive, &[], remaining),
                };
                if hdr_res.is_err() {
                    return;
                }
                let mut left = remaining;
                while left > 0 {
                    let want = (left as usize).min(buf.len());
                    match file.read(&mut buf[..want]) {
                        Ok(0) => return,
                        Ok(n) => {
                            if writer.write_all(&buf[..n]).is_err() {
                                return;
                            }
                            left -= n as u64;
                        }
                        Err(_) => return,
                    }
                }
            }
            "MKCOL" => {
                if req.content_length.unwrap_or(0) > 0 {
                    let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                    return;
                }
                let Some(rel) = validate_rel_path(&req.target, true) else {
                    let _ =
                        write_simple_response(&mut writer, "400 Bad Request", keep_alive, &[], 0);
                    if !keep_alive {
                        return;
                    }
                    continue;
                };
                if rel.is_empty() {
                    if write_simple_response(
                        &mut writer,
                        "405 Method Not Allowed",
                        keep_alive,
                        &[],
                        0,
                    )
                    .is_err()
                    {
                        return;
                    }
                } else {
                    let dir_path = state.entries_root.join(&rel);
                    if dir_path.is_dir() {
                        if write_simple_response(
                            &mut writer,
                            "405 Method Not Allowed",
                            keep_alive,
                            &[],
                            0,
                        )
                        .is_err()
                        {
                            return;
                        }
                    } else if fs::create_dir_all(&dir_path).is_ok() {
                        if write_simple_response(&mut writer, "201 Created", keep_alive, &[], 0)
                            .is_err()
                        {
                            return;
                        }
                    } else {
                        let _ = write_simple_response(
                            &mut writer,
                            "500 Internal Server Error",
                            false,
                            &[],
                            0,
                        );
                        return;
                    }
                }
            }
            "PUT" => {
                let Some(content_len) = req.content_length else {
                    let _ =
                        write_simple_response(&mut writer, "411 Length Required", false, &[], 0);
                    return;
                };
                if content_len > MAX_OBJECT_BYTES || content_len > state.max_bytes {
                    let _ =
                        write_simple_response(&mut writer, "413 Payload Too Large", false, &[], 0);
                    return;
                }
                let Some(rel) = validate_rel_path(&req.target, false) else {
                    let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                    return;
                };
                if req.expect_100_continue {
                    if writer.write_all(b"HTTP/1.1 100 Continue\r\n\r\n").is_err()
                        || writer.flush().is_err()
                    {
                        return;
                    }
                }
                if let Some(stored_size) = state.index.lock().unwrap().existing_size(&rel) {
                    if !drain_exact(&mut reader, content_len, &mut buf) {
                        return;
                    }
                    if content_len != stored_size {
                        eprintln!(
                            "ferrion-sccache-store: write-once size mismatch key={} stored={} incoming={}",
                            rel, stored_size, content_len
                        );
                    }
                    if write_simple_response(&mut writer, "204 No Content", keep_alive, &[], 0)
                        .is_err()
                    {
                        return;
                    }
                    if writer.flush().is_err() || !keep_alive {
                        return;
                    }
                    continue;
                }
                let dest = state.entries_root.join(&rel);
                let Some(parent) = dest.parent() else {
                    let _ = write_simple_response(&mut writer, "400 Bad Request", false, &[], 0);
                    return;
                };
                if fs::create_dir_all(parent).is_err() {
                    let _ = write_simple_response(
                        &mut writer,
                        "500 Internal Server Error",
                        false,
                        &[],
                        0,
                    );
                    return;
                }
                let seq = state.tmp_seq.fetch_add(1, Ordering::Relaxed);
                let tmp_path = parent.join(format!(".tmp.{}.{}", std::process::id(), seq));
                let mut tmp_file = match OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .open(&tmp_path)
                {
                    Ok(f) => f,
                    Err(_) => {
                        let _ = write_simple_response(
                            &mut writer,
                            "500 Internal Server Error",
                            false,
                            &[],
                            0,
                        );
                        return;
                    }
                };
                let mut left = content_len;
                let mut io_ok = true;
                while left > 0 {
                    let want = (left as usize).min(buf.len());
                    match reader.read(&mut buf[..want]) {
                        Ok(0) => {
                            io_ok = false;
                            break;
                        }
                        Ok(n) => {
                            if tmp_file.write_all(&buf[..n]).is_err() {
                                io_ok = false;
                                break;
                            }
                            left -= n as u64;
                        }
                        Err(_) => {
                            io_ok = false;
                            break;
                        }
                    }
                }
                if !io_ok || tmp_file.flush().is_err() || tmp_file.sync_data().is_err() {
                    let _ = fs::remove_file(&tmp_path);
                    let _ = write_simple_response(
                        &mut writer,
                        "500 Internal Server Error",
                        false,
                        &[],
                        0,
                    );
                    return;
                }
                drop(tmp_file);
                let commit_res = state.index.lock().unwrap().commit_write_once(
                    rel.clone(),
                    content_len,
                    &tmp_path,
                );
                match commit_res {
                    Ok(None) => {
                        if write_simple_response(&mut writer, "201 Created", keep_alive, &[], 0)
                            .is_err()
                        {
                            return;
                        }
                    }
                    Ok(Some(stored_size)) => {
                        if content_len != stored_size {
                            eprintln!(
                                "ferrion-sccache-store: write-once size mismatch key={} stored={} incoming={}",
                                rel, stored_size, content_len
                            );
                        }
                        if write_simple_response(&mut writer, "204 No Content", keep_alive, &[], 0)
                            .is_err()
                        {
                            return;
                        }
                    }
                    Err(_) => {
                        let _ = write_simple_response(
                            &mut writer,
                            "500 Internal Server Error",
                            false,
                            &[],
                            0,
                        );
                        return;
                    }
                }
            }
            "PROPFIND" => {
                let body_len = req.content_length.unwrap_or(0);
                if body_len > MAX_PROPFIND_BODY_BYTES {
                    let _ =
                        write_simple_response(&mut writer, "413 Payload Too Large", false, &[], 0);
                    return;
                }
                if body_len > 0 && !drain_exact(&mut reader, body_len, &mut buf) {
                    return;
                }
                if req.depth.as_deref() != Some("0") {
                    if write_simple_response(&mut writer, "403 Forbidden", keep_alive, &[], 0)
                        .is_err()
                    {
                        return;
                    }
                    if writer.flush().is_err() || !keep_alive {
                        return;
                    }
                    continue;
                }
                let Some(rel) = validate_rel_path(&req.target, true) else {
                    if write_simple_response(&mut writer, "400 Bad Request", keep_alive, &[], 0)
                        .is_err()
                    {
                        return;
                    }
                    if writer.flush().is_err() || !keep_alive {
                        return;
                    }
                    continue;
                };
                let exists_dir = if rel.is_empty() {
                    true
                } else {
                    state.entries_root.join(&rel).is_dir()
                };
                if !exists_dir {
                    if write_simple_response(&mut writer, "404 Not Found", keep_alive, &[], 0)
                        .is_err()
                    {
                        return;
                    }
                } else {
                    let href = if rel.is_empty() {
                        "/".to_string()
                    } else {
                        format!("/{}/", rel)
                    };
                    let xml = format!(
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>{}</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype><D:getlastmodified>Thu, 01 Jan 1970 00:00:00 GMT</D:getlastmodified></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>",
                        href
                    );
                    if write_simple_response(
                        &mut writer,
                        "207 Multi-Status",
                        keep_alive,
                        &[("Content-Type", "application/xml")],
                        xml.len() as u64,
                    )
                    .is_err()
                        || writer.write_all(xml.as_bytes()).is_err()
                    {
                        return;
                    }
                }
            }
            _ => {
                if req.content_length.unwrap_or(0) > 0 {
                    let _ = write_simple_response(
                        &mut writer,
                        "405 Method Not Allowed",
                        false,
                        &[("Allow", "GET, PUT, MKCOL, HEAD, PROPFIND")],
                        0,
                    );
                    return;
                }
                if write_simple_response(
                    &mut writer,
                    "405 Method Not Allowed",
                    keep_alive,
                    &[("Allow", "GET, PUT, MKCOL, HEAD, PROPFIND")],
                    0,
                )
                .is_err()
                {
                    return;
                }
            }
        }

        if writer.flush().is_err() || !keep_alive {
            return;
        }
    }
}

fn self_start_ticks() -> io::Result<u64> {
    let text = fs::read_to_string("/proc/self/stat")?;
    let after = text
        .rsplit_once(')')
        .ok_or_else(|| io::Error::other("malformed /proc/self/stat"))?
        .1;
    let field = after
        .split_whitespace()
        .nth(19)
        .ok_or_else(|| io::Error::other("missing start ticks"))?;
    field
        .parse::<u64>()
        .map_err(|_| io::Error::other("invalid start ticks"))
}

fn read_token(path: &Path) -> io::Result<Vec<u8>> {
    let raw = fs::read_to_string(path)?;
    let trimmed = raw.trim();
    if trimmed.is_empty() || trimmed.len() > MAX_TOKEN_BYTES {
        return Err(io::Error::new(
            ErrorKind::InvalidData,
            "token must be 1..=256 bytes",
        ));
    }
    Ok(trimmed.as_bytes().to_vec())
}

fn atomic_write(path: &Path, content: &str) -> io::Result<()> {
    let parent = path
        .parent()
        .ok_or_else(|| io::Error::other("missing parent dir"))?;
    fs::create_dir_all(parent)?;
    let tmp = parent.join(format!(".tmp.ready.{}", std::process::id()));
    {
        let mut f = File::create(&tmp)?;
        f.write_all(content.as_bytes())?;
        f.flush()?;
        f.sync_data()?;
    }
    fs::rename(&tmp, path)
}

fn cmd_serve(args: &[String]) -> ExitCode {
    let mut store_dir: Option<PathBuf> = None;
    let mut token_file: Option<PathBuf> = None;
    let mut port: u16 = 0;
    let mut health_port: u16 = 0;
    let mut max_bytes: u64 = DEFAULT_MAX_BYTES;
    let mut ready_file: Option<PathBuf> = None;
    let mut nonce: Option<String> = None;

    let mut i = 0usize;
    while i < args.len() {
        match args[i].as_str() {
            "--store" if i + 1 < args.len() => {
                store_dir = Some(PathBuf::from(&args[i + 1]));
                i += 2;
            }
            "--token-file" if i + 1 < args.len() => {
                token_file = Some(PathBuf::from(&args[i + 1]));
                i += 2;
            }
            "--port" if i + 1 < args.len() => {
                port = match args[i + 1].parse() {
                    Ok(v) => v,
                    Err(_) => {
                        eprintln!("ferrion-sccache-store: invalid --port");
                        return ExitCode::from(2);
                    }
                };
                i += 2;
            }
            "--health-port" if i + 1 < args.len() => {
                health_port = match args[i + 1].parse() {
                    Ok(v) => v,
                    Err(_) => {
                        eprintln!("ferrion-sccache-store: invalid --health-port");
                        return ExitCode::from(2);
                    }
                };
                i += 2;
            }
            "--max-bytes" if i + 1 < args.len() => {
                max_bytes = match args[i + 1].parse() {
                    Ok(v) if v > 0 => v,
                    _ => {
                        eprintln!("ferrion-sccache-store: invalid --max-bytes");
                        return ExitCode::from(2);
                    }
                };
                i += 2;
            }
            "--ready-file" if i + 1 < args.len() => {
                ready_file = Some(PathBuf::from(&args[i + 1]));
                i += 2;
            }
            "--nonce" if i + 1 < args.len() => {
                nonce = Some(args[i + 1].clone());
                i += 2;
            }
            other => {
                eprintln!("ferrion-sccache-store: unknown argument {}", other);
                return ExitCode::from(2);
            }
        }
    }

    let (Some(store_dir), Some(token_file), Some(nonce)) = (store_dir, token_file, nonce) else {
        eprintln!("ferrion-sccache-store: serve requires --store, --token-file, and --nonce");
        return ExitCode::from(2);
    };
    let token = match read_token(&token_file) {
        Ok(t) => t,
        Err(e) => {
            eprintln!("ferrion-sccache-store: failed to read token: {}", e);
            return ExitCode::from(1);
        }
    };

    let data_addr = SocketAddr::new(IpAddr::V4(Ipv4Addr::LOCALHOST), port);
    let data_listener = match TcpListener::bind(data_addr) {
        Ok(l) => l,
        Err(e) if e.kind() == ErrorKind::AddrInUse => {
            eprintln!(
                "ferrion-sccache-store: loopback port {} is already in use",
                port
            );
            return ExitCode::from(EXIT_ADDR_IN_USE);
        }
        Err(e) => {
            eprintln!("ferrion-sccache-store: bind {} failed: {}", data_addr, e);
            return ExitCode::from(1);
        }
    };
    let bound_data_port = data_listener.local_addr().unwrap().port();

    let health_addr = SocketAddr::new(IpAddr::V4(Ipv4Addr::LOCALHOST), health_port);
    let health_listener = match TcpListener::bind(health_addr) {
        Ok(l) => l,
        Err(e) if e.kind() == ErrorKind::AddrInUse => {
            eprintln!(
                "ferrion-sccache-store: loopback health port {} is already in use",
                health_port
            );
            return ExitCode::from(EXIT_ADDR_IN_USE);
        }
        Err(e) => {
            eprintln!("ferrion-sccache-store: bind {} failed: {}", health_addr, e);
            return ExitCode::from(1);
        }
    };
    let bound_health_port = health_listener.local_addr().unwrap().port();

    let entries_root = store_dir.join("entries");
    let (index, reload_ms) = match StoreIndex::new(entries_root.clone(), max_bytes) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("ferrion-sccache-store: index load failed: {}", e);
            return ExitCode::from(1);
        }
    };
    let entry_count = index.entries.len();
    let total_bytes = index.total_bytes;
    let state = Arc::new(SharedState {
        index: Arc::new(Mutex::new(index)),
        entries_root,
        max_bytes,
        token: token.clone(),
        nonce: nonce.clone(),
        tmp_seq: AtomicU64::new(1),
    });

    let health_queue = Arc::new(ConnQueue::new(MAX_HEALTH_PENDING_CONNS));
    for _ in 0..MAX_HEALTH_WORKERS {
        let hq = Arc::clone(&health_queue);
        let htok = token.clone();
        let hnonce = nonce.clone();
        thread::spawn(move || {
            loop {
                let stream = hq.pop();
                handle_health_conn(stream, &htok, &hnonce);
            }
        });
    }
    let hq_accept = Arc::clone(&health_queue);
    thread::spawn(move || {
        for conn in health_listener.incoming() {
            if let Ok(stream) = conn {
                if let Err(mut rejected) = hq_accept.try_push(stream) {
                    let _ = write_simple_response(
                        &mut rejected,
                        "503 Service Unavailable",
                        false,
                        &[],
                        0,
                    );
                }
            }
        }
    });

    let data_queue = Arc::new(ConnQueue::new(MAX_PENDING_CONNS));
    for _ in 0..MAX_DATA_WORKERS {
        let dq = Arc::clone(&data_queue);
        let st = Arc::clone(&state);
        thread::spawn(move || {
            loop {
                let stream = dq.pop();
                handle_data_conn(stream, &st);
            }
        });
    }

    let start_ticks = match self_start_ticks() {
        Ok(t) => t,
        Err(e) => {
            eprintln!("ferrion-sccache-store: failed to read start ticks: {}", e);
            return ExitCode::from(1);
        }
    };
    if let Some(ref rf) = ready_file {
        let line = format!(
            "{} {} {} {} {}\n",
            std::process::id(),
            start_ticks,
            bound_data_port,
            bound_health_port,
            nonce
        );
        if let Err(e) = atomic_write(rf, &line) {
            eprintln!("ferrion-sccache-store: failed to write ready file: {}", e);
            return ExitCode::from(1);
        }
    }
    let now_s = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    eprintln!(
        "ferrion-sccache-store: ready ts={} pid={} data_port={} health_port={} entries={} bytes={} reload_ms={}",
        now_s,
        std::process::id(),
        bound_data_port,
        bound_health_port,
        entry_count,
        total_bytes,
        reload_ms
    );

    for conn in data_listener.incoming() {
        if let Ok(stream) = conn {
            if let Err(mut rejected) = data_queue.try_push(stream) {
                let _ =
                    write_simple_response(&mut rejected, "503 Service Unavailable", false, &[], 0);
            }
        }
    }
    ExitCode::SUCCESS
}

fn cmd_probe(args: &[String]) -> ExitCode {
    let mut port: Option<u16> = None;
    let mut token_file: Option<PathBuf> = None;
    let mut timeout_ms: u64 = 3000;
    let mut expect_nonce: Option<String> = None;

    let mut i = 0usize;
    while i < args.len() {
        match args[i].as_str() {
            "--port" if i + 1 < args.len() => {
                port = args[i + 1].parse().ok();
                i += 2;
            }
            "--token-file" if i + 1 < args.len() => {
                token_file = Some(PathBuf::from(&args[i + 1]));
                i += 2;
            }
            "--timeout-ms" if i + 1 < args.len() => {
                timeout_ms = match args[i + 1].parse() {
                    Ok(v) if v > 0 && v <= 60_000 => v,
                    _ => return ExitCode::from(2),
                };
                i += 2;
            }
            "--expect-nonce" if i + 1 < args.len() => {
                expect_nonce = Some(args[i + 1].clone());
                i += 2;
            }
            _ => return ExitCode::from(2),
        }
    }
    let (Some(port), Some(token_file)) = (port, token_file) else {
        return ExitCode::from(2);
    };
    let Ok(token_bytes) = read_token(&token_file) else {
        return ExitCode::from(1);
    };
    let Ok(token_str) = std::str::from_utf8(&token_bytes) else {
        return ExitCode::from(1);
    };
    let timeout = Duration::from_millis(timeout_ms);
    let addr = SocketAddr::new(IpAddr::V4(Ipv4Addr::LOCALHOST), port);
    let started = Instant::now();
    let mut stream = match TcpStream::connect_timeout(&addr, timeout) {
        Ok(s) => s,
        Err(_) => return ExitCode::from(1),
    };
    let Some(remaining) = timeout.checked_sub(started.elapsed()) else {
        return ExitCode::from(1);
    };
    let io_timeout = remaining.max(Duration::from_millis(1));
    let _ = stream.set_read_timeout(Some(io_timeout));
    let _ = stream.set_write_timeout(Some(io_timeout));
    let req = format!(
        "HEAD /.sccache_check HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nAuthorization: Bearer {}\r\nConnection: close\r\n\r\n",
        port, token_str
    );
    if stream.write_all(req.as_bytes()).is_err() || stream.flush().is_err() {
        return ExitCode::from(1);
    }
    let mut resp = Vec::new();
    let mut buf = [0u8; 1024];
    let mut read_total = 0usize;
    loop {
        let Some(left) = timeout.checked_sub(started.elapsed()) else {
            return ExitCode::from(1);
        };
        let _ = stream.set_read_timeout(Some(left.max(Duration::from_millis(1))));
        match stream.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                read_total += n;
                if read_total > MAX_HEADER_BYTES {
                    return ExitCode::from(1);
                }
                resp.extend_from_slice(&buf[..n]);
                if resp.windows(4).any(|w| w == b"\r\n\r\n") {
                    break;
                }
            }
            Err(_) => return ExitCode::from(1),
        }
    }
    let text = String::from_utf8_lossy(&resp);
    let mut lines = text.lines();
    let Some(status) = lines.next() else {
        return ExitCode::from(1);
    };
    if !status.starts_with("HTTP/1.1 200 ") {
        return ExitCode::from(1);
    }
    if let Some(expected) = expect_nonce {
        let mut found = false;
        for line in lines {
            if let Some((k, v)) = line.split_once(':') {
                if k.trim().eq_ignore_ascii_case("x-ferrion-store-nonce") && v.trim() == expected {
                    found = true;
                    break;
                }
            }
        }
        if !found {
            return ExitCode::from(1);
        }
    }
    println!("{}", started.elapsed().as_millis());
    ExitCode::SUCCESS
}

fn pid_matches_daemon(pid_str: &str, expected_ticks: Option<&str>) -> bool {
    let comm_path = format!("/proc/{}/comm", pid_str);
    let Ok(comm) = fs::read_to_string(&comm_path) else {
        return false;
    };
    if comm.trim() != "ferrion-sccache" {
        return false;
    }
    let Some(want_ticks) = expected_ticks else {
        return true;
    };
    let stat_path = format!("/proc/{}/stat", pid_str);
    let Ok(text) = fs::read_to_string(&stat_path) else {
        return false;
    };
    let Some((_, after)) = text.rsplit_once(')') else {
        return false;
    };
    after.split_whitespace().nth(19) == Some(want_ticks)
}

fn cmd_wipe(args: &[String]) -> ExitCode {
    if args.len() != 2 || args[0] != "--store" {
        eprintln!("usage: ferrion-sccache-store wipe --store <dir>");
        return ExitCode::from(2);
    }
    let store = PathBuf::from(&args[1]);
    let pid_file = store.join("daemon.pid");
    if let Ok(text) = fs::read_to_string(&pid_file) {
        let mut parts = text.split_whitespace();
        if let Some(pid_str) = parts.next() {
            let ticks = parts.next();
            if pid_matches_daemon(pid_str, ticks) {
                eprintln!(
                    "ferrion-sccache-store: refusing wipe while daemon pid {} is active",
                    pid_str
                );
                return ExitCode::from(1);
            }
        }
    }
    let entries = store.join("entries");
    if entries.exists() {
        if let Err(e) = fs::remove_dir_all(&entries) {
            eprintln!("ferrion-sccache-store: wipe failed: {}", e);
            return ExitCode::from(1);
        }
    }
    if let Err(e) = fs::create_dir_all(&entries) {
        eprintln!("ferrion-sccache-store: recreate entries failed: {}", e);
        return ExitCode::from(1);
    }
    println!("wiped {}", entries.display());
    ExitCode::SUCCESS
}

fn cmd_stats(args: &[String]) -> ExitCode {
    if args.len() != 2 || args[0] != "--store" {
        eprintln!("usage: ferrion-sccache-store stats --store <dir>");
        return ExitCode::from(2);
    }
    let entries = PathBuf::from(&args[1]).join("entries");
    match StoreIndex::scan_readonly(entries) {
        Ok((idx, reload_ms)) => {
            println!(
                "entries={} bytes={} reload_ms={}",
                idx.entries.len(),
                idx.total_bytes,
                reload_ms
            );
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("ferrion-sccache-store: stats failed: {}", e);
            ExitCode::from(1)
        }
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.is_empty() || args[0] == "--help" || args[0] == "-h" {
        eprintln!("usage: ferrion-sccache-store <serve|probe|wipe|stats> [options]");
        return ExitCode::from(2);
    }
    match args[0].as_str() {
        "serve" => cmd_serve(&args[1..]),
        "probe" => cmd_probe(&args[1..]),
        "wipe" => cmd_wipe(&args[1..]),
        "stats" => cmd_stats(&args[1..]),
        other => {
            eprintln!("ferrion-sccache-store: unknown subcommand {}", other);
            ExitCode::from(2)
        }
    }
}
