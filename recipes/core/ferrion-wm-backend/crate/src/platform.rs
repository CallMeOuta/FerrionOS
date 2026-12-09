// SPDX-License-Identifier: MIT
// DRM and inputd integration follows Orbital src/core.rs and
// src/compositor/display.rs, and base graphics-ipc. Their notices are in LICENSE.
use std::collections::HashMap;
use std::fs::File;
use std::io::{self, Read, Write};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use drm::buffer::{Buffer as _, DrmFourcc};
use drm::control::{
    Device as _, ModeFlags, ModeTypeFlags, connector, crtc, dumbbuffer::DumbBuffer,
};
use drm::{ClientCapability, Device as _, DriverCapability};
use graphics_ipc::redox_uapi_exts::REDOX_DRM_CLIENT_CAP_HOTPLUG_EVENTS;
use graphics_ipc::{DrmHandle, RedoxDrmEvent};
use inputd::ControlHandle;

use crate::edid_identity::{EdidIdentity, parse_edid_identity};
use crate::event_queue::{EventQueue, MAX_ENTRIES_PER_WIRE, MAX_READ_WIRE_EVENTS};
use crate::flip_drain::DrainOutcome;
use crate::input::{InputState, OutputRect};
use crate::mode_policy::{is_reduced_blanking, resolve_mode};
use crate::presenter::{self, Presenter};
use crate::vt::{Consumer, ConsumerEvent};
use crate::{
    BackendEvent, CursorTiming, DisabledOutputInfo, DmabufFb, DmabufFbDesc, FlipCompletion, Input,
    MAX_MODES_PER_OUTPUT, MAX_OUTPUTS, OutputInfo, OutputMode, PresentMode, PresentPreference,
    Presentation, RequestedOutput,
};

pub struct Backend {
    input: Arc<Consumer>,
    display: Display,
    preference: PresentPreference,
    shared: Arc<Shared>,
    queue: Arc<EventQueue>,
    stop_writer: File,
    resume_writer: File,
    reader: Option<JoinHandle<()>>,
    epoch: Instant,
    vt: usize,
    display_generation: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ChangeReason {
    Hotplug,
    Handoff,
}

struct ActiveHead {
    id: u32,
    rect: OutputRect,
    cursor: Option<Cursor>,
}

struct ActiveOutput {
    drm: Arc<DrmHandle>,
    bounds: (u32, u32),
    heads: Vec<ActiveHead>,
    active_cursor_head: Option<u32>,
}

impl ActiveOutput {
    fn rects(&self) -> [OutputRect; MAX_OUTPUTS] {
        let mut rects = [OutputRect {
            x: 0,
            y: 0,
            width: 0,
            height: 0,
        }; MAX_OUTPUTS];
        for (slot, head) in rects.iter_mut().zip(self.heads.iter()) {
            *slot = head.rect;
        }
        rects
    }

    fn head_count(&self) -> usize {
        self.heads.len().min(MAX_OUTPUTS)
    }
}

enum DisplayPhase {
    Active(ActiveOutput),
    ChangeQueued(ActiveOutput, ChangeReason),
    ChangePending(Option<ActiveOutput>, ChangeReason),
    Stopped,
}

fn display_change_pending_err() -> io::Error {
    io::Error::new(io::ErrorKind::WouldBlock, "display change pending")
}

fn no_cursor_plane_err() -> io::Error {
    io::Error::new(io::ErrorKind::Unsupported, "no hardware cursor plane")
}

fn unknown_output_err() -> io::Error {
    io::Error::new(io::ErrorKind::NotFound, "unknown DRM output")
}

struct Shared {
    phase: Mutex<DisplayPhase>,
    changed: Condvar,
    failure: Mutex<Option<io::Error>>,
    wakeup: Box<dyn Fn() + Send + Sync>,
}

struct Head {
    info: OutputInfo,
    connector: connector::Handle,
    crtc: crtc::Handle,
    mode: drm::control::Mode,
    drm_modes: Vec<drm::control::Mode>,
    possible_crtcs: Vec<crtc::Handle>,
    presenter: Presenter,
}

struct DisabledHead {
    info: DisabledOutputInfo,
    connector: connector::Handle,
    drm_modes: Vec<drm::control::Mode>,
    possible_crtcs: Vec<crtc::Handle>,
}

struct Display {
    drm: Arc<DrmHandle>,
    preference: PresentPreference,
    present_mode: Option<PresentMode>,
    heads: Vec<Head>,
    output_infos: Vec<OutputInfo>,
    disabled_heads: Vec<DisabledHead>,
    disabled_infos: Vec<DisabledOutputInfo>,
    requested_outputs: HashMap<String, RequestedOutput>,
}

struct Cursor {
    drm: Arc<DrmHandle>,
    crtc: crtc::Handle,
    buffer: DumbBuffer,
    hotspot: (i32, i32),
    shown: bool,
}

const MAX_HOSTMEM_WAIT_ATTEMPTS: usize = 20;
const HOSTMEM_WAIT_STEP: Duration = Duration::from_millis(25);

fn open_display_waiting_for_console(
    input: &Consumer,
    preference: PresentPreference,
    requested: HashMap<String, RequestedOutput>,
) -> io::Result<(Display, ActiveOutput)> {
    let mut logged = false;
    for attempt in 0..MAX_HOSTMEM_WAIT_ATTEMPTS {
        assert!(attempt < MAX_HOSTMEM_WAIT_ATTEMPTS);
        match Display::open(input, preference, requested.clone()) {
            Ok(opened) => return Ok(opened),
            Err(err)
                if (err.kind() == io::ErrorKind::OutOfMemory
                    || err.raw_os_error() == Some(libc::ENOMEM))
                    && attempt + 1 < MAX_HOSTMEM_WAIT_ATTEMPTS =>
            {
                if !logged {
                    logged = true;
                    eprintln!(
                        "ferrion-wm-backend: ENOMEM opening display; waiting for console framebuffer release"
                    );
                }
                thread::sleep(HOSTMEM_WAIT_STEP);
            }
            Err(err) => return Err(err),
        }
    }
    Err(io::Error::from_raw_os_error(libc::ENOMEM))
}

impl Backend {
    pub fn open() -> io::Result<Self> {
        Self::open_with_config(|| {}, PresentPreference::DirtyFb, HashMap::new())
    }

    pub fn open_with_wakeup(wakeup: impl Fn() + Send + Sync + 'static) -> io::Result<Self> {
        Self::open_with_config(wakeup, PresentPreference::DirtyFb, HashMap::new())
    }

    pub fn open_with_presenter(
        wakeup: impl Fn() + Send + Sync + 'static,
        preference: PresentPreference,
    ) -> io::Result<Self> {
        Self::open_with_config(wakeup, preference, HashMap::new())
    }

    pub fn open_with_config(
        wakeup: impl Fn() + Send + Sync + 'static,
        preference: PresentPreference,
        requested: HashMap<String, RequestedOutput>,
    ) -> io::Result<Self> {
        let epoch = Instant::now();
        let (consumer, inherited) = Consumer::open_or_inherited()?;
        let vt = consumer.vt();
        let input = Arc::new(consumer);
        if !inherited {
            ControlHandle::new()?.activate_vt(vt)?;
        }
        let (display, output) = open_display_waiting_for_console(&input, preference, requested)?;
        let (stop_reader, stop_writer) = stop_pipe()?;
        let (resume_reader, resume_writer) = nonblocking_pipe()?;
        let shared = Arc::new(Shared {
            phase: Mutex::new(DisplayPhase::Active(output)),
            changed: Condvar::new(),
            failure: Mutex::new(None),
            wakeup: Box::new(wakeup),
        });
        let queue = Arc::new(EventQueue::new());
        let thread_input = Arc::clone(&input);
        let thread_shared = Arc::clone(&shared);
        let thread_queue = Arc::clone(&queue);
        let reader = thread::Builder::new()
            .name("ferrion-wm-input".into())
            .spawn(move || {
                if let Err(error) = read_input(
                    thread_input,
                    &thread_shared,
                    &thread_queue,
                    stop_reader,
                    resume_reader,
                    epoch,
                ) {
                    *thread_shared.failure.lock().unwrap() = Some(error);
                }
                thread_queue.close();
                (thread_shared.wakeup)();
            })?;
        let backend = Self {
            input,
            display,
            preference,
            shared,
            queue,
            stop_writer,
            resume_writer,
            reader: Some(reader),
            epoch,
            vt,
            display_generation: 0,
        };
        Ok(backend)
    }

    pub fn vt(&self) -> usize {
        self.vt
    }

    pub fn display_generation(&self) -> u64 {
        self.display_generation
    }

