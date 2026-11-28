use std::path::PathBuf;
use std::rc::Rc;

use rune::tok::{self, radius, space, type_};
use rune::{
    Color, Cx, DragImage, DragItem, DragOutcome, El, SurfaceFit, TextEdit, Tx, col, el, row,
    spacer, text, text_input,
};

use crate::icons::ICON_PIXEL_SIZE;
use crate::model::{
    EntryKind, FileBrowser, FileEntry, ICON_GRID_COLS, ListingState, SortKey, ViewMode,
    format_modified, format_size,
};

pub struct FileViewConfig {
    pub show_meta_columns: bool,
    pub enable_drag_out: bool,
    pub show_breadcrumbs_nav: bool,
}

impl Default for FileViewConfig {
    fn default() -> Self {
        Self {
            show_meta_columns: true,
            enable_drag_out: true,
            show_breadcrumbs_nav: true,
        }
    }
}

pub type BrowserRefFn<S> = Rc<dyn Fn(&S) -> &FileBrowser>;
pub type BrowserMutFn<S> = Rc<dyn Fn(&mut S) -> &mut FileBrowser>;
pub type SelectFn<S> = Rc<dyn Fn(&mut S, usize)>;
pub type ActivateFn<S> = Rc<dyn Fn(&mut S, usize, &mut Tx)>;
pub type DragStartFn<S> = Rc<dyn Fn(&mut S, PathBuf, &mut Tx)>;
pub type DragEndFn<S> = Rc<dyn Fn(&mut S, DragOutcome, &mut Tx)>;

pub struct FileViewActions<S: 'static> {
    pub browser: BrowserRefFn<S>,
    pub browser_mut: BrowserMutFn<S>,
    pub on_select: Option<SelectFn<S>>,
    pub on_activate: ActivateFn<S>,
    pub on_drag_start: Option<DragStartFn<S>>,
    pub on_drag_end: Option<DragEndFn<S>>,
}

pub fn render_breadcrumbs<S: 'static>(
    s: &S,
    cx: &mut Cx<S>,
    actions: &FileViewActions<S>,
    show_nav_buttons: bool,
) -> El {
    let dark = cx.system_dark();
    let t = tok::theme(dark);
    let hair = 1.0 / cx.env().scale.max(1.0);
    let b = (actions.browser)(s);
    let crumbs = b.breadcrumbs();

    let mut bar = row()
        .key("path-bar")
        .w_full()
        .px(space::S3)
        .py(space::S2)
        .gap(space::S1)
        .center_y()
        .fill(t.bg)
        .border(hair, t.separator);

    if show_nav_buttons {
        let back_mut = Rc::clone(&actions.browser_mut);
        let fwd_mut = Rc::clone(&actions.browser_mut);
        let up_mut = Rc::clone(&actions.browser_mut);
        let ref_mut = Rc::clone(&actions.browser_mut);
        let back_fg = if b.can_go_back() {
            t.text
        } else {
            t.text_secondary
        };
        let fwd_fg = if b.can_go_forward() {
            t.text
        } else {
            t.text_secondary
        };
        bar = bar
            .child(
                row()
                    .key("btn-back")
                    .role("button")
                    .label("Back")
                    .px(space::S2)
                    .py(space::S1)
                    .radius(radius::SM)
                    .fill(t.control_off)
                    .child(text("<").font(type_::LABEL).color(back_fg))
                    .on_press(move |s: &mut S| {
                        (back_mut)(s).go_back();
                    }),
            )
            .child(
                row()
                    .key("btn-forward")
                    .role("button")
                    .label("Forward")
                    .px(space::S2)
                    .py(space::S1)
                    .radius(radius::SM)
                    .fill(t.control_off)
                    .child(text(">").font(type_::LABEL).color(fwd_fg))
                    .on_press(move |s: &mut S| {
                        (fwd_mut)(s).go_forward();
                    }),
            )
            .child(
                row()
                    .key("btn-up")
                    .role("button")
                    .label("Parent folder")
                    .px(space::S2)
                    .py(space::S1)
                    .radius(radius::SM)
                    .fill(t.control_off)
                    .child(text("Up").font(type_::LABEL).color(t.text))
                    .on_press(move |s: &mut S| {
                        (up_mut)(s).navigate_up();
                    }),
            )
            .child(
                row()
                    .key("btn-refresh")
                    .role("button")
                    .label("Refresh")
                    .px(space::S2)
                    .py(space::S1)
                    .radius(radius::SM)
                    .fill(t.control_off)
                    .child(text("Refresh").font(type_::LABEL).color(t.text))
                    .on_press(move |s: &mut S| {
                        (ref_mut)(s).refresh();
                    }),
            );
    }

    let crumb_count = crumbs.len();
    for (idx, crumb) in crumbs.into_iter().enumerate() {
        let is_last = idx + 1 == crumb_count;
        let target_path = crumb.path;
        let nav_mut = Rc::clone(&actions.browser_mut);
        let fg = if is_last { t.text } else { t.text_secondary };
        bar = bar.child(
            row()
                .key(format!("crumb-{idx}"))
                .role("button")
                .label(format!("Folder {}", crumb.label))
                .px(space::S2)
                .py(space::S1)
                .radius(radius::SM)
                .fill(if is_last { t.card } else { Color::TRANSPARENT })
                .child(text(crumb.label).font(type_::LABEL).color(fg))
                .on_press(move |s: &mut S| {
                    (nav_mut)(s).navigate_to(target_path.clone());
                }),
        );
        if !is_last && idx > 0 {
            bar = bar.child(text("/").font(type_::LABEL).color(t.text_secondary));
        }
    }

    bar
}

