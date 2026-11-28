use std::cmp::Ordering;
use std::collections::VecDeque;
use std::path::{Component, Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

use crate::icons::IconCache;
use crate::worker::{ListingResult, ListingWorker, StatOutcome, WorkerEvent};

pub const MAX_DIR_ENTRIES: usize = 4_096;
pub const MAX_SCAN_ENTRIES: usize = 1_000_000;
pub const MAX_BREADCRUMBS: usize = 64;
pub const MAX_HISTORY: usize = 64;
pub const MAX_FILTER_LEN: usize = 256;
pub const VISIBLE_LIST_ROWS: usize = 64;
pub const VISIBLE_ICON_TILES: usize = 64;
pub const ICON_GRID_COLS: usize = 4;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EntryKind {
    Dir,
    File,
    Symlink,
    Other,
}

impl EntryKind {
    pub fn label(self) -> &'static str {
        match self {
            Self::Dir => "[dir]",
            Self::File => "[file]",
            Self::Symlink => "[link]",
            Self::Other => "[other]",
        }
    }

    pub fn is_dir(self) -> bool {
        matches!(self, Self::Dir)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FileEntry {
    pub name: String,
    pub path: PathBuf,
    pub kind: EntryKind,
    pub size: u64,
    pub modified_secs: Option<i64>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ViewMode {
    List,
    Icons,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SortKey {
    Name,
    Size,
    Modified,
}

impl SortKey {
    pub fn label(self) -> &'static str {
        match self {
            Self::Name => "Name",
            Self::Size => "Size",
            Self::Modified => "Modified",
        }
    }

    pub fn next(self) -> Self {
        match self {
            Self::Name => Self::Size,
            Self::Size => Self::Modified,
            Self::Modified => Self::Name,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SortOrder {
    Asc,
    Desc,
}

impl SortOrder {
    pub fn toggle(self) -> Self {
        match self {
            Self::Asc => Self::Desc,
            Self::Desc => Self::Asc,
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            Self::Asc => "Asc",
            Self::Desc => "Desc",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Breadcrumb {
    pub label: String,
    pub path: PathBuf,
}

#[derive(Clone, Debug)]
pub enum ListingState {
    Loading,
    Ready {
        raw_entries: Vec<FileEntry>,
        truncated_more: usize,
        truncated_capped: bool,
    },
    Error(String),
}

pub struct FileBrowser {
    pub current_dir: PathBuf,
    pub view_mode: ViewMode,
    pub sort_key: SortKey,
    pub sort_order: SortOrder,
    pub dirs_first: bool,
    pub show_hidden: bool,
    pub dirs_only: bool,
    pub filter_query: String,
    pub ext_filter: Option<Vec<String>>,
    pub listing: ListingState,
    pub visible: Vec<FileEntry>,
    pub selected: Option<usize>,
    pub scroll_offset: usize,
    pub back_stack: VecDeque<PathBuf>,
    pub forward_stack: VecDeque<PathBuf>,
    pub active_generation: u64,
    pub last_drag_status: Option<String>,
    worker: ListingWorker,
    icons: Arc<IconCache>,
}

impl FileBrowser {
    pub fn new(initial_dir: PathBuf, notify: Arc<dyn Fn() + Send + Sync>) -> Self {
        let dir = if initial_dir.is_absolute() {
            initial_dir
        } else {
            PathBuf::from("/")
        };
        let worker = ListingWorker::new(Arc::clone(&notify));
        let icons = Arc::new(IconCache::new(notify));
        Self {
            current_dir: dir,
            view_mode: ViewMode::List,
            sort_key: SortKey::Name,
            sort_order: SortOrder::Asc,
            dirs_first: true,
            show_hidden: false,
            dirs_only: false,
            filter_query: String::new(),
            ext_filter: None,
            listing: ListingState::Loading,
            visible: Vec::new(),
            selected: None,
            scroll_offset: 0,
            back_stack: VecDeque::with_capacity(MAX_HISTORY),
            forward_stack: VecDeque::with_capacity(MAX_HISTORY),
            active_generation: 0,
            last_drag_status: None,
            worker,
            icons,
        }
    }

    pub fn icons(&self) -> &Arc<IconCache> {
        &self.icons
    }

    #[cfg(feature = "fault-hooks")]
    pub fn set_listing_stall(&self, duration: Duration) {
        self.worker.set_stall_for_test(duration);
    }

    pub fn start_initial_load(&mut self) {
        self.dispatch_listing();
    }

    pub fn force_loading_state(&mut self) {
        self.active_generation = self.active_generation.saturating_add(1);
        self.listing = ListingState::Loading;
        self.visible.clear();
        self.selected = None;
        self.scroll_offset = 0;
    }

    pub fn wait_for_listing(&mut self, timeout: Duration) -> bool {
        let ok = self
            .worker
            .wait_for_generation(self.active_generation, timeout);
        self.drain_worker();
        ok
    }

    pub fn wait_for_icons(&self, timeout: Duration) -> bool {
        self.icons.wait_idle(timeout)
    }

    pub fn request_stat(&self, path: PathBuf) -> u64 {
        self.worker.request_stat(path)
    }

    pub fn drain_worker(&mut self) -> Vec<StatOutcome> {
        let mut stats = Vec::new();
        for ev in self.worker.drain_events() {
            match ev {
                WorkerEvent::Listing(res) => self.apply_listing(res),
                WorkerEvent::Stat(outcome) => stats.push(outcome),
            }
        }
        stats
    }

    fn dispatch_listing(&mut self) {
        self.active_generation = self.active_generation.saturating_add(1);
        self.listing = ListingState::Loading;
        self.visible.clear();
        self.selected = None;
        self.scroll_offset = 0;
        self.worker
            .request_listing(self.active_generation, self.current_dir.clone());
    }

    fn apply_listing(&mut self, res: ListingResult) {
        if res.generation != self.active_generation {
            return;
        }
        match res.outcome {
            Ok(mut batch) => {
                batch
                    .entries
                    .sort_by(|a, b| compare_entries(a, b, SortKey::Name, SortOrder::Asc, true));
                let truncated_more = batch.entries.len().saturating_sub(MAX_DIR_ENTRIES);
                batch.entries.truncate(MAX_DIR_ENTRIES);
                self.listing = ListingState::Ready {
                    raw_entries: batch.entries,
                    truncated_more,
                    truncated_capped: batch.capped,
                };
                self.recompute_visible();
            }
            Err(err) => {
                self.listing = ListingState::Error(err);
                self.visible.clear();
                self.selected = None;
                self.scroll_offset = 0;
            }
        }
    }

    pub fn recompute_visible(&mut self) {
        let ListingState::Ready { raw_entries, .. } = &self.listing else {
            self.visible.clear();
            self.selected = None;
            self.scroll_offset = 0;
            return;
        };
        let needle = self.filter_query.to_ascii_lowercase();
        let mut out = Vec::with_capacity(raw_entries.len());
        for entry in raw_entries {
            if !self.show_hidden && entry.name.starts_with('.') {
                continue;
            }
            if self.dirs_only && !entry.kind.is_dir() {
                continue;
            }
            if !entry.kind.is_dir() && !matches_extensions(&entry.name, self.ext_filter.as_deref())
            {
                continue;
            }
            if !needle.is_empty() && !entry.name.to_ascii_lowercase().contains(&needle) {
                continue;
            }
            out.push(entry.clone());
        }
        let sort_key = self.sort_key;
        let sort_order = self.sort_order;
        let dirs_first = self.dirs_first;
        out.sort_by(|a, b| compare_entries(a, b, sort_key, sort_order, dirs_first));
        self.visible = out;
        self.scroll_offset = 0;
        self.selected = if self.visible.is_empty() {
            None
        } else {
            Some(0)
        };
    }

    pub fn raw_entries(&self) -> Option<(&[FileEntry], usize, bool)> {
        match &self.listing {
            ListingState::Ready {
                raw_entries,
                truncated_more,
                truncated_capped,
            } => Some((raw_entries, *truncated_more, *truncated_capped)),
            _ => None,
        }
    }

    pub fn is_dir_ready(&self) -> bool {
        matches!(self.listing, ListingState::Ready { .. })
    }

    pub fn visible_entries(&self) -> &[FileEntry] {
        &self.visible
    }

    pub fn selected_entry(&self) -> Option<&FileEntry> {
        self.selected.and_then(|i| self.visible.get(i))
    }

    pub fn breadcrumbs(&self) -> Vec<Breadcrumb> {
        breadcrumbs_for(&self.current_dir)
    }

    pub fn set_view_mode(&mut self, mode: ViewMode) {
        if self.view_mode != mode {
            self.view_mode = mode;
            self.ensure_selected_visible();
        }
    }

    pub fn toggle_view_mode(&mut self) {
        let next = match self.view_mode {
            ViewMode::List => ViewMode::Icons,
            ViewMode::Icons => ViewMode::List,
        };
        self.set_view_mode(next);
    }

    pub fn set_sort(&mut self, key: SortKey, order: SortOrder) {
        self.sort_key = key;
        self.sort_order = order;
        self.recompute_visible();
    }

    pub fn set_sort_key(&mut self, key: SortKey) {
        if self.sort_key == key {
            self.sort_order = self.sort_order.toggle();
        } else {
            self.sort_key = key;
            self.sort_order = SortOrder::Asc;
        }
        self.recompute_visible();
    }

    pub fn toggle_sort_order(&mut self) {
        self.sort_order = self.sort_order.toggle();
        self.recompute_visible();
    }

    pub fn set_show_hidden(&mut self, show: bool) {
        if self.show_hidden != show {
            self.show_hidden = show;
            self.recompute_visible();
        }
    }

    pub fn toggle_hidden(&mut self) {
        self.show_hidden = !self.show_hidden;
        self.recompute_visible();
    }

    pub fn set_filter_query(&mut self, query: &str) {
        let bounded = truncate_utf8(query, MAX_FILTER_LEN);
        if self.filter_query != bounded {
            self.filter_query = bounded.to_owned();
            self.recompute_visible();
        }
    }

    pub fn set_ext_filter(&mut self, exts: Option<Vec<String>>) {
        self.ext_filter = exts;
        self.recompute_visible();
    }

    pub fn navigate_to(&mut self, dir: PathBuf) {
        if !dir.is_absolute() || dir == self.current_dir {
            return;
        }
        push_history(&mut self.back_stack, self.current_dir.clone());
        self.forward_stack.clear();
        self.current_dir = dir;
        self.dispatch_listing();
    }

    pub fn navigate_up(&mut self) {
        if let Some(parent) = self.current_dir.parent() {
            let next = parent.to_path_buf();
            if next != self.current_dir {
                self.navigate_to(next);
            }
        }
    }

    pub fn go_back(&mut self) -> bool {
        let Some(prev) = self.back_stack.pop_back() else {
            return false;
        };
        push_history(&mut self.forward_stack, self.current_dir.clone());
        self.current_dir = prev;
        self.dispatch_listing();
        true
    }

    pub fn go_forward(&mut self) -> bool {
        let Some(next) = self.forward_stack.pop_back() else {
            return false;
        };
        push_history(&mut self.back_stack, self.current_dir.clone());
        self.current_dir = next;
        self.dispatch_listing();
        true
    }

    pub fn can_go_back(&self) -> bool {
        !self.back_stack.is_empty()
    }

    pub fn can_go_forward(&self) -> bool {
        !self.forward_stack.is_empty()
    }

    pub fn refresh(&mut self) {
        self.dispatch_listing();
    }

    pub fn select_index(&mut self, idx: usize) {
        if idx >= self.visible.len() {
            return;
        }
        self.selected = Some(idx);
        self.ensure_selected_visible();
    }

    pub fn move_selection(&mut self, delta: isize) {
        if self.visible.is_empty() {
            return;
        }
        let cur = self.selected.unwrap_or(0) as isize;
        let max_idx = (self.visible.len() - 1) as isize;
        let next = (cur + delta).clamp(0, max_idx) as usize;
        self.select_index(next);
    }

    pub fn visible_window_len(&self) -> usize {
        match self.view_mode {
            ViewMode::List => VISIBLE_LIST_ROWS,
            ViewMode::Icons => VISIBLE_ICON_TILES,
        }
    }

    fn ensure_selected_visible(&mut self) {
        let Some(sel) = self.selected else {
            return;
        };
        let window = self.visible_window_len();
        if sel < self.scroll_offset {
            self.scroll_offset = sel;
        } else if sel >= self.scroll_offset + window {
            self.scroll_offset = sel + 1 - window;
        }
    }

    pub fn truncated_message(&self) -> Option<String> {
        let ListingState::Ready {
            truncated_more,
            truncated_capped,
            ..
        } = &self.listing
        else {
            return None;
        };
        if *truncated_more == 0 {
            return None;
        }
        if *truncated_capped {
            Some(format!("{truncated_more}+ more not shown"))
        } else {
            Some(format!("{truncated_more} more not shown"))
        }
    }
}

fn push_history(stack: &mut VecDeque<PathBuf>, path: PathBuf) {
    const {
        assert!(MAX_HISTORY > 0);
    }
    if stack.len() >= MAX_HISTORY {
        stack.pop_front();
    }
    stack.push_back(path);
}

fn matches_extensions(name: &str, exts: Option<&[String]>) -> bool {
    let Some(exts) = exts else {
        return true;
    };
    if exts.is_empty() {
        return true;
    }
    let lower_name = name.to_ascii_lowercase();
    for ext in exts {
        let trimmed = ext.trim_start_matches('*').trim_start_matches('.');
        if trimmed.is_empty() || trimmed == "*" {
            return true;
        }
        let suffix = format!(".{}", trimmed.to_ascii_lowercase());
        if lower_name.ends_with(&suffix) {
            return true;
        }
    }
    false
}

pub fn compare_entries(
    a: &FileEntry,
    b: &FileEntry,
    sort_key: SortKey,
    sort_order: SortOrder,
    dirs_first: bool,
) -> Ordering {
    if dirs_first {
        match (a.kind.is_dir(), b.kind.is_dir()) {
            (true, false) => return Ordering::Less,
            (false, true) => return Ordering::Greater,
            _ => {}
        }
    }
    let primary = match sort_key {
        SortKey::Name => a
            .name
            .to_ascii_lowercase()
            .cmp(&b.name.to_ascii_lowercase()),
        SortKey::Size => a.size.cmp(&b.size),
        SortKey::Modified => a.modified_secs.cmp(&b.modified_secs),
    };
    let ordered = match sort_order {
        SortOrder::Asc => primary,
        SortOrder::Desc => primary.reverse(),
    };
    ordered.then_with(|| a.name.as_bytes().cmp(b.name.as_bytes()))
}

pub fn breadcrumbs_for(dir: &Path) -> Vec<Breadcrumb> {
    let mut all = Vec::new();
    let mut acc = PathBuf::new();
    for comp in dir.components() {
        match comp {
            Component::RootDir => {
                acc.push(Path::new("/"));
                all.push(Breadcrumb {
                    label: "/".to_owned(),
                    path: acc.clone(),
                });
            }
            Component::Normal(seg) => {
                acc.push(seg);
                all.push(Breadcrumb {
                    label: seg.to_string_lossy().into_owned(),
                    path: acc.clone(),
                });
            }
            _ => {}
        }
    }
    if all.is_empty() {
        all.push(Breadcrumb {
            label: "/".to_owned(),
            path: PathBuf::from("/"),
        });
    }
    if all.len() > MAX_BREADCRUMBS {
        let mut bounded = Vec::with_capacity(MAX_BREADCRUMBS);
        bounded.push(all[0].clone());
        let tail_start = all.len() - (MAX_BREADCRUMBS - 1);
        bounded.extend_from_slice(&all[tail_start..]);
        return bounded;
    }
    all
}

pub fn truncate_utf8(s: &str, max_bytes: usize) -> &str {
    if s.len() <= max_bytes {
        return s;
    }
    let mut end = max_bytes;
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    &s[..end]
}

pub fn display_name(path: &Path) -> String {
    path.file_name()
        .and_then(|n| n.to_str())
        .map(str::to_owned)
        .unwrap_or_else(|| path.display().to_string())
}

pub fn format_size(kind: EntryKind, size: u64) -> String {
    if kind.is_dir() {
        return "—".to_owned();
    }
    const KIB: u64 = 1024;
    const MIB: u64 = 1024 * 1024;
    const GIB: u64 = 1024 * 1024 * 1024;
    if size >= GIB {
        format!("{}.{} GiB", size / GIB, ((size % GIB) * 10) / GIB)
    } else if size >= MIB {
        format!("{}.{} MiB", size / MIB, ((size % MIB) * 10) / MIB)
    } else if size >= KIB {
        format!("{}.{} KiB", size / KIB, ((size % KIB) * 10) / KIB)
    } else {
        format!("{size} B")
    }
}

pub fn format_modified(secs: Option<i64>) -> String {
    let Some(ts) = secs else {
        return "—".to_owned();
    };
    let days = ts.div_euclid(86_400);
    let rem = ts.rem_euclid(86_400);
    let hour = rem / 3600;
    let minute = (rem % 3600) / 60;
    let (year, month, day) = civil_from_days(days);
    format!("{year:04}-{month:02}-{day:02} {hour:02}:{minute:02}")
}

fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146_096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = if m <= 2 { y + 1 } else { y };
    (year, m as u32, d as u32)
}