    pub fn outputs(&self) -> &[OutputInfo] {
        &self.display.output_infos
    }

    pub fn disabled_outputs(&self) -> &[DisabledOutputInfo] {
        &self.display.disabled_infos
    }

    pub fn set_requested_outputs(&mut self, requested: HashMap<String, RequestedOutput>) {
        self.display.requested_outputs = requested;
    }

    pub fn dimensions(&self) -> (u32, u32) {
        self.display
            .heads
            .first()
            .map(|head| (head.info.width, head.info.height))
            .unwrap_or((0, 0))
    }

    pub fn stride(&self) -> u32 {
        self.display
            .heads
            .first()
            .map(|head| head.presenter.stride())
            .unwrap_or(0)
    }

    pub fn stride_for(&self, output_id: u32) -> io::Result<u32> {
        let head = self
            .display
            .heads
            .iter()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        Ok(head.presenter.stride())
    }

    pub fn present_mode(&self) -> PresentMode {
        self.display.present_mode.unwrap_or(PresentMode::DirtyFb)
    }

    pub fn flip_in_flight(&self) -> bool {
        self.display
            .heads
            .first()
            .is_some_and(|head| head.presenter.flip_in_flight())
    }

    pub fn flip_in_flight_for(&self, output_id: u32) -> bool {
        self.display
            .heads
            .iter()
            .find(|head| head.info.id == output_id)
            .is_some_and(|head| head.presenter.flip_in_flight())
    }

    pub fn complete_flip(&mut self) -> io::Result<()> {
        self.check_failure()?;
        let head = self
            .display
            .heads
            .first_mut()
            .ok_or_else(unknown_output_err)?;
        head.presenter.complete_flip()
    }

    pub fn complete_flip_for(&mut self, crtc: u32) -> io::Result<bool> {
        self.check_failure()?;
        let Some(head) = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.crtc == crtc)
        else {
            return Ok(false);
        };
        if !head.presenter.flip_in_flight() {
            return Ok(false);
        }
        head.presenter.complete_flip()?;
        Ok(true)
    }

    pub fn now_us(&self) -> u64 {
        elapsed_us(self.epoch)
    }

    pub fn now_ns(&self) -> u64 {
        elapsed_ns(self.epoch)
    }

    pub fn refresh_period(&self) -> Option<Duration> {
        self.display
            .heads
            .first()
            .and_then(|head| head.info.refresh_interval())
    }

    pub fn refresh_period_for(&self, output_id: u32) -> io::Result<Option<Duration>> {
        let head = self
            .display
            .heads
            .iter()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        Ok(head.info.refresh_interval())
    }

    pub fn framebuffer_mut(&mut self) -> &mut [u8] {
        let phase = self.shared.phase.lock().unwrap();
        assert!(matches!(
            *phase,
            DisplayPhase::Active(_) | DisplayPhase::ChangeQueued(_, _)
        ));
        drop(phase);
        self.display.heads[0].presenter.framebuffer_mut()
    }

    pub fn framebuffer_mut_for(&mut self, output_id: u32) -> io::Result<&mut [u8]> {
        let phase = self.shared.phase.lock().unwrap();
        assert!(matches!(
            *phase,
            DisplayPhase::Active(_) | DisplayPhase::ChangeQueued(_, _)
        ));
        drop(phase);
        let head = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        Ok(head.presenter.framebuffer_mut())
    }

    pub fn present(&mut self) -> io::Result<Presentation> {
        let primary_id = self
            .display
            .heads
            .first()
            .ok_or_else(unknown_output_err)?
            .info
            .id;
        self.present_for(primary_id)
    }

    pub fn present_for(&mut self, output_id: u32) -> io::Result<Presentation> {
        self.check_failure()?;
        {
            let phase = self.shared.phase.lock().unwrap();
            match *phase {
                DisplayPhase::Active(_) => {}
                DisplayPhase::ChangeQueued(_, _)
                | DisplayPhase::ChangePending(_, _)
                | DisplayPhase::Stopped => {
                    return Err(display_change_pending_err());
                }
            }
        }
        let started_us = self.now_us();
        let epoch = self.epoch;
        let head = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        let result = head.presenter.present(started_us, || elapsed_us(epoch));
        match result {
            Ok(presentation) => Ok(presentation),
            Err(error) => {
                let phase = self.shared.phase.lock().unwrap();
                if matches!(*phase, DisplayPhase::Active(_)) {
                    Err(error)
                } else {
                    Err(display_change_pending_err())
                }
            }
        }
    }

    pub fn import_dmabuf_fb_for(
        &mut self,
        output_id: u32,
        dmabuf_fd: BorrowedFd<'_>,
        desc: DmabufFbDesc,
    ) -> io::Result<DmabufFb> {
        self.check_failure()?;
        {
            let phase = self.shared.phase.lock().unwrap();
            match *phase {
                DisplayPhase::Active(_) => {}
                DisplayPhase::ChangeQueued(_, _)
                | DisplayPhase::ChangePending(_, _)
                | DisplayPhase::Stopped => {
                    return Err(display_change_pending_err());
                }
            }
        }
        let head = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        head.presenter.import_dmabuf_fb(dmabuf_fd, desc)
    }

    pub fn destroy_dmabuf_fb_for(&mut self, output_id: u32, fb: DmabufFb) -> io::Result<()> {
        let head = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        head.presenter.destroy_dmabuf_fb(fb)
    }

    pub fn destroy_all_dmabuf_fbs(&mut self) {
        for head in &mut self.display.heads {
            head.presenter.destroy_all_dmabuf_fbs();
        }
    }