pub fn render_toolbar<S: 'static>(
    s: &S,
    cx: &mut Cx<S>,
    actions: &FileViewActions<S>,
    filter_edit: &TextEdit,
    on_filter_edit: impl Fn(&mut S) -> &mut TextEdit + 'static,
    on_filter_sync: impl Fn(&mut S) + 'static,
) -> El {
    let dark = cx.system_dark();
    let t = tok::theme(dark);
    let accent = tok::accent(0, dark);
    let scale = cx.env().scale.max(1.0);
    let hair = 1.0 / scale;
    let b = (actions.browser)(s);

    let list_mut = Rc::clone(&actions.browser_mut);
    let icon_mut = Rc::clone(&actions.browser_mut);
    let name_mut = Rc::clone(&actions.browser_mut);
    let size_mut = Rc::clone(&actions.browser_mut);
    let mod_mut = Rc::clone(&actions.browser_mut);
    let order_mut = Rc::clone(&actions.browser_mut);
    let hidden_mut = Rc::clone(&actions.browser_mut);

    let filter_sync = Rc::new(on_filter_sync);
    let sync_submit = Rc::clone(&filter_sync);

    let mode_btn = |key: &'static str, label: &'static str, active: bool| {
        row()
            .key(key)
            .role("button")
            .label(label)
            .px(space::S2)
            .py(space::S1)
            .radius(radius::SM)
            .fill(if active { accent } else { t.control_off })
            .child(
                text(label)
                    .font(type_::LABEL)
                    .color(if active { Color::WHITE } else { t.text }),
            )
    };

    let sort_btn = |key: &'static str, sk: SortKey| {
        let active = b.sort_key == sk;
        row()
            .key(key)
            .role("button")
            .label(format!("Sort by {}", sk.label()))
            .px(space::S2)
            .py(space::S1)
            .radius(radius::SM)
            .fill(if active { accent } else { t.control_off })
            .child(text(sk.label()).font(type_::LABEL).color(if active {
                Color::WHITE
            } else {
                t.text
            }))
    };

    let filter_box = text_input(filter_edit, type_::LABEL.lh(20.0))
        .key("filter-input")
        .label("Filter files")
        .single_line()
        .w(140.0)
        .color(t.text)
        .placeholder("Filter...", t.text_secondary)
        .on_edit(on_filter_edit)
        .on_submit(move |s: &mut S, _| {
            (sync_submit)(s);
        });

    row()
        .key("files-toolbar")
        .w_full()
        .px(space::S3)
        .py(space::S2)
        .gap(space::S2)
        .center_y()
        .fill(t.card)
        .border(hair, t.separator)
        .child(
            mode_btn("btn-view-list", "List", b.view_mode == ViewMode::List).on_press(
                move |s: &mut S| {
                    (list_mut)(s).set_view_mode(ViewMode::List);
                },
            ),
        )
        .child(
            mode_btn("btn-view-icons", "Icons", b.view_mode == ViewMode::Icons).on_press(
                move |s: &mut S| {
                    (icon_mut)(s).set_view_mode(ViewMode::Icons);
                },
            ),
        )
        .child(
            sort_btn("btn-sort-name", SortKey::Name).on_press(move |s: &mut S| {
                (name_mut)(s).set_sort_key(SortKey::Name);
            }),
        )
        .child(
            sort_btn("btn-sort-size", SortKey::Size).on_press(move |s: &mut S| {
                (size_mut)(s).set_sort_key(SortKey::Size);
            }),
        )
        .child(
            sort_btn("btn-sort-modified", SortKey::Modified).on_press(move |s: &mut S| {
                (mod_mut)(s).set_sort_key(SortKey::Modified);
            }),
        )
        .child(
            row()
                .key("btn-sort-order")
                .role("button")
                .label(format!("Order {}", b.sort_order.label()))
                .px(space::S2)
                .py(space::S1)
                .radius(radius::SM)
                .fill(t.control_off)
                .child(text(b.sort_order.label()).font(type_::LABEL).color(t.text))
                .on_press(move |s: &mut S| {
                    (order_mut)(s).toggle_sort_order();
                }),
        )
        .child(
            row()
                .key("btn-hidden")
                .role("button")
                .label(if b.show_hidden {
                    "Hide dotfiles"
                } else {
                    "Show dotfiles"
                })
                .px(space::S2)
                .py(space::S1)
                .radius(radius::SM)
                .fill(if b.show_hidden { accent } else { t.control_off })
                .child(
                    text(if b.show_hidden {
                        "Hidden: On"
                    } else {
                        "Hidden: Off"
                    })
                    .font(type_::LABEL)
                    .color(if b.show_hidden { Color::WHITE } else { t.text }),
                )
                .on_press(move |s: &mut S| {
                    (hidden_mut)(s).toggle_hidden();
                }),
        )
        .child(spacer())
        .child(
            row()
                .key("filter-box")
                .px(space::S2)
                .py(space::S1)
                .radius(radius::SM)
                .fill(t.bg)
                .border(hair, t.separator)
                .child(filter_box),
        )
}

