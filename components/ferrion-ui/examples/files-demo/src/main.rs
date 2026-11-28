#![forbid(unsafe_code)]

use std::io::Write;
use std::path::PathBuf;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;

use rune::tok::{self, space, type_};
use rune::{
    App, AppSpec, Cx, DragOutcome, El, Key, KeyEvent, TextEdit, Tx, col, row, spacer, text,
};
use rune_files::{
    EntryKind, FileBrowser, FileViewActions, FileViewConfig, ICON_PIXEL_SIZE, MAX_HISTORY, SortKey,
    SortOrder, ViewMode, render_breadcrumbs, render_entries, render_toolbar,
};

const WORKER_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

struct FilesDemoState {
    browser: FileBrowser,
    filter_edit: TextEdit,
    last_event: String,
    drag_starts: u32,
    drag_ends: u32,
}

fn print_flushed(line: &str) {
    let mut out = std::io::stdout().lock();
    if writeln!(out, "{line}").is_ok() {
        drop(out.flush());
    }
}

fn arg_value(prefix: &str) -> Option<String> {
    std::env::args()
        .skip(1)
        .find_map(|a| a.strip_prefix(prefix).map(str::to_owned))
}

fn has_flag(flag: &str) -> bool {
    std::env::args().skip(1).any(|a| a == flag)
}

fn is_headless_snap_mode() -> bool {
    std::env::args().skip(1).any(|a| {
        a == "--snap" || a == "--tree" || a.starts_with("--snap=") || a.starts_with("--tree=")
    })
}

fn parse_scale() -> f32 {
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        if arg == "--scale"
            && let Some(val) = args.next()
            && let Ok(s) = val.parse::<f32>()
        {
            return s.max(1.0);
        }
        if let Some(val) = arg.strip_prefix("--scale=")
            && let Ok(s) = val.parse::<f32>()
        {
            return s.max(1.0);
        }
    }
    1.0
}

fn parse_view_mode() -> ViewMode {
    match arg_value("--view=").as_deref() {
        Some("icons") => ViewMode::Icons,
        _ => ViewMode::List,
    }
}

fn parse_sort_key() -> SortKey {
    match arg_value("--sort=").as_deref() {
        Some("size") => SortKey::Size,
        Some("modified") => SortKey::Modified,
        _ => SortKey::Name,
    }
}

fn parse_sort_order() -> SortOrder {
    match arg_value("--order=").as_deref() {
        Some("desc") => SortOrder::Desc,
        _ => SortOrder::Asc,
    }
}

fn kind_name(kind: EntryKind) -> &'static str {
    match kind {
        EntryKind::Dir => "dir",
        EntryKind::File => "file",
        EntryKind::Symlink => "symlink",
        EntryKind::Other => "other",
    }
}

fn run_dump_icon(path: &str) {
    let px = arg_value("--icon-px=")
        .and_then(|v| v.parse::<u32>().ok())
        .unwrap_or(ICON_PIXEL_SIZE);
    match rune_image::app_icon_rgba(std::path::Path::new(path), px) {
        Ok((w, h, rgba)) => {
            let hash = blake3::hash(&rgba).to_hex().to_string();
            let obj = serde_json::json!({
                "ok": true,
                "width": w,
                "height": h,
                "len": rgba.len(),
                "blake3": hash,
            });
            print_flushed(&obj.to_string());
        }
        Err(err) => {
            let obj = serde_json::json!({
                "ok": false,
                "error": err.to_string(),
            });
            print_flushed(&obj.to_string());
            std::process::exit(1);
        }
    }
}