    pub fn present_dmabuf_for(&mut self, output_id: u32, fb: DmabufFb) -> io::Result<Presentation> {
        self.check_failure()?;
        {
            let phase = self.shared.phase.lock().unwrap();
            match *phase {
                DisplayPhase::Active(_) => {}
                DisplayPhase::ChangeQueued(_, _)
                | DisplayPhase::ChangePending(_, _)
                | DisplayPhase::Stopped => {
                    return Err(display_change_pending_err());
                }
            }
        }
        let started_us = self.now_us();
        let head = self
            .display
            .heads
            .iter_mut()
            .find(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        let result = head.presenter.present_dmabuf(fb, started_us);
        match result {
            Ok(presentation) => Ok(presentation),
            Err(error) => {
                let phase = self.shared.phase.lock().unwrap();
                if matches!(*phase, DisplayPhase::Active(_)) {
                    Err(error)
                } else {
                    Err(display_change_pending_err())
                }
            }
        }
    }

    fn deliver_event(&mut self, event: BackendEvent) -> BackendEvent {
        if matches!(event, BackendEvent::DisplayChanged) {
            let mut phase = self.shared.phase.lock().unwrap();
            let prev = std::mem::replace(&mut *phase, DisplayPhase::Stopped);
            match prev {
                DisplayPhase::ChangeQueued(output, reason) => {
                    *phase = DisplayPhase::ChangePending(Some(output), reason);
                }
                _ => unreachable!("DisplayChanged received outside ChangeQueued"),
            }
        }
        event
    }

    pub fn try_event(&mut self) -> io::Result<Option<BackendEvent>> {
        self.check_failure()?;
        match self.queue.pop_event() {
            Ok(outcome) => {
                if outcome.resume_reader {
                    signal_nonblocking_pipe(&mut self.resume_writer);
                }
                if let Some(summary) = outcome.log_summary {
                    eprintln!(
                        "ferrion-wm-backend: input queue coalesced={} pauses={} resumes={}",
                        summary
                            .coalesced_motion
                            .saturating_add(summary.coalesced_timing),
                        summary.pauses,
                        summary.resumes
                    );
                }
                Ok(outcome.event.map(|event| self.deliver_event(event)))
            }
            Err(()) => {
                self.check_failure()?;
                Err(io::Error::new(
                    io::ErrorKind::BrokenPipe,
                    "input reader stopped",
                ))
            }
        }
    }

    pub fn cursor_size(&self) -> io::Result<(u32, u32)> {
        let primary_id = self
            .display
            .heads
            .first()
            .ok_or_else(unknown_output_err)?
            .info
            .id;
        self.cursor_size_for(primary_id)
    }

    pub fn cursor_size_for(&self, output_id: u32) -> io::Result<(u32, u32)> {
        let phase = self.shared.phase.lock().unwrap();
        match &*phase {
            DisplayPhase::Active(output) | DisplayPhase::ChangeQueued(output, _) => {
                let head = output
                    .heads
                    .iter()
                    .find(|head| head.id == output_id)
                    .ok_or_else(unknown_output_err)?;
                let Some(cursor) = &head.cursor else {
                    return Err(no_cursor_plane_err());
                };
                Ok((cursor.buffer.size().0, cursor.buffer.size().1))
            }
            DisplayPhase::ChangePending(_, _) | DisplayPhase::Stopped => {
                Err(display_change_pending_err())
            }
        }
    }

    pub fn set_cursor(
        &mut self,
        pixels: Option<&[u8]>,
        size: (u32, u32),
        hotspot: (i32, i32),
    ) -> io::Result<()> {
        let primary_id = self
            .display
            .heads
            .first()
            .ok_or_else(unknown_output_err)?
            .info
            .id;
        self.set_cursor_for(primary_id, pixels, size, hotspot)
    }

    pub fn set_cursor_for(
        &mut self,
        output_id: u32,
        pixels: Option<&[u8]>,
        size: (u32, u32),
        hotspot: (i32, i32),
    ) -> io::Result<()> {
        self.check_failure()?;
        let mut phase = self.shared.phase.lock().unwrap();
        let output = match &mut *phase {
            DisplayPhase::Active(output) => output,
            DisplayPhase::ChangeQueued(_, _)
            | DisplayPhase::ChangePending(_, _)
            | DisplayPhase::Stopped => {
                return Err(display_change_pending_err());
            }
        };
        let active_head = output.active_cursor_head;
        let head = output
            .heads
            .iter_mut()
            .find(|head| head.id == output_id)
            .ok_or_else(unknown_output_err)?;
        let Some(cursor) = head.cursor.as_mut() else {
            return Err(no_cursor_plane_err());
        };
        let Some(pixels) = pixels else {
            cursor.shown = false;
            #[allow(deprecated)]
            return cursor
                .drm
                .set_cursor2(cursor.crtc, None::<&DumbBuffer>, (0, 0));
        };
        let (width, height) = size;
        let bytes = u64::from(width) * u64::from(height) * 4;
        if width == 0
            || height == 0
            || width > cursor.buffer.size().0
            || height > cursor.buffer.size().1
            || bytes != pixels.len() as u64
            || hotspot.0 < 0
            || hotspot.1 < 0
            || hotspot.0 as u32 >= width
            || hotspot.1 as u32 >= height
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "cursor image does not fit its plane",
            ));
        }
        let pitch = cursor.buffer.pitch() as usize;
        {
            let mut mapping = cursor.drm.map_dumb_buffer(&mut cursor.buffer)?;
            mapping.fill(0);
            let row_bytes = width as usize * 4;
            for (row, source) in pixels.chunks_exact(row_bytes).enumerate() {
                mapping[row * pitch..row * pitch + row_bytes].copy_from_slice(source);
            }
        }
        cursor.hotspot = hotspot;
        cursor.shown = true;
        if active_head == Some(output_id) || active_head.is_none() {
            #[allow(deprecated)]
            cursor
                .drm
                .set_cursor2(cursor.crtc, Some(&cursor.buffer), hotspot)?;
            if active_head.is_none() {
                output.active_cursor_head = Some(output_id);
            }
        }
        Ok(())
    }

    fn drain_head_flip(&mut self, crtc: u32) -> io::Result<()> {
        let still_in_flight = self
            .display
            .heads
            .iter()
            .find(|head| head.info.crtc == crtc)
            .is_some_and(|head| head.presenter.flip_in_flight());
        if !still_in_flight {
            return Ok(());
        }
        let total_ms =
            (presenter::MAX_DRAIN_POLL_ROUNDS as u64) * (presenter::DRAIN_POLL_TIMEOUT_MS as u64);
        let (outcome, has_more) = self.queue.drain_flip(crtc, Duration::from_millis(total_ms));
        match outcome {
            DrainOutcome::Completed => {
                if let Some(head) = self
                    .display
                    .heads
                    .iter_mut()
                    .find(|head| head.info.crtc == crtc)
                {
                    let _ = head.presenter.complete_flip();
                }
                if has_more {
                    (self.shared.wakeup)();
                }
                Ok(())
            }
            DrainOutcome::DisplayChanged => {
                (self.shared.wakeup)();
                Err(display_change_pending_err())
            }
            DrainOutcome::TimedOut => {
                if let Some(head) = self
                    .display
                    .heads
                    .iter_mut()
                    .find(|head| head.info.crtc == crtc)
                {
                    eprintln!("ferrion-wm-backend: timed out draining page flip on crtc {crtc}");
                    head.presenter.clear_in_flight();
                }
                if has_more {
                    (self.shared.wakeup)();
                }
                Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "timed out draining page flip",
                ))
            }
            DrainOutcome::Disconnected => {
                self.check_failure()?;
                Err(io::Error::new(
                    io::ErrorKind::BrokenPipe,
                    "input reader stopped",
                ))
            }
        }
    }

    pub fn set_output_mode(&mut self, output_id: u32, mode_index: usize) -> io::Result<OutputInfo> {
        self.check_failure()?;
        let (head_idx, crtc, needs_drain) = {
            let idx = self
                .display
                .heads
                .iter()
                .position(|head| head.info.id == output_id)
                .ok_or_else(unknown_output_err)?;
            let head = &self.display.heads[idx];
            if mode_index >= head.info.modes.len() {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "mode index out of range",
                ));
            }
            if head.info.current_mode == mode_index {
                return Ok(head.info.clone());
            }
            (idx, head.info.crtc, head.presenter.flip_in_flight())
        };
        if needs_drain {
            self.drain_head_flip(crtc)?;
        }
        let mut phase = self.shared.phase.lock().unwrap();
        let active_output = match &mut *phase {
            DisplayPhase::Active(output) => output,
            DisplayPhase::ChangeQueued(_, _)
            | DisplayPhase::ChangePending(_, _)
            | DisplayPhase::Stopped => {
                return Err(display_change_pending_err());
            }
        };
        let head = &mut self.display.heads[head_idx];
        assert_eq!(head.info.id, output_id);
        let target_drm_mode = head.drm_modes[mode_index];
        let target_mode = head.info.modes[mode_index];
        let chosen_mode = self.display.present_mode.unwrap_or(PresentMode::DirtyFb);
        let new_presenter = match presenter::open_presenter_with_mode(
            Arc::clone(&self.display.drm),
            head.crtc,
            head.connector,
            target_drm_mode,
            chosen_mode,
        ) {
            Ok(presenter) => presenter,
            Err(error) => {
                eprintln!(
                    "ferrion-wm-backend: modeset failed on {} ({}x{}@{}): {error}; keeping {}x{}@{}",
                    head.info.name,
                    target_mode.width,
                    target_mode.height,
                    target_mode.refresh_mhz,
                    head.info.width,
                    head.info.height,
                    head.info.refresh_mhz
                );
                return Err(error);
            }
        };
        log_modeset(&head.info.name, &target_mode, "runtime");
        let identity = read_connector_edid_identity(&self.display.drm, head.connector);
        head.presenter = new_presenter;
        head.mode = target_drm_mode;
        head.info.make = identity.make;
        head.info.model = identity.model;
        head.info.serial = identity.serial;
        head.info.width = target_mode.width;
        head.info.height = target_mode.height;
        head.info.refresh_mhz = target_mode.refresh_mhz;
        head.info.current_mode = mode_index;
        self.display.output_infos = sync_active_layout(&mut self.display.heads, active_output);
        Ok(self.display.heads[head_idx].info.clone())
    }

    pub fn set_output_enabled(
        &mut self,
        output_id: u32,
        enabled: bool,
    ) -> io::Result<Option<OutputInfo>> {
        self.check_failure()?;
        if !enabled {
            if self
                .display
                .disabled_heads
                .iter()
                .any(|head| head.info.id == output_id)
            {
                return Ok(None);
            }
            let (head_idx, crtc, needs_drain) = {
                let idx = self
                    .display
                    .heads
                    .iter()
                    .position(|head| head.info.id == output_id)
                    .ok_or_else(unknown_output_err)?;
                let head = &self.display.heads[idx];
                (idx, head.info.crtc, head.presenter.flip_in_flight())
            };
            if needs_drain {
                self.drain_head_flip(crtc)?;
            }
            let mut phase = self.shared.phase.lock().unwrap();
            let active_output = match &mut *phase {
                DisplayPhase::Active(output) => output,
                DisplayPhase::ChangeQueued(_, _)
                | DisplayPhase::ChangePending(_, _)
                | DisplayPhase::Stopped => {
                    return Err(display_change_pending_err());
                }
            };
            let head = self.display.heads.remove(head_idx);
            head.presenter.disable_crtc();
            drop(head.presenter);
            if let Some(pos) = active_output.heads.iter().position(|h| h.id == output_id) {
                let removed = active_output.heads.remove(pos);
                if let Some(cursor) = removed.cursor {
                    #[allow(deprecated)]
                    let _ = cursor
                        .drm
                        .set_cursor2(cursor.crtc, None::<&DumbBuffer>, (0, 0));
                }
            }
            if active_output.active_cursor_head == Some(output_id) {
                active_output.active_cursor_head = active_output
                    .heads
                    .iter()
                    .find_map(|h| h.cursor.as_ref().map(|_| h.id));
            }
            self.display.disabled_heads.push(DisabledHead {
                info: DisabledOutputInfo {
                    id: head.info.id,
                    name: head.info.name,
                    make: head.info.make,
                    model: head.info.model,
                    serial: head.info.serial,
                    mm_width: head.info.mm_width,
                    mm_height: head.info.mm_height,
                    modes: head.info.modes,
                    preferred_mode: head.info.preferred_mode,
                },
                connector: head.connector,
                drm_modes: head.drm_modes,
                possible_crtcs: head.possible_crtcs,
            });
            self.display.disabled_infos = self
                .display
                .disabled_heads
                .iter()
                .map(|head| head.info.clone())
                .collect();
            self.display.output_infos = sync_active_layout(&mut self.display.heads, active_output);
            return Ok(None);
        }

        if let Some(head) = self
            .display
            .heads
            .iter()
            .find(|head| head.info.id == output_id)
        {
            return Ok(Some(head.info.clone()));
        }
        let disabled_idx = self
            .display
            .disabled_heads
            .iter()
            .position(|head| head.info.id == output_id)
            .ok_or_else(unknown_output_err)?;
        let mut phase = self.shared.phase.lock().unwrap();
        let active_output = match &mut *phase {
            DisplayPhase::Active(output) => output,
            DisplayPhase::ChangeQueued(_, _)
            | DisplayPhase::ChangePending(_, _)
            | DisplayPhase::Stopped => {
                return Err(display_change_pending_err());
            }
        };
        let used_crtcs: Vec<crtc::Handle> = self.display.heads.iter().map(|h| h.crtc).collect();
        let disabled = &self.display.disabled_heads[disabled_idx];
        let Some((crtc, with_cursor)) =
            pick_crtc(&self.display.drm, &disabled.possible_crtcs, &used_crtcs)?
        else {
            return Err(io::Error::other("no free CRTC for output"));
        };
        let identity = read_connector_edid_identity(&self.display.drm, disabled.connector);
        let req = requested_for(
            &self.display.requested_outputs,
            &disabled.info.name,
            &identity,
        );
        let res =
            resolve_mode(&disabled.info.modes, req.and_then(|r| r.mode)).ok_or_else(|| {
                io::Error::new(io::ErrorKind::Unsupported, "output has no supported modes")
            })?;
        let target_drm_mode = disabled.drm_modes[res.index];
        let target_mode = disabled.info.modes[res.index];
        let (presenter, mode_choice) = match self.display.present_mode {
            None => {
                let (presenter, mode_choice, _hotplug) = presenter::open_presenter_probing(
                    Arc::clone(&self.display.drm),
                    crtc,
                    disabled.connector,
                    target_drm_mode,
                    self.display.preference,
                )?;
                self.display.present_mode = Some(mode_choice);
                (presenter, mode_choice)
            }
            Some(fixed_mode) => (
                presenter::open_presenter_with_mode(
                    Arc::clone(&self.display.drm),
                    crtc,
                    disabled.connector,
                    target_drm_mode,
                    fixed_mode,
                )?,
                fixed_mode,
            ),
        };
        log_modeset(&disabled.info.name, &target_mode, "runtime");
        let show_initial = active_output.active_cursor_head.is_none();
        let cursor = if with_cursor {
            Some(Cursor::new(
                Arc::clone(&self.display.drm),
                crtc,
                show_initial,
            )?)
        } else {
            None
        };
        let disabled = self.display.disabled_heads.remove(disabled_idx);
        let info = OutputInfo {
            id: disabled.info.id,
            crtc: u32::from(crtc),
            name: disabled.info.name,
            make: identity.make,
            model: identity.model,
            serial: identity.serial,
            width: target_mode.width,
            height: target_mode.height,
            refresh_mhz: target_mode.refresh_mhz,
            mm_width: disabled.info.mm_width,
            mm_height: disabled.info.mm_height,
            x: 0,
            y: 0,
            present_mode: mode_choice,
            has_cursor: cursor.is_some(),
            modes: disabled.info.modes,
            current_mode: res.index,
            preferred_mode: disabled.info.preferred_mode,
        };
        self.display.heads.push(Head {
            info,
            connector: disabled.connector,
            crtc,
            mode: target_drm_mode,
            drm_modes: disabled.drm_modes,
            possible_crtcs: disabled.possible_crtcs,
            presenter,
        });
        let new_id = self.display.heads.last().unwrap().info.id;
        if active_output.active_cursor_head.is_none() && cursor.is_some() {
            active_output.active_cursor_head = Some(new_id);
        }
        active_output.heads.push(ActiveHead {
            id: new_id,
            rect: OutputRect {
                x: 0,
                y: 0,
                width: target_mode.width,
                height: target_mode.height,
            },
            cursor,
        });
        self.display.disabled_infos = self
            .display
            .disabled_heads
            .iter()
            .map(|head| head.info.clone())
            .collect();
        self.display.output_infos = sync_active_layout(&mut self.display.heads, active_output);
        Ok(Some(self.display.heads.last().unwrap().info.clone()))
    }

    pub fn reconfigure(&mut self) -> io::Result<()> {
        self.check_failure()?;
        let mut phase = self.shared.phase.lock().unwrap();
        let (prev_output, reason) = match &mut *phase {
            DisplayPhase::ChangePending(prev_output, reason) => (prev_output.take(), *reason),
            _ => unreachable!("reconfigure requires ChangePending"),
        };
        let queue = Arc::clone(&self.queue);
        let shared = Arc::clone(&self.shared);
        let epoch = self.epoch;
        let mut on_other_flip = move |flip: FlipCompletion| {
            queue.push_flip(flip);
            (shared.wakeup)();
        };
        let (replacement, hotplug_seen) = match reason {
            ChangeReason::Hotplug => {
                self.display
                    .reconfigure_hotplug(prev_output, epoch, &mut on_other_flip)?
            }
            ChangeReason::Handoff => {
                for head in &mut self.display.heads {
                    head.presenter.drain_flip(false, epoch, |_| {});
                }
                drop(prev_output);
                let requested = self.display.requested_outputs.clone();
                let (display, replacement) =
                    Display::open(&self.input, self.preference, requested)?;
                self.display = display;
                self.display_generation = self.display_generation.wrapping_add(1);
                (replacement, false)
            }
        };
        if hotplug_seen {
            *phase = DisplayPhase::ChangeQueued(replacement, ChangeReason::Hotplug);
            drop(phase);
            self.queue.push_display_changed();
            (self.shared.wakeup)();
        } else {
            *phase = DisplayPhase::Active(replacement);
            self.shared.changed.notify_one();
        }
        Ok(())
    }

    fn check_failure(&self) -> io::Result<()> {
        let failure = self.shared.failure.lock().unwrap();
        if let Some(error) = failure.as_ref() {
            return Err(io::Error::new(error.kind(), error.to_string()));
        }
        Ok(())
    }
}