pub fn render_entries<S: 'static>(
    s: &S,
    cx: &mut Cx<S>,
    actions: &FileViewActions<S>,
    config: &FileViewConfig,
) -> El {
    let dark = cx.system_dark();
    let t = tok::theme(dark);
    let accent = tok::accent(0, dark);
    let scale = cx.env().scale.max(1.0);
    let hair = 1.0 / scale;
    let b = (actions.browser)(s);

    let mut list_box = col()
        .key("entry-list")
        .role("listbox")
        .label("Directory entries")
        .w_full()
        .grow(1.0)
        .px(space::S3)
        .py(space::S2)
        .gap(2.0);

    match &b.listing {
        ListingState::Loading => {
            list_box = list_box.child(
                row()
                    .key("dir-loading")
                    .role("status")
                    .label("Loading directory")
                    .w_full()
                    .px(space::S3)
                    .py(space::S3)
                    .radius(radius::SM)
                    .fill(t.card)
                    .child(text("Loading...").font(type_::BODY).color(t.text_secondary)),
            );
        }
        ListingState::Error(err_msg) => {
            list_box = list_box.child(
                row()
                    .key("dir-error")
                    .role("status")
                    .label(err_msg.clone())
                    .w_full()
                    .px(space::S3)
                    .py(space::S3)
                    .radius(radius::MD)
                    .fill(Color {
                        r: 0.45,
                        g: 0.12,
                        b: 0.14,
                        a: 0.9,
                    })
                    .child(text(err_msg.clone()).font(type_::BODY).color(Color::WHITE)),
            );
        }
        ListingState::Ready { .. } => {
            let entries = b.visible_entries();
            if entries.is_empty() {
                list_box = list_box.child(
                    row()
                        .key("dir-empty")
                        .role("status")
                        .label("No matching entries")
                        .w_full()
                        .px(space::S3)
                        .py(space::S3)
                        .child(
                            text("No matching entries")
                                .font(type_::BODY)
                                .color(t.text_secondary),
                        ),
                );
            } else {
                let start = b.scroll_offset.min(entries.len());
                let end = (start + b.visible_window_len()).min(entries.len());
                let slice = &entries[start..end];
                match b.view_mode {
                    ViewMode::List => {
                        let list_icon_px = (16.0 * scale).round().clamp(16.0, 1024.0) as u32;
                        for (offset, entry) in slice.iter().enumerate() {
                            let idx = start + offset;
                            list_box = list_box.child(render_list_row(
                                b,
                                entry,
                                idx,
                                b.selected == Some(idx),
                                dark,
                                accent,
                                list_icon_px,
                                actions,
                                config,
                            ));
                        }
                    }
                    ViewMode::Icons => {
                        let tile_icon_px =
                            (ICON_PIXEL_SIZE as f32 * scale).round().clamp(32.0, 1024.0) as u32;
                        for chunk_idx in 0..slice.len().div_ceil(ICON_GRID_COLS) {
                            let row_start = chunk_idx * ICON_GRID_COLS;
                            let row_end = (row_start + ICON_GRID_COLS).min(slice.len());
                            let mut grid_row = row()
                                .key(format!("icon-row-{chunk_idx}"))
                                .w_full()
                                .gap(space::S2);
                            for (pos, entry) in slice[row_start..row_end].iter().enumerate() {
                                let idx = start + row_start + pos;
                                grid_row = grid_row.child(render_icon_tile(
                                    b,
                                    entry,
                                    idx,
                                    b.selected == Some(idx),
                                    dark,
                                    hair,
                                    accent,
                                    tile_icon_px,
                                    actions,
                                    config,
                                ));
                            }
                            list_box = list_box.child(grid_row);
                        }
                    }
                }
            }
            if let Some(msg) = b.truncated_message() {
                list_box = list_box.child(
                    row()
                        .key("truncated-row")
                        .role("status")
                        .label(msg.clone())
                        .w_full()
                        .px(space::S3)
                        .py(space::S2)
                        .radius(radius::SM)
                        .fill(t.card)
                        .border(hair, t.separator)
                        .child(text(msg).font(type_::LABEL).color(t.text_secondary)),
                );
            }
        }
    }

    list_box
}

