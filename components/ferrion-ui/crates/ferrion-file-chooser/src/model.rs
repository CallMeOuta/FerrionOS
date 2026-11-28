#![forbid(unsafe_code)]

use std::path::PathBuf;
use std::sync::Arc;

use rune::file_dialog::chooser::{
    ChooserReply, ChooserRequest, GrantMode, MAX_PATH_BYTES, is_plain_file_name,
};
use rune::{FileDialogKind, TextEdit};
use rune_files::{EntryKind, FileBrowser, ListingState, StatOutcome};

pub struct ChooserModel {
    pub kind: FileDialogKind,
    pub title: String,
    pub filters: Vec<(String, Vec<String>)>,
    pub active_filter: Option<usize>,
    pub browser: FileBrowser,
    pub save_name: TextEdit,
    pub inline_error: Option<String>,
    pub overwrite_confirm: Option<PathBuf>,
    pub decided: Option<ChooserReply>,
    pending_save_stat: Option<(u64, PathBuf)>,
}

impl ChooserModel {
    pub fn from_request(req: ChooserRequest, notify: Arc<dyn Fn() + Send + Sync>) -> Self {
        let title = if req.options.title.is_empty() {
            match req.kind {
                FileDialogKind::Open => "Open File".to_owned(),
                FileDialogKind::Save => "Save File".to_owned(),
                FileDialogKind::Folder => "Choose Folder".to_owned(),
            }
        } else {
            req.options.title
        };
        let initial_dir = req
            .options
            .directory
            .filter(|p| p.is_absolute())
            .or_else(|| std::env::current_dir().ok())
            .unwrap_or_else(|| PathBuf::from("/"));
        let active_filter = if req.kind == FileDialogKind::Folder || req.options.filters.is_empty()
        {
            None
        } else {
            Some(0)
        };
        let mut save_name = TextEdit::new(req.options.file_name.as_deref().unwrap_or(""));
        if req.kind == FileDialogKind::Save {
            save_name.focused = true;
        }
        let mut browser = FileBrowser::new(initial_dir, notify);
        browser.show_hidden = true;
        browser.dirs_only = req.kind == FileDialogKind::Folder;
        if let Some(idx) = active_filter
            && let Some((_, exts)) = req.options.filters.get(idx)
        {
            browser.ext_filter = Some(exts.clone());
        }
        Self {
            kind: req.kind,
            title,
            filters: req.options.filters,
            active_filter,
            browser,
            save_name,
            inline_error: None,
            overwrite_confirm: None,
            decided: None,
            pending_save_stat: None,
        }
    }

    pub fn drain_worker(&mut self) -> Option<ChooserReply> {
        let stats = self.browser.drain_worker();
        for outcome in stats {
            if let Some(reply) = self.apply_stat_outcome(outcome) {
                return Some(reply);
            }
        }
        None
    }

    fn apply_stat_outcome(&mut self, outcome: StatOutcome) -> Option<ChooserReply> {
        let (pending_id, pending_path) = self.pending_save_stat.as_ref()?;
        if *pending_id != outcome.id || *pending_path != outcome.path {
            return None;
        }
        let target = outcome.path;
        self.pending_save_stat = None;
        match outcome.kind {
            Some(EntryKind::Dir) => {
                self.inline_error = Some("Cannot overwrite an existing directory".to_owned());
                None
            }
            Some(_) => {
                self.inline_error = None;
                self.overwrite_confirm = Some(target);
                None
            }
            None => {
                let reply = ChooserReply::Ok {
                    mode: GrantMode::Write,
                    path: target,
                    overwrite_confirmed: false,
                };
                self.decided = Some(reply.clone());
                Some(reply)
            }
        }
    }

    pub fn active_filter_label(&self) -> String {
        let Some(idx) = self.active_filter else {
            return if self.kind == FileDialogKind::Folder {
                "Folders".to_owned()
            } else {
                "All files".to_owned()
            };
        };
        let Some((name, exts)) = self.filters.get(idx) else {
            return "All files".to_owned();
        };
        let joined = exts
            .iter()
            .map(|e| format!("*.{}", e.trim_start_matches('*').trim_start_matches('.')))
            .collect::<Vec<_>>()
            .join(", ");
        if name.is_empty() {
            joined
        } else {
            format!("{name} ({joined})")
        }
    }

    pub fn cycle_filter(&mut self) {
        if self.kind == FileDialogKind::Folder || self.filters.is_empty() {
            return;
        }
        self.active_filter = match self.active_filter {
            None => Some(0),
            Some(i) if i + 1 < self.filters.len() => Some(i + 1),
            Some(_) => None,
        };
        let exts = self
            .active_filter
            .and_then(|i| self.filters.get(i))
            .map(|(_, e)| e.clone());
        self.browser.set_ext_filter(exts);
    }

