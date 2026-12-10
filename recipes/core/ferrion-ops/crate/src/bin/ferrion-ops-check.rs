use std::path::Path;
use std::process::ExitCode;

use ferrion_ops::{
    FORMAT_VERSION, MAX_AFFECTS_IDS, MAX_AFFECTS_SERVICES, MAX_CHECKS, MAX_CLI_VERB_LEN,
    MAX_CLI_VERBS, MAX_DESC_LEN, MAX_ID_LEN, MAX_NAME_LEN, MAX_OPERATIONS, MAX_SCHEMA_DEPTH,
    MAX_SCHEMA_NODES, MAX_TABLE_BYTES, MAX_UNREGISTERED_VERBS, load_table,
};

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args
        .iter()
        .map(String::as_str)
        .collect::<Vec<_>>()
        .as_slice()
    {
        ["limits"] => {
            println!("FORMAT_VERSION={FORMAT_VERSION}");
            println!("MAX_TABLE_BYTES={MAX_TABLE_BYTES}");
            println!("MAX_OPERATIONS={MAX_OPERATIONS}");
            println!("MAX_ID_LEN={MAX_ID_LEN}");
            println!("MAX_DESC_LEN={MAX_DESC_LEN}");
            println!("MAX_NAME_LEN={MAX_NAME_LEN}");
            println!("MAX_AFFECTS_IDS={MAX_AFFECTS_IDS}");
            println!("MAX_AFFECTS_SERVICES={MAX_AFFECTS_SERVICES}");
            println!("MAX_CHECKS={MAX_CHECKS}");
            println!("MAX_CLI_VERBS={MAX_CLI_VERBS}");
            println!("MAX_CLI_VERB_LEN={MAX_CLI_VERB_LEN}");
            println!("MAX_SCHEMA_DEPTH={MAX_SCHEMA_DEPTH}");
            println!("MAX_SCHEMA_NODES={MAX_SCHEMA_NODES}");
            println!("MAX_UNREGISTERED_VERBS={MAX_UNREGISTERED_VERBS}");
            ExitCode::SUCCESS
        }
        ["check", path] => match load_table(Path::new(path)) {
            Ok(table) => {
                println!("OK {}", table.operations.len());
                ExitCode::SUCCESS
            }
            Err(err) => {
                eprintln!("ERR {}: {}", err.code, err.message);
                ExitCode::FAILURE
            }
        },
        ["verbs", path] => match load_table(Path::new(path)) {
            Ok(table) => {
                for op in &table.operations {
                    for verb in &op.cli_verbs {
                        println!("{verb}\t{}", op.id);
                    }
                }
                ExitCode::SUCCESS
            }
            Err(err) => {
                eprintln!("ERR {}: {}", err.code, err.message);
                ExitCode::FAILURE
            }
        },
        _ => {
            eprintln!("ERR usage: expected limits | check <path> | verbs <path>");
            ExitCode::from(2)
        }
    }
}