impl Drop for Backend {
    fn drop(&mut self) {
        let prev = {
            let mut phase = self.shared.phase.lock().unwrap();
            let prev = std::mem::replace(&mut *phase, DisplayPhase::Stopped);
            self.shared.changed.notify_one();
            prev
        };
        self.queue.close();
        let _ = self.stop_writer.write_all(&[1]);
        if let Some(reader) = self.reader.take() {
            let _ = reader.join();
        }
        if let DisplayPhase::Active(active) = prev {
            for head in active.heads {
                if let Some(cursor) = head.cursor {
                    #[allow(deprecated)]
                    let _ = cursor
                        .drm
                        .set_cursor2(cursor.crtc, None::<&DumbBuffer>, (0, 0));
                }
            }
        }
    }
}

const MAX_DISPLAY_OPEN_ATTEMPTS: usize = 4;
const MAX_CONNECTOR_PROPERTIES: usize = 64;

struct ConnectedCandidate {
    connector: connector::Handle,
    name: String,
    identity: EdidIdentity,
    modes: Vec<OutputMode>,
    drm_modes: Vec<drm::control::Mode>,
    preferred_mode: usize,
    mm_size: (u32, u32),
    possible_crtcs: Vec<crtc::Handle>,
}

fn read_connector_edid_identity(drm: &DrmHandle, connector: connector::Handle) -> EdidIdentity {
    let Ok(props) = drm.get_properties(connector) else {
        return EdidIdentity::default();
    };
    for (&property, &value) in props.iter().take(MAX_CONNECTOR_PROPERTIES) {
        let Ok(info) = drm.get_property(property) else {
            continue;
        };
        if info.name() == c"EDID" {
            if let Some(blob_id) = info.value_type().convert_value(value).as_blob() {
                if blob_id != 0 {
                    if let Ok(blob) = drm.get_property_blob(blob_id) {
                        return parse_edid_identity(&blob);
                    }
                }
            }
            break;
        }
    }
    EdidIdentity::default()
}

