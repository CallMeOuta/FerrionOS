use std::collections::{HashMap, HashSet, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

use rune::Pixels;

use crate::worker::WORKER_JOIN_TIMEOUT;

pub const MAX_ICON_CACHE_ENTRIES: usize = 256;
pub const MAX_ICON_CACHE_BYTES: usize = 8 * 1024 * 1024;
pub const MAX_CONCURRENT_ICON_LOADS: usize = 3;
pub const MAX_ICON_QUEUE: usize = 512;
pub const ICON_PIXEL_SIZE: u32 = 32;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
struct IconKey {
    path: PathBuf,
    px: u32,
}

enum CacheSlot {
    Ready { pixels: Pixels, bytes: usize },
    Unavailable,
}

struct IconShared {
    entries: HashMap<IconKey, CacheSlot>,
    order: VecDeque<IconKey>,
    total_bytes: usize,
    queue: VecDeque<IconKey>,
    in_flight: HashSet<IconKey>,
    active_workers: usize,
    spawned_workers: usize,
    live_workers: usize,
    closed: bool,
}

struct IconExitGuard {
    shared: Arc<(Mutex<IconShared>, Condvar, Condvar)>,
}

impl Drop for IconExitGuard {
    fn drop(&mut self) {
        let (lock, _, idle_cv) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        state.live_workers = state.live_workers.saturating_sub(1);
        idle_cv.notify_all();
    }
}

pub struct IconCache {
    shared: Arc<(Mutex<IconShared>, Condvar, Condvar)>,
    handles: Mutex<Vec<JoinHandle<()>>>,
}

impl IconCache {
    pub fn new(notify: Arc<dyn Fn() + Send + Sync>) -> Self {
        let shared = Arc::new((
            Mutex::new(IconShared {
                entries: HashMap::with_capacity(MAX_ICON_CACHE_ENTRIES),
                order: VecDeque::with_capacity(MAX_ICON_CACHE_ENTRIES),
                total_bytes: 0,
                queue: VecDeque::with_capacity(MAX_ICON_QUEUE),
                in_flight: HashSet::with_capacity(MAX_ICON_QUEUE),
                active_workers: 0,
                spawned_workers: 0,
                live_workers: 0,
                closed: false,
            }),
            Condvar::new(),
            Condvar::new(),
        ));
        let mut handles = Vec::with_capacity(MAX_CONCURRENT_ICON_LOADS);
        let mut logged_spawn_err = false;
        for idx in 0..MAX_CONCURRENT_ICON_LOADS {
            let worker_shared = Arc::clone(&shared);
            let worker_notify = Arc::clone(&notify);
            match thread::Builder::new()
                .name(format!("rune-files-icon-{idx}"))
                .spawn(move || icon_worker_loop(worker_shared, worker_notify))
            {
                Ok(handle) => handles.push(handle),
                Err(err) if !logged_spawn_err => {
                    logged_spawn_err = true;
                    eprintln!("rune-files: icon worker spawn failed: {err}");
                }
                Err(_) => {}
            }
        }
        {
            let (lock, _, _) = &*shared;
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            state.spawned_workers = handles.len();
            state.live_workers = handles.len();
        }
        Self {
            shared,
            handles: Mutex::new(handles),
        }
    }

    pub fn supports_file_icon(path: &Path) -> bool {
        let Some(ext) = path.extension().and_then(|e| e.to_str()) else {
            return false;
        };
        matches!(ext.to_ascii_lowercase().as_str(), "desktop" | "png" | "svg")
    }

    pub fn get_or_request(&self, path: &Path, px: u32) -> Option<Pixels> {
        if !Self::supports_file_icon(path) || px == 0 || px > 1024 {
            return None;
        }
        let key = IconKey {
            path: path.to_path_buf(),
            px,
        };
        let (lock, job_cv, _) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(slot) = state.entries.get(&key) {
            return match slot {
                CacheSlot::Ready { pixels, .. } => Some(pixels.clone()),
                CacheSlot::Unavailable => None,
            };
        }
        if state.closed
            || state.spawned_workers == 0
            || state.in_flight.contains(&key)
            || state.queue.len() >= MAX_ICON_QUEUE
        {
            return None;
        }
        state.in_flight.insert(key.clone());
        state.queue.push_back(key);
        job_cv.notify_one();
        None
    }

    pub fn cached_stats(&self) -> (usize, usize) {
        let (lock, _, _) = &*self.shared;
        let state = lock.lock().unwrap_or_else(|e| e.into_inner());
        (state.entries.len(), state.total_bytes)
    }

    pub fn wait_idle(&self, timeout: Duration) -> bool {
        let (lock, _, idle_cv) = &*self.shared;
        let deadline = rune::time::now() + timeout;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        while (!state.queue.is_empty() || state.active_workers > 0) && !state.closed {
            let now = rune::time::now();
            if now >= deadline {
                return false;
            }
            let wait = deadline.saturating_duration_since(now);
            let (guard, _) = idle_cv
                .wait_timeout(state, wait)
                .unwrap_or_else(|e| e.into_inner());
            state = guard;
        }
        state.queue.is_empty() && state.active_workers == 0
    }
}

impl Drop for IconCache {
    fn drop(&mut self) {
        let (lock, job_cv, idle_cv) = &*self.shared;
        let deadline = rune::time::now() + WORKER_JOIN_TIMEOUT;
        let remaining = {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            state.closed = true;
            state.queue.clear();
            job_cv.notify_all();
            idle_cv.notify_all();
            while state.live_workers > 0 {
                let now = rune::time::now();
                if now >= deadline {
                    break;
                }
                let wait = deadline.saturating_duration_since(now);
                let (guard, _) = idle_cv
                    .wait_timeout(state, wait)
                    .unwrap_or_else(|e| e.into_inner());
                state = guard;
            }
            state.live_workers
        };
        let mut handles = self.handles.lock().unwrap_or_else(|e| e.into_inner());
        if remaining == 0 {
            for handle in handles.drain(..) {
                drop(handle.join());
            }
        } else {
            handles.clear();
            eprintln!(
                "rune-files: {remaining} icon worker(s) did not exit within {}ms; detaching",
                WORKER_JOIN_TIMEOUT.as_millis()
            );
        }
    }
}

fn icon_worker_loop(
    shared: Arc<(Mutex<IconShared>, Condvar, Condvar)>,
    notify: Arc<dyn Fn() + Send + Sync>,
) {
    let _exit_guard = IconExitGuard {
        shared: Arc::clone(&shared),
    };
    let (lock, job_cv, idle_cv) = &*shared;
    loop {
        let key = {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            while state.queue.is_empty() && !state.closed {
                state = job_cv.wait(state).unwrap_or_else(|e| e.into_inner());
            }
            if state.closed {
                return;
            }
            let Some(k) = state.queue.pop_front() else {
                continue;
            };
            state.active_workers = state.active_workers.saturating_add(1);
            k
        };
        let decoded = rune_image::app_icon_rgba(&key.path, key.px).ok();
        let should_notify = {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            state.in_flight.remove(&key);
            state.active_workers = state.active_workers.saturating_sub(1);
            let changed = insert_bounded(&mut state, key, decoded);
            if state.queue.is_empty() && state.active_workers == 0 {
                idle_cv.notify_all();
            }
            changed
        };
        if should_notify {
            notify();
        }
    }
}

fn insert_bounded(
    state: &mut IconShared,
    key: IconKey,
    decoded: Option<(u32, u32, Vec<u8>)>,
) -> bool {
    if state.entries.contains_key(&key) {
        return false;
    }
    let (slot, added_bytes, changed) = match decoded {
        Some((w, h, rgba))
            if w > 0
                && h > 0
                && rgba.len() == (w as usize).saturating_mul(h as usize).saturating_mul(4)
                && rgba.len() <= MAX_ICON_CACHE_BYTES =>
        {
            let bytes = rgba.len();
            let pixels = Pixels::new();
            pixels.set(w, h, rgba);
            (CacheSlot::Ready { pixels, bytes }, bytes, true)
        }
        _ => (CacheSlot::Unavailable, 0, false),
    };
    while state.entries.len() >= MAX_ICON_CACHE_ENTRIES
        || state.total_bytes.saturating_add(added_bytes) > MAX_ICON_CACHE_BYTES
    {
        let Some(oldest) = state.order.pop_front() else {
            break;
        };
        if let Some(CacheSlot::Ready { bytes, .. }) = state.entries.remove(&oldest) {
            state.total_bytes = state.total_bytes.saturating_sub(bytes);
        }
    }
    state.total_bytes = state.total_bytes.saturating_add(added_bytes);
    state.order.push_back(key.clone());
    state.entries.insert(key, slot);
    changed
}
