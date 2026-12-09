// SPDX-License-Identifier: MIT
mod key_frames;
mod shm_storage;
use std::{error::Error, time::Duration};
use wayland_client::{
    Connection, Dispatch, QueueHandle, WEnum, delegate_noop,
    protocol::{
        wl_buffer, wl_callback, wl_compositor, wl_keyboard, wl_pointer, wl_registry, wl_seat,
        wl_shm, wl_shm_pool, wl_surface,
    },
};
use wayland_protocols::wp::presentation_time::client::{wp_presentation, wp_presentation_feedback};
use wayland_protocols::xdg::shell::client::{xdg_surface, xdg_toplevel, xdg_wm_base};

const DEFAULT_SLOT_BYTES: usize = 1280 * 800 * 4;
const MAX_SLOT_BYTES: usize = 3840 * 2160 * 4;
const SLOT_COUNT: usize = 3;
const CURSOR_SIZE: i32 = 16;
const CURSOR_SLOT_BYTES: usize = (CURSOR_SIZE as usize) * (CURSOR_SIZE as usize) * 4;
const CURSOR_BUFFER_COUNT: usize = 2;
const CURSOR_BUFFER_TAG_BASE: u64 = 1000;
const CURSOR_HOTSPOT_INITIAL: (i32, i32) = (2, 2);
const CURSOR_HOTSPOT_ALT: (i32, i32) = (8, 8);
const CURSOR_COLORS: [u32; CURSOR_BUFFER_COUNT] = [0xff00c8ff, 0xffff40b0];

struct CursorSurface {
    surface: wl_surface::WlSurface,
    _pool: wl_shm_pool::WlShmPool,
    _storage: shm_storage::Storage,
    buffers: [wl_buffer::WlBuffer; CURSOR_BUFFER_COUNT],
    active_buf: usize,
    enter_serial: Option<u32>,
    step: u32,
}