fn requested_for_key(
    map: &HashMap<String, RequestedOutput>,
    target: &str,
) -> Option<RequestedOutput> {
    if let Some(&req) = map.get(target) {
        return Some(req);
    }
    map.iter()
        .find(|(key, _)| key.eq_ignore_ascii_case(target))
        .map(|(_, &req)| req)
}

fn requested_for(
    map: &HashMap<String, RequestedOutput>,
    name: &str,
    identity: &EdidIdentity,
) -> Option<RequestedOutput> {
    if let Some(req) = requested_for_key(map, name) {
        return Some(req);
    }
    identity
        .format_make_model_serial()
        .and_then(|mms| requested_for_key(map, &mms))
}

fn log_modeset(name: &str, mode: &OutputMode, reason: &str) {
    eprintln!(
        "FERRION_MODESET output={name} mode={}x{}@{} reason={reason}",
        mode.width, mode.height, mode.refresh_mhz
    );
}

fn collect_connector_modes(
    info: &connector::Info,
    name: &str,
) -> (Vec<OutputMode>, Vec<drm::control::Mode>) {
    let mut modes = Vec::new();
    let mut drm_modes = Vec::new();
    let mut overflow_logged = false;
    for &mode in info.modes() {
        if mode.flags().contains(ModeFlags::INTERLACE) {
            continue;
        }
        let width = u32::from(mode.size().0);
        let height = u32::from(mode.size().1);
        if width == 0 || height == 0 {
            continue;
        }
        if modes.len() >= MAX_MODES_PER_OUTPUT {
            if !overflow_logged {
                eprintln!(
                    "ferrion-wm-backend: connector {name} lists more than {MAX_MODES_PER_OUTPUT} modes; ignoring extra modes"
                );
                overflow_logged = true;
            }
            continue;
        }
        let htotal = u32::from(mode.hsync().2);
        let vtotal = u32::from(mode.vsync().2);
        let clock_khz = mode.clock();
        let refresh_mhz = mode_refresh_mhz(&mode);
        let is_preferred = mode.mode_type().contains(ModeTypeFlags::PREFERRED);
        modes.push(OutputMode {
            width,
            height,
            refresh_mhz,
            clock_khz,
            htotal,
            vtotal,
            is_preferred,
            reduced_blanking: is_reduced_blanking(width, htotal),
        });
        drm_modes.push(mode);
    }
    assert_eq!(modes.len(), drm_modes.len());
    assert!(modes.len() <= MAX_MODES_PER_OUTPUT);
    (modes, drm_modes)
}

fn scan_connected(drm: &DrmHandle) -> io::Result<Vec<ConnectedCandidate>> {
    let resources = drm.resource_handles()?;
    let mut candidates = Vec::new();
    let mut overflow_logged = false;
    for &connector in resources.connectors() {
        let info = drm.get_connector(connector, true)?;
        if info.state() != connector::State::Connected {
            continue;
        }
        let name = format!("{}-{}", info.interface().as_str(), info.interface_id());
        let (modes, drm_modes) = collect_connector_modes(&info, &name);
        if modes.is_empty() {
            continue;
        }
        if candidates.len() >= MAX_OUTPUTS {
            if !overflow_logged {
                eprintln!(
                    "ferrion-wm-backend: more than {MAX_OUTPUTS} connected displays; extra connectors stay off"
                );
                overflow_logged = true;
            }
            continue;
        }
        let mut possible_crtcs = Vec::new();
        for &encoder in info.encoders() {
            for crtc in resources.filter_crtcs(drm.get_encoder(encoder)?.possible_crtcs()) {
                if !possible_crtcs.contains(&crtc) {
                    possible_crtcs.push(crtc);
                }
            }
        }
        if possible_crtcs.is_empty() {
            continue;
        }
        let preferred_mode = modes.iter().position(|m| m.is_preferred).unwrap_or(0);
        let mm_size = info.size().unwrap_or((0, 0));
        let identity = read_connector_edid_identity(drm, connector);
        candidates.push(ConnectedCandidate {
            connector,
            name,
            identity,
            modes,
            drm_modes,
            preferred_mode,
            mm_size,
            possible_crtcs,
        });
    }
    assert!(candidates.len() <= MAX_OUTPUTS);
    Ok(candidates)
}

fn pick_crtc(
    drm: &DrmHandle,
    possible: &[crtc::Handle],
    used: &[crtc::Handle],
) -> io::Result<Option<(crtc::Handle, bool)>> {
    let mut fallback = None;
    for &crtc in possible {
        if used.contains(&crtc) {
            continue;
        }
        if has_cursor(drm, crtc)? {
            return Ok(Some((crtc, true)));
        }
        if fallback.is_none() {
            fallback = Some((crtc, false));
        }
    }
    Ok(fallback)
}

fn mode_refresh_mhz(mode: &drm::control::Mode) -> u32 {
    let htotal = u128::from(mode.hsync().2);
    let vtotal = u128::from(mode.vsync().2);
    let clock_khz = u128::from(mode.clock());
    if clock_khz > 0 && htotal > 0 && vtotal > 0 {
        let denom = htotal.saturating_mul(vtotal);
        let mhz = (clock_khz.saturating_mul(1_000_000) + denom / 2) / denom;
        if mhz > 0 && mhz <= u128::from(u32::MAX) {
            return mhz as u32;
        }
    }
    0
}

fn assign_layout(heads: &mut [Head]) -> ((u32, u32), Vec<OutputInfo>) {
    let mut next_x: i32 = 0;
    let mut max_height: u32 = 0;
    let mut infos = Vec::with_capacity(heads.len());
    for head in heads.iter_mut() {
        head.info.x = next_x;
        head.info.y = 0;
        next_x = next_x.saturating_add(head.info.width as i32);
        max_height = max_height.max(head.info.height);
        infos.push(head.info.clone());
    }
    let total_width = next_x.max(0) as u32;
    ((total_width, max_height), infos)
}

fn sync_active_layout(heads: &mut [Head], active: &mut ActiveOutput) -> Vec<OutputInfo> {
    let (bounds, output_infos) = assign_layout(heads);
    active.bounds = bounds;
    for head in heads.iter() {
        if let Some(active_head) = active.heads.iter_mut().find(|h| h.id == head.info.id) {
            active_head.rect = OutputRect {
                x: head.info.x,
                y: head.info.y,
                width: head.info.width,
                height: head.info.height,
            };
        }
    }
    output_infos
}

fn modes_equal(a: &drm::control::Mode, b: &drm::control::Mode) -> bool {
    a.size() == b.size()
        && a.clock() == b.clock()
        && a.hsync() == b.hsync()
        && a.vsync() == b.vsync()
}

