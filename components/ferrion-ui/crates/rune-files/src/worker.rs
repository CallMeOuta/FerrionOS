use std::collections::VecDeque;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use crate::model::{EntryKind, FileEntry, MAX_SCAN_ENTRIES};

pub const MAX_CONCURRENT_LISTINGS: usize = 1;
pub const MAX_LISTING_QUEUE: usize = 16;
pub const MAX_RESULT_QUEUE: usize = 64;
pub const WORKER_JOIN_TIMEOUT: Duration = Duration::from_millis(500);

#[derive(Clone, Debug)]
pub struct ListingBatch {
    pub entries: Vec<FileEntry>,
    pub capped: bool,
}

#[derive(Clone, Debug)]
pub struct ListingResult {
    pub generation: u64,
    pub dir: PathBuf,
    pub outcome: Result<ListingBatch, String>,
}

#[derive(Clone, Debug)]
pub struct StatOutcome {
    pub id: u64,
    pub path: PathBuf,
    pub kind: Option<EntryKind>,
}

#[derive(Clone, Debug)]
pub enum WorkerEvent {
    Listing(ListingResult),
    Stat(StatOutcome),
}

enum Job {
    List { generation: u64, dir: PathBuf },
    Stat { id: u64, path: PathBuf },
}

struct Shared {
    queue: VecDeque<Job>,
    results: VecDeque<WorkerEvent>,
    completed_generation: u64,
    next_stat_id: u64,
    closed: bool,
    exited: bool,
    #[cfg(feature = "fault-hooks")]
    stall_duration: Duration,
}

struct ExitGuard {
    shared: Arc<(Mutex<Shared>, Condvar, Condvar)>,
}

impl Drop for ExitGuard {
    fn drop(&mut self) {
        let (lock, _, done_cv) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        state.exited = true;
        done_cv.notify_all();
    }
}

pub struct ListingWorker {
    shared: Arc<(Mutex<Shared>, Condvar, Condvar)>,
    handle: Option<JoinHandle<()>>,
}

impl ListingWorker {
    pub fn new(notify: Arc<dyn Fn() + Send + Sync>) -> Self {
        let shared = Arc::new((
            Mutex::new(Shared {
                queue: VecDeque::with_capacity(MAX_LISTING_QUEUE),
                results: VecDeque::with_capacity(MAX_RESULT_QUEUE),
                completed_generation: 0,
                next_stat_id: 1,
                closed: false,
                exited: false,
                #[cfg(feature = "fault-hooks")]
                stall_duration: Duration::ZERO,
            }),
            Condvar::new(),
            Condvar::new(),
        ));
        let worker_shared = Arc::clone(&shared);
        let handle = match thread::Builder::new()
            .name("rune-files-list".into())
            .spawn(move || worker_loop(worker_shared, notify))
        {
            Ok(h) => Some(h),
            Err(err) => {
                eprintln!("rune-files: listing worker spawn failed: {err}");
                let (lock, _, done_cv) = &*shared;
                let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
                state.exited = true;
                done_cv.notify_all();
                None
            }
        };
        Self { shared, handle }
    }

    #[cfg(feature = "fault-hooks")]
    pub fn set_stall_for_test(&self, duration: Duration) {
        let (lock, _, _) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        state.stall_duration = duration;
    }

    pub fn request_listing(&self, generation: u64, dir: PathBuf) {
        let (lock, job_cv, _) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        if state.closed {
            return;
        }
        state.queue.retain(|job| !matches!(job, Job::List { .. }));
        if state.queue.len() >= MAX_LISTING_QUEUE {
            state.queue.pop_front();
        }
        state.queue.push_back(Job::List { generation, dir });
        job_cv.notify_one();
    }

    pub fn request_stat(&self, path: PathBuf) -> u64 {
        let (lock, job_cv, _) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        let id = state.next_stat_id;
        state.next_stat_id = state.next_stat_id.saturating_add(1);
        if state.closed {
            return id;
        }
        if state.queue.len() >= MAX_LISTING_QUEUE {
            state.queue.pop_front();
        }
        state.queue.push_back(Job::Stat { id, path });
        job_cv.notify_one();
        id
    }

    pub fn drain_events(&self) -> Vec<WorkerEvent> {
        let (lock, _, _) = &*self.shared;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        state.results.drain(..).collect()
    }

    pub fn wait_for_generation(&self, generation: u64, timeout: Duration) -> bool {
        let (lock, _, done_cv) = &*self.shared;
        let deadline = rune::time::now() + timeout;
        let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
        while state.completed_generation < generation && !state.closed {
            let now = rune::time::now();
            if now >= deadline {
                return false;
            }
            let wait = deadline.saturating_duration_since(now);
            let (guard, _) = done_cv
                .wait_timeout(state, wait)
                .unwrap_or_else(|e| e.into_inner());
            state = guard;
        }
        state.completed_generation >= generation
    }
}

