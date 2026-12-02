mod triangle;

use std::fs::File;
use std::io::BufWriter;
use std::process::ExitCode;

const DEFAULT_SIZE: u32 = 256;
const MAX_DIMENSION: u32 = 8192;

fn parse_dim(raw: &str) -> Result<u32, String> {
    let val: u32 = raw
        .parse()
        .map_err(|_| format!("invalid dimension: {raw}"))?;
    if val == 0 || val > MAX_DIMENSION {
        return Err(format!("dimension out of range 1..={MAX_DIMENSION}: {val}"));
    }
    Ok(val)
}

fn main() -> ExitCode {
    let mut args = std::env::args().skip(1);
    let path = args.next().unwrap_or_else(|| "wgpu-hello.png".into());
    let (width, height) = match (args.next(), args.next(), args.next()) {
        (None, None, None) => (DEFAULT_SIZE, DEFAULT_SIZE),
        (Some(w), Some(h), None) => match (parse_dim(&w), parse_dim(&h)) {
            (Ok(w), Ok(h)) => (w, h),
            (Err(err), _) | (_, Err(err)) => {
                eprintln!("wgpu-hello-headless: {err}");
                return ExitCode::FAILURE;
            }
        },
        _ => {
            eprintln!("usage: wgpu-hello-headless [path [width height]]");
            return ExitCode::FAILURE;
        }
    };

    let gpu = match triangle::Gpu::new() {
        Ok(gpu) => gpu,
        Err(err) => {
            eprintln!("wgpu-hello-headless: {err}");
            return ExitCode::FAILURE;
        }
    };
    let info = &gpu.adapter_info;
    println!(
        "adapter: {} ({:?}, {:?}, driver {} {})",
        info.name, info.device_type, info.backend, info.driver, info.driver_info
    );

    let pixels = gpu.render(width, height, 0.0);
    let center = ((height / 2) * width + (width / 2)) as usize * 4;
    println!("center pixel: {:?}", &pixels[center..center + 4]);

    let file = match File::create(&path) {
        Ok(file) => file,
        Err(err) => {
            eprintln!("wgpu-hello-headless: {path}: {err}");
            return ExitCode::FAILURE;
        }
    };
    let mut encoder = png::Encoder::new(BufWriter::new(file), width, height);
    encoder.set_color(png::ColorType::Rgba);
    encoder.set_depth(png::BitDepth::Eight);
    if let Err(err) = encoder
        .write_header()
        .and_then(|mut writer| writer.write_image_data(&pixels))
    {
        eprintln!("wgpu-hello-headless: {path}: {err}");
        return ExitCode::FAILURE;
    }
    println!("wrote {path}");
    ExitCode::SUCCESS
}
