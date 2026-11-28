#![forbid(unsafe_code)]

pub mod icons;
pub mod model;
pub mod view;
pub mod worker;

pub use icons::{
    ICON_PIXEL_SIZE, IconCache, MAX_CONCURRENT_ICON_LOADS, MAX_ICON_CACHE_BYTES,
    MAX_ICON_CACHE_ENTRIES, MAX_ICON_QUEUE,
};
pub use model::{
    Breadcrumb, EntryKind, FileBrowser, FileEntry, ICON_GRID_COLS, ListingState, MAX_BREADCRUMBS,
    MAX_DIR_ENTRIES, MAX_FILTER_LEN, MAX_HISTORY, MAX_SCAN_ENTRIES, SortKey, SortOrder,
    VISIBLE_ICON_TILES, VISIBLE_LIST_ROWS, ViewMode, breadcrumbs_for, compare_entries,
    display_name, format_modified, format_size, truncate_utf8,
};
pub use view::{
    FileViewActions, FileViewConfig, render_breadcrumbs, render_entries, render_toolbar,
};
pub use worker::{
    ListingResult, ListingWorker, MAX_CONCURRENT_LISTINGS, MAX_LISTING_QUEUE, MAX_RESULT_QUEUE,
    StatOutcome, WORKER_JOIN_TIMEOUT, WorkerEvent,
};