#[allow(clippy::too_many_arguments)]
fn render_list_row<S: 'static>(
    b: &FileBrowser,
    entry: &FileEntry,
    idx: usize,
    selected: bool,
    dark: bool,
    accent: Color,
    icon_px: u32,
    actions: &FileViewActions<S>,
    config: &FileViewConfig,
) -> El {
    let t = tok::theme(dark);
    let row_label = format!("{} {}", entry.kind.label(), entry.name);
    let row_bg = if selected {
        accent.alpha(0.85)
    } else {
        Color::TRANSPARENT
    };
    let row_fg = if selected { Color::WHITE } else { t.text };
    let meta_fg = if selected {
        Color::WHITE
    } else {
        t.text_secondary
    };

    let mut item = row()
        .key(format!("entry-{idx}"))
        .role("option")
        .label(row_label.clone())
        .w_full()
        .h(28.0)
        .px(space::S3)
        .gap(space::S2)
        .radius(radius::SM)
        .center_y()
        .fill(row_bg);

    if let Some(px) = b.icons().get_or_request(&entry.path, icon_px) {
        item = item.child(el().size(16.0, 16.0).pixels_fit(&px, SurfaceFit::Fit));
    }

    item = item.child(text(row_label).font(type_::BODY).color(row_fg));

    if config.show_meta_columns {
        item = item
            .child(spacer())
            .child(
                text(format_size(entry.kind, entry.size))
                    .font(type_::LABEL)
                    .color(meta_fg),
            )
            .child(
                text(format_modified(entry.modified_secs))
                    .font(type_::LABEL)
                    .color(meta_fg),
            );
    }

    attach_entry_handlers(
        item,
        idx,
        entry.path.clone(),
        actions,
        config.enable_drag_out,
    )
}

