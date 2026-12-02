mod triangle;

use std::process::ExitCode;
use std::sync::Arc;
use std::time::{Duration, Instant};

use winit::application::ApplicationHandler;
use winit::dpi::LogicalSize;
use winit::event::WindowEvent;
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop};
use winit::window::{Window, WindowId};

const MAX_SURFACE_RETRIES: u32 = 8;
const MAX_HOLD_MS: u64 = 30_000;

struct Shown {
    window: Arc<Window>,
    surface: wgpu::Surface<'static>,
    config: wgpu::SurfaceConfiguration,
    gpu: triangle::Gpu,
}

struct Options {
    max_frames: Option<u64>,
    static_angle: bool,
    hold_ms: u64,
}

struct App {
    options: Options,
    shown: Option<Shown>,
    start: Instant,
    first_frame_at: Option<Instant>,
    frames: u64,
    surface_retries: u32,
    error: Option<String>,
}

impl App {
    fn fail(&mut self, event_loop: &ActiveEventLoop, err: String) {
        self.error = Some(err);
        event_loop.exit();
    }
}

fn pick_surface_format(formats: &[wgpu::TextureFormat]) -> Result<wgpu::TextureFormat, String> {
    if let Some(&fmt) = formats.iter().find(|&&f| {
        matches!(
            f,
            wgpu::TextureFormat::Bgra8Unorm | wgpu::TextureFormat::Rgba8Unorm
        )
    }) {
        return Ok(fmt);
    }
    formats
        .first()
        .copied()
        .ok_or_else(|| "surface reported no supported formats".to_string())
}

impl ApplicationHandler for App {
    fn resumed(&mut self, event_loop: &ActiveEventLoop) {
        if self.shown.is_some() {
            return;
        }
        let attributes = Window::default_attributes()
            .with_title("wgpu-hello")
            .with_inner_size(LogicalSize::new(480, 360));
        let window = match event_loop.create_window(attributes) {
            Ok(window) => Arc::new(window),
            Err(err) => return self.fail(event_loop, format!("create window: {err}")),
        };

        let instance = wgpu::Instance::new(wgpu::InstanceDescriptor {
            backends: wgpu::Backends::VULKAN,
            ..wgpu::InstanceDescriptor::new_without_display_handle()
        });
        let surface = match instance.create_surface(window.clone()) {
            Ok(surface) => surface,
            Err(err) => return self.fail(event_loop, format!("wgpu create_surface: {err}")),
        };
        let adapter =
            match pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions {
                power_preference: wgpu::PowerPreference::LowPower,
                compatible_surface: Some(&surface),
                force_fallback_adapter: false,
                ..Default::default()
            })) {
                Ok(adapter) => adapter,
                Err(err) => return self.fail(event_loop, format!("no Vulkan adapter: {err}")),
            };
        let caps = surface.get_capabilities(&adapter);
        let format = match pick_surface_format(&caps.formats) {
            Ok(format) => format,
            Err(err) => return self.fail(event_loop, err),
        };
        let gpu = match triangle::Gpu::from_adapter(adapter, format) {
            Ok(gpu) => gpu,
            Err(err) => return self.fail(event_loop, err),
        };
        let info = &gpu.adapter_info;
        println!(
            "adapter: {} ({:?}, {:?}, driver {} {})",
            info.name, info.device_type, info.backend, info.driver, info.driver_info
        );

        let size = window.inner_size();
        let width = size.width.max(1);
        let height = size.height.max(1);
        let present_mode = if caps.present_modes.contains(&wgpu::PresentMode::Fifo) {
            wgpu::PresentMode::Fifo
        } else {
            wgpu::PresentMode::AutoVsync
        };
        let alpha_mode = if caps.alpha_modes.contains(&wgpu::CompositeAlphaMode::Opaque) {
            wgpu::CompositeAlphaMode::Opaque
        } else {
            caps.alpha_modes[0]
        };
        let config = wgpu::SurfaceConfiguration {
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT,
            format,
            color_space: wgpu::SurfaceColorSpace::Auto,
            width,
            height,
            present_mode,
            desired_maximum_frame_latency: 2,
            alpha_mode,
            view_formats: vec![],
        };
        surface.configure(&gpu.device, &config);
        println!(
            "surface: format={:?} present_mode={:?} size={}x{}",
            config.format, config.present_mode, config.width, config.height
        );

        window.request_redraw();
        self.shown = Some(Shown {
            window,
            surface,
            config,
            gpu,
        });
    }

    fn window_event(&mut self, event_loop: &ActiveEventLoop, _: WindowId, event: WindowEvent) {
        match event {
            WindowEvent::CloseRequested => event_loop.exit(),
            WindowEvent::Resized(new_size) => {
                if let Some(shown) = self.shown.as_mut() {
                    if new_size.width > 0
                        && new_size.height > 0
                        && (shown.config.width != new_size.width
                            || shown.config.height != new_size.height)
                    {
                        shown.config.width = new_size.width;
                        shown.config.height = new_size.height;
                        shown.surface.configure(&shown.gpu.device, &shown.config);
                        shown.window.request_redraw();
                    }
                }
            }
            WindowEvent::RedrawRequested => {
                let Some(shown) = self.shown.as_mut() else {
                    return;
                };
                if shown.config.width == 0 || shown.config.height == 0 {
                    return;
                }
                let output = match shown.surface.get_current_texture() {
                    wgpu::CurrentSurfaceTexture::Success(frame)
                    | wgpu::CurrentSurfaceTexture::Suboptimal(frame) => {
                        self.surface_retries = 0;
                        frame
                    }
                    wgpu::CurrentSurfaceTexture::Outdated | wgpu::CurrentSurfaceTexture::Lost => {
                        self.surface_retries += 1;
                        if self.surface_retries > MAX_SURFACE_RETRIES {
                            return self.fail(
                                event_loop,
                                format!("surface stayed outdated/lost after {MAX_SURFACE_RETRIES} retries"),
                            );
                        }
                        shown.surface.configure(&shown.gpu.device, &shown.config);
                        shown.window.request_redraw();
                        return;
                    }
                    wgpu::CurrentSurfaceTexture::Timeout
                    | wgpu::CurrentSurfaceTexture::Occluded => {
                        shown.window.request_redraw();
                        return;
                    }
                    wgpu::CurrentSurfaceTexture::Validation => {
                        return self.fail(event_loop, "wgpu surface validation error".to_string());
                    }
                };
                let view = output.texture.create_view(&Default::default());
                let angle = if self.options.static_angle {
                    0.0
                } else {
                    self.start.elapsed().as_secs_f32()
                };
                let mut encoder = shown.gpu.device.create_command_encoder(&Default::default());
                shown.gpu.encode_pass(&mut encoder, &view, angle);
                shown.gpu.queue.submit([encoder.finish()]);
                shown.gpu.queue.present(output);

                self.frames += 1;
                if self.frames == 1 {
                    self.first_frame_at = Some(Instant::now());
                }
                if self.frames == 1 || self.frames % 60 == 0 {
                    let secs = self.start.elapsed().as_secs_f64();
                    println!(
                        "frame {} at {}x{}, {:.1} frames/s",
                        self.frames,
                        shown.config.width,
                        shown.config.height,
                        self.frames as f64 / secs.max(1e-6)
                    );
                }
                let frames_done = self
                    .options
                    .max_frames
                    .is_some_and(|max| self.frames >= max);
                let hold_done = self.options.hold_ms == 0
                    || self.first_frame_at.is_some_and(|t0| {
                        t0.elapsed() >= Duration::from_millis(self.options.hold_ms)
                    });
                if frames_done && hold_done {
                    event_loop.exit();
                } else {
                    shown.window.request_redraw();
                }
            }
            _ => {}
        }
    }
}