impl Display {
    fn open(
        input: &Consumer,
        preference: PresentPreference,
        requested_outputs: HashMap<String, RequestedOutput>,
    ) -> io::Result<(Self, ActiveOutput)> {
        let drm = Arc::new(DrmHandle::from_file(input.open_display()?)?);
        drm.set_client_capability(ClientCapability::UniversalPlanes, true)?;
        let _ = drm.set_client_capability(ClientCapability::CursorPlaneHotspot, true);
        drm_ffi::set_capability(
            drm.as_fd(),
            u64::from(REDOX_DRM_CLIENT_CAP_HOTPLUG_EVENTS),
            true,
        )?;
        for _ in 0..MAX_DISPLAY_OPEN_ATTEMPTS {
            let candidates = scan_connected(&drm)?;
            if candidates.is_empty() {
                return Err(io::Error::new(
                    io::ErrorKind::Unsupported,
                    "no connected DRM output",
                ));
            }
            let mut used_crtcs = Vec::with_capacity(candidates.len());
            let mut chosen_mode: Option<PresentMode> = None;
            let mut heads = Vec::with_capacity(candidates.len());
            let mut disabled_heads = Vec::new();
            let mut cursors: Vec<Option<Cursor>> = Vec::with_capacity(candidates.len());
            let mut hotplug_seen = false;
            for candidate in candidates {
                let req = requested_for(&requested_outputs, &candidate.name, &candidate.identity);
                if req.is_some_and(|r| !r.enabled) {
                    disabled_heads.push(DisabledHead {
                        info: DisabledOutputInfo {
                            id: u32::from(candidate.connector),
                            name: candidate.name,
                            make: candidate.identity.make,
                            model: candidate.identity.model,
                            serial: candidate.identity.serial,
                            mm_width: candidate.mm_size.0,
                            mm_height: candidate.mm_size.1,
                            modes: candidate.modes,
                            preferred_mode: candidate.preferred_mode,
                        },
                        connector: candidate.connector,
                        drm_modes: candidate.drm_modes,
                        possible_crtcs: candidate.possible_crtcs,
                    });
                    continue;
                }
                let Some((crtc, with_cursor)) =
                    pick_crtc(&drm, &candidate.possible_crtcs, &used_crtcs)?
                else {
                    continue;
                };
                let res = resolve_mode(&candidate.modes, req.and_then(|r| r.mode)).unwrap();
                let target_drm_mode = candidate.drm_modes[res.index];
                let target_mode = candidate.modes[res.index];
                let (presenter, mode_choice, seen) = match chosen_mode {
                    None => presenter::open_presenter_probing(
                        Arc::clone(&drm),
                        crtc,
                        candidate.connector,
                        target_drm_mode,
                        preference,
                    )?,
                    Some(fixed_mode) => (
                        presenter::open_presenter_with_mode(
                            Arc::clone(&drm),
                            crtc,
                            candidate.connector,
                            target_drm_mode,
                            fixed_mode,
                        )?,
                        fixed_mode,
                        false,
                    ),
                };
                log_modeset(&candidate.name, &target_mode, "startup");
                chosen_mode = Some(mode_choice);
                if seen {
                    hotplug_seen = true;
                }
                let is_primary = heads.is_empty();
                let cursor = if with_cursor {
                    Some(Cursor::new(Arc::clone(&drm), crtc, is_primary)?)
                } else {
                    None
                };
                used_crtcs.push(crtc);
                let info = OutputInfo {
                    id: u32::from(candidate.connector),
                    crtc: u32::from(crtc),
                    name: candidate.name,
                    make: candidate.identity.make,
                    model: candidate.identity.model,
                    serial: candidate.identity.serial,
                    width: target_mode.width,
                    height: target_mode.height,
                    refresh_mhz: target_mode.refresh_mhz,
                    mm_width: candidate.mm_size.0,
                    mm_height: candidate.mm_size.1,
                    x: 0,
                    y: 0,
                    present_mode: mode_choice,
                    has_cursor: cursor.is_some(),
                    modes: candidate.modes,
                    current_mode: res.index,
                    preferred_mode: candidate.preferred_mode,
                };
                heads.push(Head {
                    info,
                    connector: candidate.connector,
                    crtc,
                    mode: target_drm_mode,
                    drm_modes: candidate.drm_modes,
                    possible_crtcs: candidate.possible_crtcs,
                    presenter,
                });
                cursors.push(cursor);
            }
            if heads.is_empty() && disabled_heads.is_empty() {
                return Err(io::Error::new(
                    io::ErrorKind::Unsupported,
                    "no connected DRM output",
                ));
            }
            if hotplug_seen {
                for head in &heads {
                    head.presenter.disable_crtc();
                }
                drop(cursors);
                drop(heads);
                continue;
            }
            let (bounds, output_infos) = assign_layout(&mut heads);
            let disabled_infos = disabled_heads.iter().map(|h| h.info.clone()).collect();
            let active_cursor_head = heads
                .iter()
                .zip(cursors.iter())
                .find_map(|(head, cursor)| cursor.as_ref().map(|_| head.info.id));
            let active_heads = heads
                .iter()
                .zip(cursors)
                .map(|(head, cursor)| ActiveHead {
                    id: head.info.id,
                    rect: OutputRect {
                        x: head.info.x,
                        y: head.info.y,
                        width: head.info.width,
                        height: head.info.height,
                    },
                    cursor,
                })
                .collect();
            return Ok((
                Self {
                    drm: Arc::clone(&drm),
                    preference,
                    present_mode: chosen_mode,
                    heads,
                    output_infos,
                    disabled_heads,
                    disabled_infos,
                    requested_outputs,
                },
                ActiveOutput {
                    drm,
                    bounds,
                    heads: active_heads,
                    active_cursor_head,
                },
            ));
        }
        Err(io::Error::new(
            io::ErrorKind::Other,
            "display changed repeatedly during startup probe",
        ))
    }

