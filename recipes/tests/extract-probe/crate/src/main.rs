extern crate self as cosmic;

use std::io;
use std::path::Path;
use std::process::{Command, ExitCode};
use std::time::Duration;

pub mod iced {
    pub use futures;
}

pub mod mime_icon {
    use std::path::Path;

    #[derive(Debug)]
    pub struct Mime(&'static str);

    impl Mime {
        pub fn essence_str(&self) -> &str {
            self.0
        }
    }

    pub fn mime_for_path(path: &Path, _: Option<()>, _: bool) -> Mime {
        Mime(match path.extension().and_then(|s| s.to_str()) {
            Some("zip") => "application/zip",
            Some("tar") => "application/x-tar",
            Some("gz") => "application/gzip",
            _ => "application/octet-stream",
        })
    }
}

pub mod operation {
    use std::{fs, io};

    #[derive(Clone)]
    pub struct Controller;

    impl Controller {
        pub async fn check(&self) -> Result<(), ()> {
            Ok(())
        }

        pub fn set_progress(&self, _: f32) {}
    }

    pub struct OpReader;

    impl OpReader {
        pub fn new(path: &std::path::Path, _: Controller) -> io::Result<fs::File> {
            fs::File::open(path)
        }
    }

    pub enum OperationErrorType {
        PasswordRequired,
    }

    #[derive(Debug)]
    pub struct OperationError(String);

    impl OperationError {
        pub fn from_err(error: impl ToString, _: &Controller) -> Self {
            Self(error.to_string())
        }

        pub fn from_kind(_: OperationErrorType, _: &Controller) -> Self {
            Self("Password required".into())
        }

        pub fn from_state(_: (), _: &Controller) -> Self {
            Self("Cancelled".into())
        }
    }

    impl std::fmt::Display for OperationError {
        fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
            f.write_str(&self.0)
        }
    }

    impl std::error::Error for OperationError {}
}

#[path = "../../source/src/archive.rs"]
pub mod archive;

fn run() -> io::Result<ExitCode> {
    let mut args = std::env::args_os().skip(1);
    let usage = || io::Error::other("Usage: extract-probe ARCHIVE DIRECTORY | --watch-tar ARCHIVE");
    let first = args.next().ok_or_else(usage)?;
    let second = args.next().ok_or_else(usage)?;
    if args.next().is_some() {
        return Err(usage());
    }
    if first == "--watch-tar" {
        const POLLS: usize = 100;
        const INTERVAL: Duration = Duration::from_millis(50);
        let mut child = Command::new("tar").arg("-xf").arg(second).spawn()?;
        for _ in 0..POLLS {
            if let Some(status) = child.try_wait()? {
                return Ok(ExitCode::from(status.code().unwrap_or(125) as u8));
            }
            std::thread::sleep(INTERVAL);
        }
        child.kill()?;
        child.wait()?;
        eprintln!("tar timed out");
        return Ok(ExitCode::from(124));
    }
    let files = archive::extract(
        Path::new(&first),
        Path::new(&second),
        &None,
        &operation::Controller,
    )
    .map_err(io::Error::other)?;
    for file in files {
        file.sync_all()?;
    }
    Ok(ExitCode::SUCCESS)
}

fn main() -> ExitCode {
    run().unwrap_or_else(|err| {
        eprintln!("extract-probe: {err}");
        ExitCode::FAILURE
    })
}