type Result<T> = std::result::Result<T, Box<dyn Error>>;
struct State {
    role: String,
    slow: bool,
    compositor: Option<wl_compositor::WlCompositor>,
    shm: Option<wl_shm::WlShm>,
    shell: Option<xdg_wm_base::XdgWmBase>,
    presentation: Option<wp_presentation::WpPresentation>,
    keyboard: Option<wl_keyboard::WlKeyboard>,
    pointer: Option<wl_pointer::WlPointer>,
    log_input: bool,
    cursor_surface_mode: bool,
    cursor_surface: Option<CursorSurface>,
    pointer_x: f64,
    pointer_y: f64,
    pointer_moves: u64,
    window: Option<(
        wl_surface::WlSurface,
        xdg_surface::XdgSurface,
        xdg_toplevel::XdgToplevel,
    )>,
    pool: Option<(wl_shm_pool::WlShmPool, shm_storage::Storage)>,
    slot_bytes: usize,
    buffers: Vec<(u64, wl_buffer::WlBuffer, (i32, i32), bool)>,
    size: (i32, i32),
    configured: bool,
    ready: bool,
    running: bool,
    frame: u64,
    key: key_frames::KeyFrames,
}
fn now_ns() -> u64 {
    let mut ts = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    assert_eq!(
        unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts) },
        0
    );
    ts.tv_sec as u64 * 1_000_000_000 + ts.tv_nsec as u64
}
fn cursor_pixels(argb: u32) -> Vec<u8> {
    let mut data = Vec::with_capacity(CURSOR_SLOT_BYTES);
    let px = argb.to_le_bytes();
    for _ in 0..(CURSOR_SIZE * CURSOR_SIZE) {
        data.extend_from_slice(&px);
    }
    assert_eq!(data.len(), CURSOR_SLOT_BYTES);
    data
}
fn pixels(role: &str, width: i32, height: i32, key: u64) -> Vec<u8> {
    let mut data = Vec::with_capacity(width as usize * height as usize * 4);
    for y in 0..height {
        for x in 0..width {
            let mut rgb = if y < 34 {
                0x0c0b09
            } else if role != "terminal" && x < 180 {
                0x0b0a09
            } else {
                0x0f0e0c
            };
            for (cx, color) in [(17, 0xd35f5f), (35, 0xd0a44f), (53, 0x58a56e)] {
                if (x - cx) * (x - cx) + (y - 15) * (y - 15) <= 25 {
                    rgb = color;
                }
            }
            if x >= 200 && x < 232 && y >= 50 && y < 82 {
                rgb = if key % 2 == 0 { 0x3a9fd8 } else { 0xe68e0d };
            }
            data.extend_from_slice(&(0xff000000_u32 | rgb).to_le_bytes());
        }
    }
    data
}
impl State {
    fn draw(&mut self, qh: &QueueHandle<Self>, connection: &Connection) -> Result<()> {
        if !self.configured || !self.ready {
            return Ok(());
        }
        let slot = match self.buffers.iter().position(|b| !b.3) {
            Some(slot) => slot,
            None if self.buffers.len() < SLOT_COUNT => self.buffers.len(),
            None => return Ok(()),
        };
        if self.slow {
            std::thread::sleep(Duration::from_millis(100));
        }
        let (width, height) = self.size;
        let key = self.key.advance_frame();
        let bytes = pixels(&self.role, width, height, key);
        if bytes.len() > MAX_SLOT_BYTES {
            return Err("window exceeds probe buffer capacity".into());
        }
        if bytes.len() > self.slot_bytes {
            let new_slot_bytes = bytes.len();
            let total_bytes = new_slot_bytes
                .checked_mul(SLOT_COUNT)
                .ok_or("probe pool size overflow")?;
            let total_i32 = i32::try_from(total_bytes).map_err(|_| "probe pool size overflow")?;
            let new_file = shm_storage::Storage::new(total_bytes)?;
            let new_pool = self.shm.as_ref().ok_or("no shared memory")?.create_pool(
                new_file.fd(),
                total_i32,
                qh,
                (),
            );
            for (_, buffer, _, _) in self.buffers.drain(..) {
                buffer.destroy();
            }
            if let Some((old_pool, _)) = self.pool.replace((new_pool, new_file)) {
                old_pool.destroy();
            }
            self.slot_bytes = new_slot_bytes;
        }
        let slot = if self.buffers.is_empty() { 0 } else { slot };
        let slot_bytes = self.slot_bytes;
        let (pool, file) = self.pool.as_mut().unwrap();
        file.write(slot * slot_bytes, &bytes);
        if self.buffers.get(slot).is_none_or(|b| b.2 != self.size) {
            let buffer = pool.create_buffer(
                (slot * slot_bytes) as i32,
                width,
                height,
                width * 4,
                wl_shm::Format::Argb8888,
                qh,
                slot as u64,
            );
            let entry = (slot as u64, buffer, self.size, false);
            if slot == self.buffers.len() {
                self.buffers.push(entry);
            } else {
                self.buffers[slot].1.destroy();
                self.buffers[slot] = entry;
            }
        }
        self.buffers[slot].3 = true;
        let buffer = &self.buffers[slot].1;
        self.frame += 1;
        let (surface, xdg, _) = self.window.as_ref().unwrap();
        xdg.set_window_geometry(0, 0, width, height);
        surface.attach(Some(buffer), 0, 0);
        surface.damage(0, 0, width, height);
        surface.frame(qh, ());
        self.ready = false;
        let commit_ns = now_ns();
        self.presentation
            .as_ref()
            .ok_or("no presentation feedback")?
            .feedback(surface, qh, (self.frame, commit_ns, key));
        surface.commit();
        connection.flush()?;
        println!(
            "DD2_CLIENT role={} frame={} key={} commit_ns={} width={} height={}",
            self.role, self.frame, key, commit_ns, width, height
        );
        Ok(())
    }
}
fn main() -> Result<()> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    let role = args
        .first()
        .filter(|r| ["files", "editor", "terminal"].contains(&r.as_str()))
        .ok_or("usage: desktop-layout-probe files|editor|terminal [--slow]")?
        .clone();
    if args.len() > 2 || args.get(1).is_some_and(|s| s != "--slow") {
        return Err("unexpected argument".into());
    }
    let connection = Connection::connect_to_env()?;
    let mut queue = connection.new_event_queue();
    let qh = queue.handle();
    let mut state = State {
        role,
        slow: args.len() == 2,
        compositor: None,
        shm: None,
        shell: None,
        presentation: None,
        keyboard: None,
        pointer: None,
        log_input: std::env::var_os("FERRION_PROBE_LOG_INPUT").is_some_and(|v| v == "1"),
        cursor_surface_mode: std::env::var_os("FERRION_PROBE_CURSOR_SURFACE")
            .is_some_and(|v| v == "1"),
        cursor_surface: None,
        pointer_x: 0.0,
        pointer_y: 0.0,
        pointer_moves: 0,
        window: None,
        pool: None,
        slot_bytes: DEFAULT_SLOT_BYTES,
        buffers: Vec::new(),
        size: (400, 300),
        configured: false,
        ready: true,
        running: true,
        frame: 0,
        key: key_frames::KeyFrames::default(),
    };
    connection.display().get_registry(&qh, ());
    queue.roundtrip(&mut state)?;
    queue.roundtrip(&mut state)?;
    let file = shm_storage::Storage::new(DEFAULT_SLOT_BYTES * SLOT_COUNT)?;
    let pool = state.shm.as_ref().ok_or("no shared memory")?.create_pool(
        file.fd(),
        (DEFAULT_SLOT_BYTES * SLOT_COUNT) as i32,
        &qh,
        (),
    );
    state.pool = Some((pool, file));
    if state.cursor_surface_mode {
        let mut cursor_storage =
            shm_storage::Storage::new(CURSOR_SLOT_BYTES * CURSOR_BUFFER_COUNT)?;
        for (idx, color) in CURSOR_COLORS.iter().enumerate() {
            cursor_storage.write(idx * CURSOR_SLOT_BYTES, &cursor_pixels(*color));
        }
        let cursor_pool = state.shm.as_ref().ok_or("no shared memory")?.create_pool(
            cursor_storage.fd(),
            (CURSOR_SLOT_BYTES * CURSOR_BUFFER_COUNT) as i32,
            &qh,
            (),
        );
        let buf0 = cursor_pool.create_buffer(
            0,
            CURSOR_SIZE,
            CURSOR_SIZE,
            CURSOR_SIZE * 4,
            wl_shm::Format::Argb8888,
            &qh,
            CURSOR_BUFFER_TAG_BASE,
        );
        let buf1 = cursor_pool.create_buffer(
            CURSOR_SLOT_BYTES as i32,
            CURSOR_SIZE,
            CURSOR_SIZE,
            CURSOR_SIZE * 4,
            wl_shm::Format::Argb8888,
            &qh,
            CURSOR_BUFFER_TAG_BASE + 1,
        );
        let cursor_wl_surface = state
            .compositor
            .as_ref()
            .ok_or("no compositor")?
            .create_surface(&qh, ());
        state.cursor_surface = Some(CursorSurface {
            surface: cursor_wl_surface,
            _pool: cursor_pool,
            _storage: cursor_storage,
            buffers: [buf0, buf1],
            active_buf: 0,
            enter_serial: None,
            step: 0,
        });
    }
    let surface = state
        .compositor
        .as_ref()
        .ok_or("no compositor")?
        .create_surface(&qh, ());
    let xdg = state
        .shell
        .as_ref()
        .ok_or("no xdg-shell")?
        .get_xdg_surface(&surface, &qh, ());
    let toplevel = xdg.get_toplevel(&qh, ());
    toplevel.set_app_id(format!("ferrion-desktop-{}", state.role));
    toplevel.set_title(format!("FerrionOS {} probe", state.role));
    surface.commit();
    state.window = Some((surface, xdg, toplevel));
    while state.running {
        queue.blocking_dispatch(&mut state)?;
        state.draw(&qh, &connection)?;
    }
    Ok(())
}
impl Dispatch<wl_registry::WlRegistry, ()> for State {
    fn event(
        state: &mut Self,
        registry: &wl_registry::WlRegistry,
        event: wl_registry::Event,
        _: &(),
        _: &Connection,
        qh: &QueueHandle<Self>,
    ) {
        if let wl_registry::Event::Global {
            name,
            interface,
            version,
        } = event
        {
            match interface.as_str() {
                "wl_compositor" => state.compositor = Some(registry.bind(name, 1, qh, ())),
                "wl_shm" => state.shm = Some(registry.bind(name, 1, qh, ())),
                "xdg_wm_base" => state.shell = Some(registry.bind(name, 1, qh, ())),
                "wp_presentation" => state.presentation = Some(registry.bind(name, 1, qh, ())),
                "wl_seat" => {
                    let _: wl_seat::WlSeat = registry.bind(name, version.min(5), qh, ());
                }
                _ => (),
            }
        }
    }
}
impl Dispatch<xdg_wm_base::XdgWmBase, ()> for State {
    fn event(
        _: &mut Self,
        shell: &xdg_wm_base::XdgWmBase,
        event: xdg_wm_base::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let xdg_wm_base::Event::Ping { serial } = event {
            shell.pong(serial);
        }
    }
}
impl Dispatch<xdg_surface::XdgSurface, ()> for State {
    fn event(
        state: &mut Self,
        surface: &xdg_surface::XdgSurface,
        event: xdg_surface::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let xdg_surface::Event::Configure { serial } = event {
            surface.ack_configure(serial);
            state.configured = true;
            state.ready = true;
        }
    }
}
impl Dispatch<xdg_toplevel::XdgToplevel, ()> for State {
    fn event(
        state: &mut Self,
        _: &xdg_toplevel::XdgToplevel,
        event: xdg_toplevel::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        match event {
            xdg_toplevel::Event::Close => state.running = false,
            xdg_toplevel::Event::Configure { width, height, .. } => {
                if width > 0 {
                    state.size.0 = width;
                }
                if height > 0 {
                    state.size.1 = height;
                }
                assert!(state.size.0 <= 4096 && state.size.1 <= 4096);
            }
            _ => (),
        }
    }
}
impl Dispatch<wl_callback::WlCallback, ()> for State {
    fn event(
        state: &mut Self,
        _: &wl_callback::WlCallback,
        _: wl_callback::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        state.ready = true;
    }
}
impl Dispatch<wl_buffer::WlBuffer, u64> for State {
    fn event(
        state: &mut Self,
        buffer: &wl_buffer::WlBuffer,
        event: wl_buffer::Event,
        frame: &u64,
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let wl_buffer::Event::Release = event {
            if let Some(slot) = state
                .buffers
                .iter_mut()
                .find(|b| b.0 == *frame && b.1 == *buffer)
            {
                slot.3 = false;
            }
        }
    }
}
impl Dispatch<wl_seat::WlSeat, ()> for State {
    fn event(
        state: &mut Self,
        seat: &wl_seat::WlSeat,
        event: wl_seat::Event,
        _: &(),
        _: &Connection,
        qh: &QueueHandle<Self>,
    ) {
        if let wl_seat::Event::Capabilities {
            capabilities: WEnum::Value(c),
        } = event
        {
            if c.contains(wl_seat::Capability::Keyboard) && state.keyboard.is_none() {
                state.keyboard = Some(seat.get_keyboard(qh, ()));
            }
            if (state.log_input || state.cursor_surface_mode)
                && c.contains(wl_seat::Capability::Pointer)
                && state.pointer.is_none()
            {
                state.pointer = Some(seat.get_pointer(qh, ()));
            }
        }
    }
}
impl Dispatch<wl_keyboard::WlKeyboard, ()> for State {
    fn event(
        state: &mut Self,
        _: &wl_keyboard::WlKeyboard,
        event: wl_keyboard::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let wl_keyboard::Event::Key {
            key,
            state: WEnum::Value(key_state),
            ..
        } = event
        {
            let pressed = matches!(key_state, wl_keyboard::KeyState::Pressed);
            if state.log_input {
                println!(
                    "DD2_INPUT_KEY code={} pressed={}",
                    key,
                    usize::from(pressed)
                );
                if pressed && key == 28 {
                    println!(
                        "DD2_INPUT_STATE x={:.1} y={:.1} moves={}",
                        state.pointer_x, state.pointer_y, state.pointer_moves
                    );
                }
            }
            if pressed {
                if key == 1 {
                    state.running = false;
                } else {
                    let key = state.key.press();
                    println!(
                        "DD2_KEY role={} key={} received_ns={}",
                        state.role,
                        key,
                        now_ns()
                    );
                }
            }
        }
    }
}
impl Dispatch<wl_pointer::WlPointer, ()> for State {
    fn event(
        state: &mut Self,
        pointer: &wl_pointer::WlPointer,
        event: wl_pointer::Event,
        _: &(),
        conn: &Connection,
        _: &QueueHandle<Self>,
    ) {
        match event {
            wl_pointer::Event::Enter {
                serial,
                surface_x,
                surface_y,
                ..
            } => {
                state.pointer_x = surface_x;
                state.pointer_y = surface_y;
                if let Some(cs) = state.cursor_surface.as_mut() {
                    cs.active_buf = 0;
                    cs.enter_serial = Some(serial);
                    cs.step = 0;
                    cs.surface.attach(Some(&cs.buffers[0]), 0, 0);
                    cs.surface.damage(0, 0, CURSOR_SIZE, CURSOR_SIZE);
                    cs.surface.commit();
                    pointer.set_cursor(
                        serial,
                        Some(&cs.surface),
                        CURSOR_HOTSPOT_INITIAL.0,
                        CURSOR_HOTSPOT_INITIAL.1,
                    );
                    let _ = conn.flush();
                    println!(
                        "DD2_CURSOR action=enter serial={} buf=0 hotspot={},{}",
                        serial, CURSOR_HOTSPOT_INITIAL.0, CURSOR_HOTSPOT_INITIAL.1
                    );
                }
            }
            wl_pointer::Event::Motion {
                surface_x,
                surface_y,
                ..
            } => {
                state.pointer_x = surface_x;
                state.pointer_y = surface_y;
                state.pointer_moves = state.pointer_moves.saturating_add(1);
            }
            wl_pointer::Event::Button {
                button,
                state: WEnum::Value(btn_state),
                ..
            } => {
                let pressed = matches!(btn_state, wl_pointer::ButtonState::Pressed);
                if state.log_input {
                    println!(
                        "DD2_INPUT_BTN button={} pressed={} x={:.1} y={:.1}",
                        button,
                        usize::from(pressed),
                        state.pointer_x,
                        state.pointer_y
                    );
                }
                if pressed {
                    if let Some(cs) = state.cursor_surface.as_mut() {
                        if let Some(serial) = cs.enter_serial {
                            match cs.step {
                                0 => {
                                    pointer.set_cursor(
                                        serial,
                                        Some(&cs.surface),
                                        CURSOR_HOTSPOT_ALT.0,
                                        CURSOR_HOTSPOT_ALT.1,
                                    );
                                    let _ = conn.flush();
                                    cs.step = 1;
                                    println!(
                                        "DD2_CURSOR action=hotspot serial={} buf={} hotspot={},{}",
                                        serial,
                                        cs.active_buf,
                                        CURSOR_HOTSPOT_ALT.0,
                                        CURSOR_HOTSPOT_ALT.1
                                    );
                                }
                                1 => {
                                    cs.active_buf = 1 - cs.active_buf;
                                    cs.surface.attach(Some(&cs.buffers[cs.active_buf]), 0, 0);
                                    cs.surface.damage(0, 0, CURSOR_SIZE, CURSOR_SIZE);
                                    cs.surface.commit();
                                    let _ = conn.flush();
                                    cs.step = 2;
                                    println!(
                                        "DD2_CURSOR action=commit serial={} buf={} hotspot={},{}",
                                        serial,
                                        cs.active_buf,
                                        CURSOR_HOTSPOT_ALT.0,
                                        CURSOR_HOTSPOT_ALT.1
                                    );
                                }
                                2 => {
                                    pointer.set_cursor(serial, None, 0, 0);
                                    let _ = conn.flush();
                                    cs.step = 3;
                                    println!(
                                        "DD2_CURSOR action=hide serial={} buf={} hotspot=0,0",
                                        serial, cs.active_buf
                                    );
                                }
                                _ => {
                                    pointer.set_cursor(
                                        serial,
                                        Some(&cs.surface),
                                        CURSOR_HOTSPOT_INITIAL.0,
                                        CURSOR_HOTSPOT_INITIAL.1,
                                    );
                                    let _ = conn.flush();
                                    cs.step = 0;
                                    println!(
                                        "DD2_CURSOR action=show serial={} buf={} hotspot={},{}",
                                        serial,
                                        cs.active_buf,
                                        CURSOR_HOTSPOT_INITIAL.0,
                                        CURSOR_HOTSPOT_INITIAL.1
                                    );
                                }
                            }
                        }
                    }
                }
            }
            _ => (),
        }
    }
}
delegate_noop!(State: ignore wl_compositor::WlCompositor);
delegate_noop!(State: ignore wl_shm::WlShm);
delegate_noop!(State: ignore wl_shm_pool::WlShmPool);
delegate_noop!(State: ignore wl_surface::WlSurface);