    fn reconfigure_hotplug(
        &mut self,
        prev_output: Option<ActiveOutput>,
        epoch: Instant,
        on_other_flip: &mut impl FnMut(FlipCompletion),
    ) -> io::Result<(ActiveOutput, bool)> {
        let candidates = scan_connected(&self.drm)?;
        if candidates.is_empty() {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "no connected DRM output",
            ));
        }
        let prev_active_cursor = prev_output.as_ref().and_then(|o| o.active_cursor_head);
        let mut old_cursors: HashMap<u32, Option<Cursor>> = prev_output
            .map(|o| {
                o.heads
                    .into_iter()
                    .map(|head| (head.id, head.cursor))
                    .collect()
            })
            .unwrap_or_default();
        let mut old_heads: HashMap<connector::Handle, Head> = self
            .heads
            .drain(..)
            .map(|head| (head.connector, head))
            .collect();
        self.disabled_heads.clear();

        let candidate_ids: Vec<connector::Handle> =
            candidates.iter().map(|c| c.connector).collect();
        let mut removed = Vec::new();
        let mut hotplug_seen = false;
        old_heads.retain(|connector, head| {
            if candidate_ids.contains(connector) {
                true
            } else {
                removed.push(head.info.id);
                let outcome = head
                    .presenter
                    .drain_flip(true, epoch, |flip| on_other_flip(flip));
                hotplug_seen |= outcome.hotplug_seen;
                head.presenter.disable_crtc();
                false
            }
        });
        for removed_id in removed {
            if let Some(Some(cursor)) = old_cursors.remove(&removed_id) {
                #[allow(deprecated)]
                let _ = cursor
                    .drm
                    .set_cursor2(cursor.crtc, None::<&DumbBuffer>, (0, 0));
            }
        }

        let mut used_crtcs: Vec<crtc::Handle> = old_heads.values().map(|h| h.crtc).collect();
        let mut new_heads = Vec::with_capacity(candidates.len());
        let mut new_disabled = Vec::new();
        let mut new_cursors: Vec<Option<Cursor>> = Vec::with_capacity(candidates.len());

        for candidate in candidates {
            let req = requested_for(
                &self.requested_outputs,
                &candidate.name,
                &candidate.identity,
            );
            if req.is_some_and(|r| !r.enabled) {
                if let Some(mut existing) = old_heads.remove(&candidate.connector) {
                    let old_id = existing.info.id;
                    let outcome = existing
                        .presenter
                        .drain_flip(true, epoch, |flip| on_other_flip(flip));
                    hotplug_seen |= outcome.hotplug_seen;
                    existing.presenter.disable_crtc();
                    used_crtcs.retain(|&c| c != existing.crtc);
                    if let Some(Some(cursor)) = old_cursors.remove(&old_id) {
                        #[allow(deprecated)]
                        let _ = cursor
                            .drm
                            .set_cursor2(cursor.crtc, None::<&DumbBuffer>, (0, 0));
                    }
                }
                new_disabled.push(DisabledHead {
                    info: DisabledOutputInfo {
                        id: u32::from(candidate.connector),
                        name: candidate.name,
                        make: candidate.identity.make,
                        model: candidate.identity.model,
                        serial: candidate.identity.serial,
                        mm_width: candidate.mm_size.0,
                        mm_height: candidate.mm_size.1,
                        modes: candidate.modes,
                        preferred_mode: candidate.preferred_mode,
                    },
                    connector: candidate.connector,
                    drm_modes: candidate.drm_modes,
                    possible_crtcs: candidate.possible_crtcs,
                });
                continue;
            }

            let res = resolve_mode(&candidate.modes, req.and_then(|r| r.mode)).unwrap();
            let target_drm_mode = candidate.drm_modes[res.index];
            let target_mode = candidate.modes[res.index];

            if let Some(mut existing) = old_heads.remove(&candidate.connector) {
                let old_id = existing.info.id;
                if modes_equal(&existing.mode, &target_drm_mode) {
                    existing.info.name = candidate.name;
                    existing.info.make = candidate.identity.make;
                    existing.info.model = candidate.identity.model;
                    existing.info.serial = candidate.identity.serial;
                    existing.info.mm_width = candidate.mm_size.0;
                    existing.info.mm_height = candidate.mm_size.1;
                    existing.info.modes = candidate.modes;
                    existing.info.current_mode = res.index;
                    existing.info.preferred_mode = candidate.preferred_mode;
                    existing.drm_modes = candidate.drm_modes;
                    existing.possible_crtcs = candidate.possible_crtcs;
                    new_heads.push(existing);
                    new_cursors.push(old_cursors.remove(&old_id).flatten());
                    continue;
                }
                let outcome = existing
                    .presenter
                    .drain_flip(true, epoch, |flip| on_other_flip(flip));
                hotplug_seen |= outcome.hotplug_seen;
                let fixed_mode = self.present_mode.unwrap_or(PresentMode::DirtyFb);
                let presenter = match presenter::open_presenter_with_mode(
                    Arc::clone(&self.drm),
                    existing.crtc,
                    candidate.connector,
                    target_drm_mode,
                    fixed_mode,
                ) {
                    Ok(presenter) => presenter,
                    Err(error) => {
                        existing.presenter.disable_crtc();
                        return Err(error);
                    }
                };
                log_modeset(&candidate.name, &target_mode, "hotplug");
                let existing_cursor = old_cursors.remove(&old_id).flatten();
                let info = OutputInfo {
                    id: u32::from(candidate.connector),
                    crtc: u32::from(existing.crtc),
                    name: candidate.name,
                    make: candidate.identity.make,
                    model: candidate.identity.model,
                    serial: candidate.identity.serial,
                    width: target_mode.width,
                    height: target_mode.height,
                    refresh_mhz: target_mode.refresh_mhz,
                    mm_width: candidate.mm_size.0,
                    mm_height: candidate.mm_size.1,
                    x: 0,
                    y: 0,
                    present_mode: fixed_mode,
                    has_cursor: existing_cursor.is_some(),
                    modes: candidate.modes,
                    current_mode: res.index,
                    preferred_mode: candidate.preferred_mode,
                };
                new_heads.push(Head {
                    info,
                    connector: candidate.connector,
                    crtc: existing.crtc,
                    mode: target_drm_mode,
                    drm_modes: candidate.drm_modes,
                    possible_crtcs: candidate.possible_crtcs,
                    presenter,
                });
                new_cursors.push(existing_cursor);
                continue;
            }
            let Some((crtc, with_cursor)) =
                pick_crtc(&self.drm, &candidate.possible_crtcs, &used_crtcs)?
            else {
                continue;
            };
            let (presenter, mode_choice) = match self.present_mode {
                None => {
                    let (presenter, mode_choice, seen) = presenter::open_presenter_probing(
                        Arc::clone(&self.drm),
                        crtc,
                        candidate.connector,
                        target_drm_mode,
                        self.preference,
                    )?;
                    hotplug_seen |= seen;
                    self.present_mode = Some(mode_choice);
                    (presenter, mode_choice)
                }
                Some(fixed_mode) => (
                    presenter::open_presenter_with_mode(
                        Arc::clone(&self.drm),
                        crtc,
                        candidate.connector,
                        target_drm_mode,
                        fixed_mode,
                    )?,
                    fixed_mode,
                ),
            };
            log_modeset(&candidate.name, &target_mode, "hotplug");
            let cursor = if with_cursor {
                Some(Cursor::new(Arc::clone(&self.drm), crtc, false)?)
            } else {
                None
            };
            used_crtcs.push(crtc);
            let info = OutputInfo {
                id: u32::from(candidate.connector),
                crtc: u32::from(crtc),
                name: candidate.name,
                make: candidate.identity.make,
                model: candidate.identity.model,
                serial: candidate.identity.serial,
                width: target_mode.width,
                height: target_mode.height,
                refresh_mhz: target_mode.refresh_mhz,
                mm_width: candidate.mm_size.0,
                mm_height: candidate.mm_size.1,
                x: 0,
                y: 0,
                present_mode: mode_choice,
                has_cursor: cursor.is_some(),
                modes: candidate.modes,
                current_mode: res.index,
                preferred_mode: candidate.preferred_mode,
            };
            new_heads.push(Head {
                info,
                connector: candidate.connector,
                crtc,
                mode: target_drm_mode,
                drm_modes: candidate.drm_modes,
                possible_crtcs: candidate.possible_crtcs,
                presenter,
            });
            new_cursors.push(cursor);
        }

        if new_heads.is_empty() && new_disabled.is_empty() {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "no connected DRM output",
            ));
        }

        let (bounds, output_infos) = assign_layout(&mut new_heads);
        let disabled_infos = new_disabled.iter().map(|h| h.info.clone()).collect();
        let active_cursor_head = prev_active_cursor
            .filter(|id| {
                new_heads
                    .iter()
                    .zip(new_cursors.iter())
                    .any(|(head, cursor)| head.info.id == *id && cursor.is_some())
            })
            .or_else(|| {
                new_heads
                    .iter()
                    .zip(new_cursors.iter())
                    .find_map(|(head, cursor)| cursor.as_ref().map(|_| head.info.id))
            });
        let active_heads = new_heads
            .iter()
            .zip(new_cursors)
            .map(|(head, cursor)| ActiveHead {
                id: head.info.id,
                rect: OutputRect {
                    x: head.info.x,
                    y: head.info.y,
                    width: head.info.width,
                    height: head.info.height,
                },
                cursor,
            })
            .collect();
        self.heads = new_heads;
        self.output_infos = output_infos;
        self.disabled_heads = new_disabled;
        self.disabled_infos = disabled_infos;
        Ok((
            ActiveOutput {
                drm: Arc::clone(&self.drm),
                bounds,
                heads: active_heads,
                active_cursor_head,
            },
            hotplug_seen,
        ))
    }
}

fn has_cursor(drm: &DrmHandle, crtc: crtc::Handle) -> io::Result<bool> {
    let resources = drm.resource_handles()?;
    for plane in drm.plane_handles()? {
        let info = drm.get_plane(plane)?;
        if !resources
            .filter_crtcs(info.possible_crtcs())
            .contains(&crtc)
        {
            continue;
        }
        for (&property, &value) in drm.get_properties(plane)?.iter() {
            if drm.get_property(property)?.name() == c"type"
                && value == u64::from(drm_ffi::DRM_PLANE_TYPE_CURSOR)
            {
                return Ok(true);
            }
        }
    }
    Ok(false)
}

impl Cursor {
    fn new(drm: Arc<DrmHandle>, crtc: crtc::Handle, show_initial: bool) -> io::Result<Self> {
        let width = u32::try_from(drm.get_driver_capability(DriverCapability::CursorWidth)?)
            .map_err(|_| io::Error::other("cursor width overflows"))?;
        let height = u32::try_from(drm.get_driver_capability(DriverCapability::CursorHeight)?)
            .map_err(|_| io::Error::other("cursor height overflows"))?;
        if width < 16 || height < 24 {
            return Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "hardware cursor is smaller than the pointer image",
            ));
        }
        let mut cursor = Self {
            buffer: drm.create_dumb_buffer((width, height), DrmFourcc::Argb8888, 32)?,
            drm,
            crtc,
            hotspot: (0, 0),
            shown: show_initial,
        };
        let pitch = cursor.buffer.pitch() as usize;
        {
            let mut mapping = cursor.drm.map_dumb_buffer(&mut cursor.buffer)?;
            mapping.fill(0);
            for y in 0..24_usize {
                for x in 0..=(y / 2).min(15) {
                    let edge = x == 0 || x == y / 2 || y == 23;
                    let pixel = if edge { 0xff101010_u32 } else { 0xffeeeeee_u32 };
                    let offset = y * pitch + x * 4;
                    mapping[offset..offset + 4].copy_from_slice(&pixel.to_ne_bytes());
                }
            }
        }
        if show_initial {
            #[allow(deprecated)]
            cursor.drm.set_cursor2(crtc, Some(&cursor.buffer), (0, 0))?;
            #[allow(deprecated)]
            cursor.drm.move_cursor(crtc, (0, 0))?;
        }
        Ok(cursor)
    }
}

impl Drop for Cursor {
    fn drop(&mut self) {
        let _ = self.drm.destroy_dumb_buffer(self.buffer);
    }
}

fn queue_display_change(shared: &Shared, reason: ChangeReason) -> bool {
    let mut phase = shared.phase.lock().unwrap();
    let prev = std::mem::replace(&mut *phase, DisplayPhase::Stopped);
    match prev {
        DisplayPhase::Active(output) => {
            *phase = DisplayPhase::ChangeQueued(output, reason);
            true
        }
        DisplayPhase::Stopped => false,
        DisplayPhase::ChangeQueued(_, _) | DisplayPhase::ChangePending(_, _) => {
            unreachable!("reader queued a second display change before reconfigure")
        }
    }
}

