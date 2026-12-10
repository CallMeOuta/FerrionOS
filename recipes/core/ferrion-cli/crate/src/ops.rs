use std::path::Path;

use ferrion_ops::{MAX_ID_LEN, TABLE_PATH, load_table};
use serde_json::{Value, json};

use crate::{Result, fail};

#[derive(Debug, PartialEq)]
pub enum Action {
    List,
    Explain(String),
}

pub fn parse(words: &[&str]) -> Result<Action> {
    match words {
        ["list"] => Ok(Action::List),
        ["explain", id] if !id.is_empty() && id.len() <= MAX_ID_LEN => {
            Ok(Action::Explain((*id).to_owned()))
        }
        _ => Err(fail(
            2,
            "Use ferrion ops list or ferrion ops explain <id>. See ferrion help.",
        )),
    }
}

pub fn name(action: &Action) -> &'static str {
    match action {
        Action::List => "ops list",
        Action::Explain(_) => "ops explain",
    }
}

pub fn execute(action: &Action) -> Result<Value> {
    let table = load_table(Path::new(TABLE_PATH)).map_err(|err| {
        fail(
            5,
            format!("Operation table unavailable ({TABLE_PATH}): {err}"),
        )
    })?;
    match action {
        Action::List => Ok(json!({
            "format": table.format,
            "source": TABLE_PATH,
            "operations": table.operations,
        })),
        Action::Explain(id) => {
            let op = table
                .find(id)
                .ok_or_else(|| fail(2, format!("Unknown operation {id}. See ferrion ops list.")))?;
            Ok(json!({
                "format": table.format,
                "source": TABLE_PATH,
                "operation": op,
            }))
        }
    }
}

pub fn print(action: &Action, data: &Value) {
    match action {
        Action::List => {
            if let Some(ops) = data["operations"].as_array() {
                for op in ops {
                    println!(
                        "{}  {}  {}/{}  {}  {}  {}",
                        op["id"].as_str().unwrap_or(""),
                        op["kind"].as_str().unwrap_or(""),
                        op["area"].as_str().unwrap_or(""),
                        op["risk"].as_str().unwrap_or(""),
                        op["effect"].as_str().unwrap_or(""),
                        op["backing"].as_str().unwrap_or(""),
                        op["description"].as_str().unwrap_or("")
                    );
                }
            }
        }
        Action::Explain(_) => {
            let op = &data["operation"];
            println!("id: {}", op["id"].as_str().unwrap_or(""));
            println!("kind: {}", op["kind"].as_str().unwrap_or(""));
            println!("description: {}", op["description"].as_str().unwrap_or(""));
            println!("owner: {}", op["owner"].as_str().unwrap_or(""));
            println!("effect: {}", op["effect"].as_str().unwrap_or(""));
            println!(
                "area: {} ({})",
                op["area"].as_str().unwrap_or(""),
                op["risk"].as_str().unwrap_or("")
            );
            println!("backing: {}", op["backing"].as_str().unwrap_or(""));
            if !op["key"].is_null() {
                println!("key: {}", op["key"]);
            }
            println!("default: {}", op["default"]);
            println!("schema: {}", op["schema"]);
        }
    }
}