impl Drop for ListingWorker {
    fn drop(&mut self) {
        let (lock, job_cv, done_cv) = &*self.shared;
        let deadline = rune::time::now() + WORKER_JOIN_TIMEOUT;
        let exited = {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            state.closed = true;
            state.queue.clear();
            job_cv.notify_all();
            done_cv.notify_all();
            while !state.exited {
                let now = rune::time::now();
                if now >= deadline {
                    break;
                }
                let wait = deadline.saturating_duration_since(now);
                let (guard, _) = done_cv
                    .wait_timeout(state, wait)
                    .unwrap_or_else(|e| e.into_inner());
                state = guard;
            }
            state.exited
        };
        if let Some(handle) = self.handle.take() {
            if exited {
                drop(handle.join());
            } else {
                eprintln!(
                    "rune-files: listing worker did not exit within {}ms; detaching",
                    WORKER_JOIN_TIMEOUT.as_millis()
                );
            }
        }
    }
}

fn worker_loop(
    shared: Arc<(Mutex<Shared>, Condvar, Condvar)>,
    notify: Arc<dyn Fn() + Send + Sync>,
) {
    let _exit_guard = ExitGuard {
        shared: Arc::clone(&shared),
    };
    let (lock, job_cv, done_cv) = &*shared;
    loop {
        let (job, stall) = {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            while state.queue.is_empty() && !state.closed {
                state = job_cv.wait(state).unwrap_or_else(|e| e.into_inner());
            }
            if state.closed {
                return;
            }
            #[cfg(feature = "fault-hooks")]
            let stall = state.stall_duration;
            #[cfg(not(feature = "fault-hooks"))]
            let stall = Duration::ZERO;
            (state.queue.pop_front(), stall)
        };
        let Some(job) = job else {
            continue;
        };
        #[cfg(feature = "fault-hooks")]
        if !stall.is_zero() {
            let step = Duration::from_millis(50);
            let steps = (stall.as_millis() as usize).div_ceil(50).min(200);
            for _ in 0..steps {
                thread::sleep(step);
            }
        }
        #[cfg(not(feature = "fault-hooks"))]
        let _ = stall;
        let event = match job {
            Job::List { generation, dir } => {
                let outcome = scan_directory(&dir);
                WorkerEvent::Listing(ListingResult {
                    generation,
                    dir,
                    outcome,
                })
            }
            Job::Stat { id, path } => {
                let kind = stat_entry_kind(&path);
                WorkerEvent::Stat(StatOutcome { id, path, kind })
            }
        };
        {
            let mut state = lock.lock().unwrap_or_else(|e| e.into_inner());
            if let WorkerEvent::Listing(ref res) = event
                && res.generation > state.completed_generation
            {
                state.completed_generation = res.generation;
            }
            if state.results.len() >= MAX_RESULT_QUEUE {
                state.results.pop_front();
            }
            state.results.push_back(event);
            done_cv.notify_all();
        }
        notify();
    }
}

fn scan_directory(dir: &Path) -> Result<ListingBatch, String> {
    let read =
        std::fs::read_dir(dir).map_err(|err| format!("Cannot open {}: {err}", dir.display()))?;
    let mut entries = Vec::new();
    let mut capped = false;
    for (scanned, item) in read.enumerate() {
        if scanned >= MAX_SCAN_ENTRIES {
            capped = true;
            break;
        }
        let Ok(entry) = item else {
            continue;
        };
        let os_name = entry.file_name();
        let Some(name) = os_name.to_str() else {
            continue;
        };
        if name.is_empty() || name.contains('\0') {
            continue;
        }
        let path = dir.join(name);
        let (kind, size, modified_secs) = read_symlink_stat(&path);
        entries.push(FileEntry {
            name: name.to_owned(),
            path,
            kind,
            size,
            modified_secs,
        });
    }
    Ok(ListingBatch { entries, capped })
}

fn read_symlink_stat(path: &Path) -> (EntryKind, u64, Option<i64>) {
    let Ok(meta) = std::fs::symlink_metadata(path) else {
        return (EntryKind::Other, 0, None);
    };
    let ft = meta.file_type();
    let kind = if ft.is_symlink() {
        EntryKind::Symlink
    } else if ft.is_dir() {
        EntryKind::Dir
    } else if ft.is_file() {
        EntryKind::File
    } else {
        EntryKind::Other
    };
    let size = meta.len();
    let modified = meta.modified().ok().and_then(system_time_to_secs);
    (kind, size, modified)
}

fn stat_entry_kind(path: &Path) -> Option<EntryKind> {
    let meta = std::fs::symlink_metadata(path).ok()?;
    let ft = meta.file_type();
    Some(if ft.is_symlink() {
        EntryKind::Symlink
    } else if ft.is_dir() {
        EntryKind::Dir
    } else if ft.is_file() {
        EntryKind::File
    } else {
        EntryKind::Other
    })
}

fn system_time_to_secs(t: SystemTime) -> Option<i64> {
    match t.duration_since(UNIX_EPOCH) {
        Ok(dur) => i64::try_from(dur.as_secs()).ok(),
        Err(err) => {
            let secs = i64::try_from(err.duration().as_secs()).ok()?;
            secs.checked_neg()
        }
    }
}