const MAX_RESUME_DRAIN_READS: usize = 16;

fn read_input(
    input: Arc<Consumer>,
    shared: &Shared,
    queue: &EventQueue,
    stop: File,
    mut resume: File,
    epoch: Instant,
) -> io::Result<()> {
    let mut state = InputState::new();
    let mut events = [unsafe { std::mem::zeroed() }; MAX_READ_WIRE_EVENTS];
    loop {
        let drm = {
            let mut phase = shared.phase.lock().unwrap();
            loop {
                match &*phase {
                    DisplayPhase::Active(output) => break Arc::clone(&output.drm),
                    DisplayPhase::ChangeQueued(_, _) | DisplayPhase::ChangePending(_, _) => {
                        phase = shared.changed.wait(phase).unwrap();
                    }
                    DisplayPhase::Stopped => return Ok(()),
                }
            }
        };
        let input_fd = if queue.can_read_input_batch() {
            input.event_handle().as_raw_fd()
        } else {
            -1
        };
        let mut fds = [
            libc::pollfd {
                fd: input_fd,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: stop.as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: drm.as_fd().as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: resume.as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            },
        ];
        let ready = unsafe { libc::poll(fds.as_mut_ptr(), fds.len() as libc::nfds_t, -1) };
        if ready < 0 {
            let error = io::Error::last_os_error();
            if error.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(error);
        }
        if fds[1].revents != 0 || matches!(*shared.phase.lock().unwrap(), DisplayPhase::Stopped) {
            return Ok(());
        }
        if fds
            .iter()
            .any(|fd| fd.revents & (libc::POLLERR | libc::POLLNVAL | libc::POLLHUP) != 0)
        {
            return Err(io::Error::new(
                io::ErrorKind::BrokenPipe,
                "input/display poll descriptor closed",
            ));
        }
        if fds[3].revents & libc::POLLIN != 0 {
            drain_nonblocking_pipe(&mut resume)?;
        }
        if fds[2].revents & libc::POLLIN != 0 {
            let mut changed = false;
            match drm.redox_receive_events() {
                Ok(drm_events) => {
                    for event in drm_events {
                        match event {
                            RedoxDrmEvent::RedoxConnectorHotplug(_) => {
                                changed = true;
                            }
                            RedoxDrmEvent::PageFlip(flip) => {
                                let completion = FlipCompletion {
                                    crtc: u32::from(flip.crtc),
                                    completed_us: elapsed_us(epoch),
                                    sequence: flip.frame,
                                    tv_us: flip.duration.as_micros().min(u128::from(u64::MAX))
                                        as u64,
                                };
                                queue.push_flip(completion);
                                (shared.wakeup)();
                            }
                            _ => {}
                        }
                    }
                }
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
                    ) => {}
                Err(error) => return Err(error),
            }
            if changed {
                if !queue_display_change(shared, ChangeReason::Hotplug) {
                    return Ok(());
                }
                queue.push_display_changed();
                (shared.wakeup)();
                continue;
            }
        }
        if fds[0].revents & libc::POLLIN == 0 && fds[3].revents & libc::POLLIN == 0 {
            continue;
        }
        loop {
            if matches!(*shared.phase.lock().unwrap(), DisplayPhase::Stopped) {
                return Ok(());
            }
            if !queue.can_read_input_batch() {
                break;
            }
            let event = match input.read_events(&mut events) {
                Ok(event) => event,
                Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => return Err(error),
            };
            let read_us = elapsed_us(epoch);
            match event {
                ConsumerEvent::Handoff => {
                    if !queue_display_change(shared, ChangeReason::Handoff) {
                        return Ok(());
                    }
                    queue.push_display_changed();
                    (shared.wakeup)();
                    break;
                }
                ConsumerEvent::Events(&[]) => break,
                ConsumerEvent::Events(wire_events) => {
                    assert!(wire_events.len() <= MAX_READ_WIRE_EVENTS);
                    for wire in wire_events {
                        let converted;
                        let mut cursor_timing: Option<CursorTiming> = None;
                        {
                            let mut phase = shared.phase.lock().unwrap();
                            let output = match &mut *phase {
                                DisplayPhase::Active(output) => output,
                                DisplayPhase::Stopped => return Ok(()),
                                DisplayPhase::ChangeQueued(_, _)
                                | DisplayPhase::ChangePending(_, _) => {
                                    unreachable!("reader converted input outside Active phase")
                                }
                            };
                            let rects = output.rects();
                            let rect_slice = &rects[..output.head_count()];
                            let bounds = output.bounds;
                            converted = state
                                .convert(wire.code, wire.a, wire.b, read_us, bounds, rect_slice);
                            for event in converted.into_iter().flatten() {
                                if let Input::Motion(motion) = event {
                                    if let Some(target_idx) = output
                                        .heads
                                        .iter()
                                        .position(|h| h.rect.contains(motion.x, motion.y))
                                    {
                                        let target_id = output.heads[target_idx].id;
                                        let prev_id = output.active_cursor_head;
                                        if prev_id != Some(target_id) {
                                            if let Some(prev_head_id) = prev_id {
                                                if let Some(prev_head) = output
                                                    .heads
                                                    .iter()
                                                    .find(|h| h.id == prev_head_id)
                                                {
                                                    if let Some(prev_cursor) = &prev_head.cursor {
                                                        #[allow(deprecated)]
                                                        let _ = prev_cursor.drm.set_cursor2(
                                                            prev_cursor.crtc,
                                                            None::<&DumbBuffer>,
                                                            (0, 0),
                                                        );
                                                    }
                                                }
                                            }
                                            output.active_cursor_head = Some(target_id);
                                            if let Some(cursor) = &output.heads[target_idx].cursor {
                                                if cursor.shown {
                                                    #[allow(deprecated)]
                                                    cursor.drm.set_cursor2(
                                                        cursor.crtc,
                                                        Some(&cursor.buffer),
                                                        cursor.hotspot,
                                                    )?;
                                                }
                                            }
                                        }
                                        let target = &output.heads[target_idx];
                                        if let Some(cursor) = &target.cursor {
                                            if cursor.shown {
                                                let local_x = motion.x - target.rect.x;
                                                let local_y = motion.y - target.rect.y;
                                                #[allow(deprecated)]
                                                cursor
                                                    .drm
                                                    .move_cursor(cursor.crtc, (local_x, local_y))?;
                                                cursor_timing = Some(CursorTiming {
                                                    read_us,
                                                    completed_us: elapsed_us(epoch),
                                                    x: motion.x,
                                                    y: motion.y,
                                                });
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if let Some(timing) = cursor_timing {
                            if queue.push_cursor_timing(timing) {
                                (shared.wakeup)();
                            }
                        }
                        let mut pushed_inputs = 0usize;
                        for event in converted.into_iter().flatten() {
                            if queue.push_input(event) {
                                (shared.wakeup)();
                            }
                            pushed_inputs += 1;
                        }
                        assert!(pushed_inputs <= MAX_ENTRIES_PER_WIRE);
                    }
                }
            }
        }
    }
}

fn signal_nonblocking_pipe(writer: &mut File) {
    match writer.write(&[1]) {
        Ok(_) => {}
        Err(error)
            if matches!(
                error.kind(),
                io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
            ) => {}
        Err(_) => {}
    }
}

fn drain_nonblocking_pipe(reader: &mut File) -> io::Result<()> {
    let mut buf = [0u8; 64];
    for _ in 0..MAX_RESUME_DRAIN_READS {
        match reader.read(&mut buf) {
            Ok(0) => break,
            Ok(_) => {}
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => break,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error),
        }
    }
    Ok(())
}

fn elapsed_us(epoch: Instant) -> u64 {
    epoch.elapsed().as_micros().min(u128::from(u64::MAX)) as u64
}

fn elapsed_ns(epoch: Instant) -> u64 {
    epoch.elapsed().as_nanos().min(u128::from(u64::MAX)) as u64
}

fn stop_pipe() -> io::Result<(File, File)> {
    let mut fds = [-1; 2];
    if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(unsafe { (File::from_raw_fd(fds[0]), File::from_raw_fd(fds[1])) })
}

fn nonblocking_pipe() -> io::Result<(File, File)> {
    let mut fds = [-1; 2];
    if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(unsafe { (File::from_raw_fd(fds[0]), File::from_raw_fd(fds[1])) })
}