impl Dispatch<wp_presentation::WpPresentation, ()> for State {
    fn event(
        _: &mut Self,
        _: &wp_presentation::WpPresentation,
        event: wp_presentation::Event,
        _: &(),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        if let wp_presentation::Event::ClockId { clk_id } = event {
            assert_eq!(
                clk_id,
                libc::CLOCK_MONOTONIC as u32,
                "presentation clock must be monotonic"
            );
        }
    }
}
impl Dispatch<wp_presentation_feedback::WpPresentationFeedback, (u64, u64, u64)> for State {
    fn event(
        state: &mut Self,
        _: &wp_presentation_feedback::WpPresentationFeedback,
        event: wp_presentation_feedback::Event,
        data: &(u64, u64, u64),
        _: &Connection,
        _: &QueueHandle<Self>,
    ) {
        match event {
            wp_presentation_feedback::Event::Presented {
                tv_sec_hi,
                tv_sec_lo,
                tv_nsec,
                refresh,
                seq_hi,
                seq_lo,
                ..
            } => {
                let presented_ns = ((u64::from(tv_sec_hi) << 32) | u64::from(tv_sec_lo))
                    * 1_000_000_000
                    + u64::from(tv_nsec);
                let output_frame = (u64::from(seq_hi) << 32) | u64::from(seq_lo);
                println!(
                    "DD2_PRESENT role={} frame={} key={} commit_ns={} presented_ns={} output_frame={} refresh_ns={}",
                    state.role, data.0, data.2, data.1, presented_ns, output_frame, refresh
                );
            }
            wp_presentation_feedback::Event::Discarded => {
                println!("DD2_DISCARDED role={} frame={}", state.role, data.0)
            }
            _ => (),
        }
    }
}