fn run_dump_listing(dir: PathBuf) {
    let notify: Arc<dyn Fn() + Send + Sync> = Arc::new(|| {});
    let mut browser = FileBrowser::new(dir.clone(), notify);
    browser.view_mode = parse_view_mode();
    browser.sort_key = parse_sort_key();
    browser.sort_order = parse_sort_order();
    browser.show_hidden = has_flag("--hidden");
    if let Some(q) = arg_value("--filter=") {
        browser.set_filter_query(&q);
    }
    browser.start_initial_load();
    let loaded = browser.wait_for_listing(WORKER_WAIT_TIMEOUT);

    let history_check = if has_flag("--check-history") {
        let mut h_browser = FileBrowser::new(dir.clone(), Arc::new(|| {}));
        for idx in 0..(MAX_HISTORY + 10) {
            h_browser.navigate_to(PathBuf::from(format!("/step-{idx}")));
        }
        let back_len_after_overflow = h_browser.back_stack.len();
        let oldest_back = h_browser
            .back_stack
            .front()
            .map(|p| p.display().to_string());
        let mut backed = 0usize;
        while h_browser.go_back() {
            backed += 1;
        }
        let fwd_len = h_browser.forward_stack.len();
        let mut forwarded = 0usize;
        while h_browser.go_forward() {
            forwarded += 1;
        }
        Some(serde_json::json!({
            "max_history": MAX_HISTORY,
            "back_len_after_overflow": back_len_after_overflow,
            "oldest_back": oldest_back,
            "backed": backed,
            "fwd_len": fwd_len,
            "forwarded": forwarded,
        }))
    } else {
        None
    };

    let entries: Vec<_> = browser
        .visible_entries()
        .iter()
        .map(|e| {
            serde_json::json!({
                "name": e.name,
                "path": e.path.display().to_string(),
                "kind": kind_name(e.kind),
                "size": e.size,
                "modified_secs": e.modified_secs,
            })
        })
        .collect();
    let crumbs: Vec<_> = browser
        .breadcrumbs()
        .iter()
        .map(|c| {
            serde_json::json!({
                "label": c.label,
                "path": c.path.display().to_string(),
            })
        })
        .collect();
    let out = serde_json::json!({
        "loaded": loaded,
        "dir": browser.current_dir.display().to_string(),
        "sort_key": browser.sort_key.label(),
        "sort_order": browser.sort_order.label(),
        "filter_query": browser.filter_query,
        "show_hidden": browser.show_hidden,
        "truncated": browser.truncated_message(),
        "breadcrumbs": crumbs,
        "entries": entries,
        "history_check": history_check,
    });
    print_flushed(&out.to_string());
}

fn files_view(s: &FilesDemoState, cx: &mut Cx<FilesDemoState>) -> El {
    let dark = cx.system_dark();
    let t = tok::theme(dark);
    let hair = 1.0 / cx.env().scale.max(1.0);

    let actions = FileViewActions::<FilesDemoState> {
        browser: Rc::new(|s: &FilesDemoState| &s.browser),
        browser_mut: Rc::new(|s: &mut FilesDemoState| &mut s.browser),
        on_select: Some(Rc::new(|s: &mut FilesDemoState, idx: usize| {
            if let Some(entry) = s.browser.visible_entries().get(idx) {
                s.last_event = format!("Selected {}", entry.name);
            }
        })),
        on_activate: Rc::new(|s: &mut FilesDemoState, idx: usize, _| {
            if let Some(entry) = s.browser.visible_entries().get(idx).cloned() {
                if entry.kind.is_dir() {
                    s.browser.navigate_to(entry.path.clone());
                    s.last_event = format!("Opened folder {}", entry.path.display());
                    print_flushed(&format!("NAV:{}", entry.path.display()));
                } else {
                    s.last_event = format!("Activated {}", entry.path.display());
                    print_flushed(&format!("ACTIVATE:{}", entry.path.display()));
                }
            }
        }),
        on_drag_start: Some(Rc::new(|s: &mut FilesDemoState, path: PathBuf, _| {
            s.drag_starts = s.drag_starts.saturating_add(1);
            let msg = format!("DRAG_START:{}|starts={}", path.display(), s.drag_starts);
            s.browser.last_drag_status = Some(msg.clone());
            s.last_event = msg.clone();
            print_flushed(&msg);
        })),
        on_drag_end: Some(Rc::new(
            |s: &mut FilesDemoState, outcome: DragOutcome, _| {
                s.drag_ends = s.drag_ends.saturating_add(1);
                let msg = format!("DRAG_END:{outcome:?}|ends={}", s.drag_ends);
                s.browser.last_drag_status = Some(msg.clone());
                s.last_event = msg.clone();
                print_flushed(&msg);
            },
        )),
    };

    let breadcrumbs = render_breadcrumbs(s, cx, &actions, true);
    let toolbar = render_toolbar(
        s,
        cx,
        &actions,
        &s.filter_edit,
        |s: &mut FilesDemoState| &mut s.filter_edit,
        |s: &mut FilesDemoState| {
            let query = s.filter_edit.text.clone();
            s.browser.set_filter_query(&query);
        },
    );
    let config = FileViewConfig {
        show_meta_columns: true,
        enable_drag_out: true,
        show_breadcrumbs_nav: true,
    };
    let entries = render_entries(s, cx, &actions, &config);

    let (cached_icons, cached_bytes) = s.browser.icons().cached_stats();
    let status_bar = row()
        .key("files-status")
        .w_full()
        .px(space::S3)
        .py(space::S2)
        .gap(space::S3)
        .center_y()
        .fill(t.card)
        .border(hair, t.separator)
        .child(
            text(format!(
                "{} items | icons: {} ({} B)",
                s.browser.visible_entries().len(),
                cached_icons,
                cached_bytes
            ))
            .font(type_::LABEL)
            .color(t.text_secondary),
        )
        .child(spacer())
        .child(
            text(s.last_event.clone())
                .key("files-last-event")
                .font(type_::LABEL)
                .color(t.text_secondary),
        );

    col()
        .key("files-root")
        .role("window")
        .label("Rune Files Demo")
        .w_full()
        .h_full()
        .fill(t.bg)
        .focusable(true)
        .on_key(handle_key)
        .child(breadcrumbs)
        .child(toolbar)
        .child(entries)
        .child(status_bar)
}