#[allow(clippy::too_many_arguments)]
fn render_icon_tile<S: 'static>(
    b: &FileBrowser,
    entry: &FileEntry,
    idx: usize,
    selected: bool,
    dark: bool,
    hair: f32,
    accent: Color,
    icon_px: u32,
    actions: &FileViewActions<S>,
    config: &FileViewConfig,
) -> El {
    let t = tok::theme(dark);
    let tile_bg = if selected { accent.alpha(0.85) } else { t.card };
    let fg = if selected { Color::WHITE } else { t.text };
    let sub_fg = if selected {
        Color::WHITE
    } else {
        t.text_secondary
    };
    let badge_bg = kind_badge_color(entry.kind);
    let tile_label = format!("{} {}", entry.kind.label(), entry.name);

    let icon_el = if let Some(px) = b.icons().get_or_request(&entry.path, icon_px) {
        el().size(32.0, 32.0).pixels_fit(&px, SurfaceFit::Fit)
    } else {
        row()
            .size(32.0, 32.0)
            .radius(radius::SM)
            .items_center()
            .justify_center()
            .fill(badge_bg)
            .child(
                text(short_kind_tag(entry.kind))
                    .font(type_::LABEL)
                    .color(Color::WHITE),
            )
    };

    let tile = col()
        .key(format!("entry-{idx}"))
        .role("option")
        .label(tile_label)
        .w(140.0)
        .h(88.0)
        .px(space::S2)
        .py(space::S2)
        .gap(space::S1)
        .items_center()
        .justify_center()
        .radius(radius::MD)
        .fill(tile_bg)
        .border(hair, t.separator)
        .child(icon_el)
        .child(text(entry.name.clone()).font(type_::LABEL).color(fg))
        .child(
            text(format_size(entry.kind, entry.size))
                .font(type_::LABEL)
                .color(sub_fg),
        );

    attach_entry_handlers(
        tile,
        idx,
        entry.path.clone(),
        actions,
        config.enable_drag_out,
    )
}

fn attach_entry_handlers<S: 'static>(
    mut el: El,
    idx: usize,
    entry_path: PathBuf,
    actions: &FileViewActions<S>,
    enable_drag_out: bool,
) -> El {
    let select_browser = Rc::clone(&actions.browser_mut);
    let on_select = actions.on_select.clone();
    let on_activate = Rc::clone(&actions.on_activate);
    el = el
        .on_press(move |s: &mut S| {
            (select_browser)(s).select_index(idx);
            if let Some(cb) = &on_select {
                cb(s, idx);
            }
        })
        .on_double_press_tx(move |s: &mut S, tx: &mut Tx| {
            on_activate(s, idx, tx);
        });

    if enable_drag_out {
        let drag_browser = Rc::clone(&actions.browser);
        let drag_start_cb = actions.on_drag_start.clone();
        let drag_end_cb = actions.on_drag_end.clone();
        let start_path = entry_path;
        el = el
            .drag_out(move |s: &S| {
                let entry = (drag_browser)(s).visible_entries().get(idx)?;
                let mut item = DragItem::new().file(entry.path.clone());
                if let Some(img) = make_drag_icon(entry.kind) {
                    item = item.image(img);
                }
                Some(item)
            })
            .on_drag_start(move |s: &mut S, tx: &mut Tx| {
                if let Some(cb) = &drag_start_cb {
                    cb(s, start_path.clone(), tx);
                }
            })
            .on_drag_end(move |s: &mut S, outcome: DragOutcome, tx: &mut Tx| {
                if let Some(cb) = &drag_end_cb {
                    cb(s, outcome, tx);
                }
            });
    }
    el
}

fn short_kind_tag(kind: EntryKind) -> &'static str {
    match kind {
        EntryKind::Dir => "DIR",
        EntryKind::File => "FIL",
        EntryKind::Symlink => "LNK",
        EntryKind::Other => "OTH",
    }
}

fn kind_badge_color(kind: EntryKind) -> Color {
    match kind {
        EntryKind::Dir => Color {
            r: 0.22,
            g: 0.45,
            b: 0.78,
            a: 1.0,
        },
        EntryKind::Symlink => Color {
            r: 0.56,
            g: 0.34,
            b: 0.74,
            a: 1.0,
        },
        EntryKind::File => Color {
            r: 0.26,
            g: 0.50,
            b: 0.36,
            a: 1.0,
        },
        EntryKind::Other => Color {
            r: 0.44,
            g: 0.44,
            b: 0.44,
            a: 1.0,
        },
    }
}

fn make_drag_icon(kind: EntryKind) -> Option<DragImage> {
    let rgba = match kind {
        EntryKind::Dir => [0x38, 0x73, 0xC7, 0xFF],
        EntryKind::Symlink => [0x8F, 0x57, 0xBD, 0xFF],
        EntryKind::File => [0x42, 0x80, 0x5C, 0xFF],
        EntryKind::Other => [0x70, 0x70, 0x70, 0xFF],
    };
    let mut pixels = Vec::with_capacity(24 * 24 * 4);
    for _ in 0..(24 * 24) {
        pixels.extend_from_slice(&rgba);
    }
    DragImage::rgba(24, 24, &pixels).map(|img| img.size(24.0, 24.0))
}