fn parse_args() -> Result<Options, String> {
    let mut args = std::env::args().skip(1);
    let mut max_frames = None;
    let mut static_angle = false;
    let mut hold_ms = 0u64;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--frames" => {
                let raw = args
                    .next()
                    .ok_or_else(|| "missing value after --frames".to_string())?;
                let n: u64 = raw
                    .parse()
                    .map_err(|_| format!("invalid --frames value: {raw}"))?;
                if n == 0 {
                    return Err("--frames must be > 0".to_string());
                }
                max_frames = Some(n);
            }
            "--static" => {
                static_angle = true;
            }
            "--hold-ms" => {
                let raw = args
                    .next()
                    .ok_or_else(|| "missing value after --hold-ms".to_string())?;
                let ms: u64 = raw
                    .parse()
                    .map_err(|_| format!("invalid --hold-ms value: {raw}"))?;
                if ms > MAX_HOLD_MS {
                    return Err(format!("--hold-ms exceeds {MAX_HOLD_MS}: {ms}"));
                }
                hold_ms = ms;
            }
            other => {
                return Err(format!("unknown argument: {other}"));
            }
        }
    }
    Ok(Options {
        max_frames,
        static_angle,
        hold_ms,
    })
}

fn main() -> ExitCode {
    let options = match parse_args() {
        Ok(options) => options,
        Err(err) => {
            eprintln!("wgpu-hello-window: {err}");
            eprintln!("usage: wgpu-hello-window [--frames N] [--static] [--hold-ms MS]");
            return ExitCode::FAILURE;
        }
    };

    let event_loop = match EventLoop::new() {
        Ok(event_loop) => event_loop,
        Err(err) => {
            eprintln!("wgpu-hello-window: event loop: {err}");
            return ExitCode::FAILURE;
        }
    };
    event_loop.set_control_flow(ControlFlow::Poll);
    let mut app = App {
        options,
        shown: None,
        start: Instant::now(),
        first_frame_at: None,
        frames: 0,
        surface_retries: 0,
        error: None,
    };
    if let Err(err) = event_loop.run_app(&mut app) {
        eprintln!("wgpu-hello-window: event loop: {err}");
        return ExitCode::FAILURE;
    }
    if let Some(err) = app.error {
        eprintln!("wgpu-hello-window: {err}");
        return ExitCode::FAILURE;
    }
    println!("presented {} frames", app.frames);
    ExitCode::SUCCESS
}