fn handle_key(s: &mut FilesDemoState, ev: &KeyEvent, _: &mut Tx) -> bool {
    match ev.key {
        Key::Down => {
            s.browser.move_selection(1);
            true
        }
        Key::Up => {
            s.browser.move_selection(-1);
            true
        }
        Key::PageDown => {
            s.browser.move_selection(16);
            true
        }
        Key::PageUp => {
            s.browser.move_selection(-16);
            true
        }
        Key::Home => {
            s.browser.select_index(0);
            true
        }
        Key::End => {
            let len = s.browser.visible_entries().len();
            if len > 0 {
                s.browser.select_index(len - 1);
            }
            true
        }
        Key::Backspace => {
            s.browser.navigate_up();
            true
        }
        Key::Function(5) => {
            s.browser.refresh();
            true
        }
        Key::Enter => {
            if let Some(entry) = s.browser.selected_entry().cloned()
                && entry.kind.is_dir()
            {
                s.browser.navigate_to(entry.path);
            }
            true
        }
        Key::Left if ev.mods.alt => {
            s.browser.go_back();
            true
        }
        Key::Right if ev.mods.alt => {
            s.browser.go_forward();
            true
        }
        Key::Text(ref ch) if ch == "v" => {
            s.browser.toggle_view_mode();
            true
        }
        Key::Text(ref ch) if ch == "1" => {
            s.browser.set_sort_key(SortKey::Name);
            true
        }
        Key::Text(ref ch) if ch == "2" => {
            s.browser.set_sort_key(SortKey::Size);
            true
        }
        Key::Text(ref ch) if ch == "3" => {
            s.browser.set_sort_key(SortKey::Modified);
            true
        }
        Key::Text(ref ch) if ch == "o" => {
            s.browser.toggle_sort_order();
            true
        }
        Key::Text(ref ch) if ch == "h" => {
            s.browser.toggle_hidden();
            true
        }
        Key::Text(ref ch) if ch == "r" => {
            s.browser.refresh();
            true
        }
        Key::Text(ref ch) if ch == "[" => {
            s.browser.go_back();
            true
        }
        Key::Text(ref ch) if ch == "]" => {
            s.browser.go_forward();
            true
        }
        _ => false,
    }
}

