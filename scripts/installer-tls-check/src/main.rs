use std::cell::RefCell;
use std::env;
use std::process::ExitCode;
use std::rc::Rc;

use pkg::callback::{Callback, PlainCallback};
use pkg::net_backend::{DefaultNetBackend, DownloadBackend, DownloadBackendWriter};

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    if args.len() != 3 || (args[1] != "red" && args[1] != "green") {
        eprintln!("usage: installer-tls-check <red|green> <url>");
        return ExitCode::from(2);
    }

    if args[1] == "green" {
        if ferrion_rustls_policy::install_default().is_err() {
            eprintln!("installer-tls-check: install_default failed");
            return ExitCode::FAILURE;
        }
    }

    let backend = match DefaultNetBackend::new() {
        Ok(b) => b,
        Err(e) => {
            eprintln!("backend_init_err: {e}");
            return ExitCode::FAILURE;
        }
    };

    let cb: Rc<RefCell<dyn Callback>> = Rc::new(RefCell::new(PlainCallback::new()));
    let mut writer = DownloadBackendWriter::ToBuf(Vec::new());
    match backend.download(&args[2], None, &mut writer, cb) {
        Ok(()) => {
            println!("ok bytes={}", writer.to_inner_buf().len());
            ExitCode::SUCCESS
        }
        Err(e) => {
            println!("err: {e}");
            ExitCode::FAILURE
        }
    }
}