    pub fn navigate_up(&mut self) {
        self.inline_error = None;
        self.overwrite_confirm = None;
        self.pending_save_stat = None;
        self.browser.navigate_up();
    }

    pub fn navigate_to(&mut self, dir: PathBuf) {
        self.inline_error = None;
        self.overwrite_confirm = None;
        self.pending_save_stat = None;
        self.browser.navigate_to(dir);
    }

    pub fn on_entry_selected(&mut self, idx: usize) {
        self.inline_error = None;
        self.overwrite_confirm = None;
        self.pending_save_stat = None;
        if self.kind == FileDialogKind::Save
            && let Some(entry) = self.browser.visible_entries().get(idx)
            && !entry.kind.is_dir()
        {
            let focused = self.save_name.focused;
            self.save_name = TextEdit::new(&entry.name);
            self.save_name.focused = focused;
        }
    }

    pub fn select_index(&mut self, idx: usize) {
        self.browser.select_index(idx);
        self.on_entry_selected(idx);
    }

    pub fn move_selection(&mut self, delta: isize) {
        self.browser.move_selection(delta);
        if let Some(idx) = self.browser.selected {
            self.on_entry_selected(idx);
        }
    }

    pub fn activate_index(&mut self, idx: usize) -> Option<ChooserReply> {
        let item = self.browser.visible_entries().get(idx).cloned()?;
        if item.kind.is_dir() {
            self.navigate_to(item.path);
            return None;
        }
        match self.kind {
            FileDialogKind::Open => {
                let reply = ChooserReply::Ok {
                    mode: GrantMode::Read,
                    path: item.path,
                    overwrite_confirmed: false,
                };
                self.decided = Some(reply.clone());
                Some(reply)
            }
            FileDialogKind::Save => {
                let focused = self.save_name.focused;
                self.save_name = TextEdit::new(&item.name);
                self.save_name.focused = focused;
                self.confirm_primary()
            }
            FileDialogKind::Folder => None,
        }
    }

    pub fn confirm_primary(&mut self) -> Option<ChooserReply> {
        if let Some(target) = self.overwrite_confirm.take() {
            let reply = ChooserReply::Ok {
                mode: GrantMode::Write,
                path: target,
                overwrite_confirmed: true,
            };
            self.decided = Some(reply.clone());
            return Some(reply);
        }
        match self.kind {
            FileDialogKind::Open => {
                let idx = self.browser.selected?;
                self.activate_index(idx)
            }
            FileDialogKind::Folder => {
                if !self.browser.is_dir_ready() {
                    self.inline_error = Some("Selected folder is not accessible".to_owned());
                    return None;
                }
                let target = self
                    .browser
                    .selected_entry()
                    .filter(|e| e.kind.is_dir())
                    .map_or_else(|| self.browser.current_dir.clone(), |e| e.path.clone());
                let reply = ChooserReply::Ok {
                    mode: GrantMode::Dir,
                    path: target,
                    overwrite_confirmed: false,
                };
                self.decided = Some(reply.clone());
                Some(reply)
            }
            FileDialogKind::Save => self.try_save_target(),
        }
    }

    fn try_save_target(&mut self) -> Option<ChooserReply> {
        let name = self.save_name.text.trim();
        if !is_plain_file_name(name) {
            self.inline_error =
                Some("Enter a plain file name without '/' or relative segments".to_owned());
            return None;
        }
        if !self.browser.is_dir_ready() {
            self.inline_error = Some("Target directory is not accessible".to_owned());
            return None;
        }
        let target = self.browser.current_dir.join(name);
        let Some(target_str) = target.to_str() else {
            self.inline_error = Some("Target path is not valid UTF-8".to_owned());
            return None;
        };
        if target_str.len() > MAX_PATH_BYTES || target_str.contains('\0') {
            self.inline_error = Some("Target path exceeds maximum length".to_owned());
            return None;
        }
        let id = self.browser.request_stat(target.clone());
        self.pending_save_stat = Some((id, target));
        None
    }

    pub fn cancel_overwrite_or_dialog(&mut self) -> Option<ChooserReply> {
        if self.overwrite_confirm.take().is_some() {
            return None;
        }
        self.pending_save_stat = None;
        let reply = ChooserReply::Cancel;
        self.decided = Some(reply.clone());
        Some(reply)
    }

    pub fn can_confirm(&self) -> bool {
        if self.overwrite_confirm.is_some() {
            return true;
        }
        match self.kind {
            FileDialogKind::Open => self
                .browser
                .selected_entry()
                .is_some_and(|e| !e.kind.is_dir()),
            FileDialogKind::Folder => matches!(self.browser.listing, ListingState::Ready { .. }),
            FileDialogKind::Save => {
                self.browser.is_dir_ready() && is_plain_file_name(self.save_name.text.trim())
            }
        }
    }
}