fn main() {
    if let Some(icon_path) = arg_value("--dump-icon=") {
        run_dump_icon(&icon_path);
        return;
    }

    let initial_dir = arg_value("--dir=")
        .map(PathBuf::from)
        .or_else(|| std::env::current_dir().ok())
        .unwrap_or_else(|| PathBuf::from("/"));

    if has_flag("--dump-listing") {
        run_dump_listing(initial_dir);
        return;
    }

    #[cfg(feature = "fault-hooks")]
    if has_flag("--check-drop-timeout") {
        let stall_ms = arg_value("--stall-worker-ms=")
            .and_then(|v| v.parse::<u64>().ok())
            .unwrap_or(3000)
            .min(10_000);
        let mut browser = FileBrowser::new(initial_dir, Arc::new(|| {}));
        browser.set_listing_stall(Duration::from_millis(stall_ms));
        browser.start_initial_load();
        std::thread::sleep(Duration::from_millis(120));
        let start = rune::time::now();
        drop(browser);
        let elapsed_ms = start.elapsed().as_millis();
        print_flushed(&format!(
            "DROP_TIMEOUT_CHECK stall_ms={stall_ms} drop_ms={elapsed_ms}"
        ));
        return;
    }

    let headless_snap = is_headless_snap_mode();
    let loading_state = has_flag("--loading-state");
    let wait_icons = has_flag("--wait-icons") || headless_snap;
    let initial_scale = parse_scale();
    let initial_view = parse_view_mode();
    let initial_sort = parse_sort_key();
    let initial_order = parse_sort_order();
    let initial_hidden = has_flag("--hidden");
    let initial_filter = arg_value("--filter=").unwrap_or_default();

    let app = App::new(AppSpec::new(
        "Rune Files Demo",
        (680.0, 460.0),
        || unreachable!(),
        files_view,
    ));
    let app_handle = app.handle();
    let notify_handle = app_handle.clone();
    let notify: Arc<dyn Fn() + Send + Sync> = Arc::new(move || {
        notify_handle.update(|s: &mut FilesDemoState, _| {
            s.browser.drain_worker();
        });
    });

    let init_dir = std::sync::Mutex::new(Some(initial_dir));
    let app = app.init(move || {
        let dir = init_dir
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
            .unwrap_or_else(|| PathBuf::from("/"));
        let mut browser = FileBrowser::new(dir, Arc::clone(&notify));
        browser.view_mode = initial_view;
        browser.sort_key = initial_sort;
        browser.sort_order = initial_order;
        browser.show_hidden = initial_hidden;
        if !initial_filter.is_empty() {
            browser.set_filter_query(&initial_filter);
        }
        if loading_state {
            browser.force_loading_state();
        } else {
            browser.start_initial_load();
            if headless_snap {
                browser.wait_for_listing(WORKER_WAIT_TIMEOUT);
                if wait_icons {
                    let px = match browser.view_mode {
                        ViewMode::Icons => (ICON_PIXEL_SIZE as f32 * initial_scale)
                            .round()
                            .clamp(32.0, 1024.0) as u32,
                        ViewMode::List => (16.0 * initial_scale).round().clamp(16.0, 1024.0) as u32,
                    };
                    for entry in browser.visible_entries() {
                        drop(browser.icons().get_or_request(&entry.path, px));
                    }
                    browser.wait_for_icons(WORKER_WAIT_TIMEOUT);
                }
            }
        }
        FilesDemoState {
            browser,
            filter_edit: TextEdit::new(&initial_filter),
            last_event: "Ready".to_owned(),
            drag_starts: 0,
            drag_ends: 0,
        }
    });

    let ready_handle = app_handle.clone();
    let app = app.on_ready(move |_| {
        ready_handle.update(|s: &mut FilesDemoState, tx| {
            s.browser.drain_worker();
            tx.focus("files-root", false);
        });
        print_flushed(&format!("FILES_DEMO_PID={}", std::process::id()));
        print_flushed("FILES_DEMO_READY");
    });

    app.run();
}
