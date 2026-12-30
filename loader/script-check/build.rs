//! Takes the instructions from client_script.h and joins the step list's files, so that neither is written down twice.

#[allow(dead_code)]
#[path = "src/step_list.rs"]
mod step_list;

use std::fmt::Write;
use std::path::{Path, PathBuf};
use std::{env, fs};

fn main() {
    let here = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    println!("cargo:rerun-if-changed=build.rs");
    fs::write(out.join("ops.rs"), ops(&here.join("client_script.h"))).unwrap();

    let data = here.join("../../data");
    let mut list = read(&data.join("client_steps.tsv"));
    let groups = data.join("client_steps.d");
    println!("cargo:rerun-if-changed={}", data.display());
    if groups.is_dir() {
        let mut files: Vec<PathBuf> = fs::read_dir(&groups).unwrap().map(|f| f.unwrap().path()).collect();
        files.sort();
        for file in files.iter().filter(|f| f.extension().is_some_and(|e| e == "tsv")) {
            list.push('\n');
            list.push_str(&read(file));
        }
    }
    let calls = read(&data.join("client_calls.tsv"));
    if let Err(why) = step_list::StepList::parse(&list).and_then(|list| list.with_calls(&calls)) {
        panic!("data/client_steps or client_calls.tsv: {why}");
    }
    fs::write(out.join("client_calls.tsv"), calls).unwrap();
    fs::write(out.join("client_steps.tsv"), list).unwrap();
}

fn read(path: &Path) -> String {
    println!("cargo:rerun-if-changed={}", path.display());
    fs::read_to_string(path).unwrap_or_else(|e| panic!("{}: {e}", path.display()))
}

/// `X(F_ADD, "f.add", 'f', "vv", '*')` for each instruction.
fn ops(header: &Path) -> String {
    let text = read(header);
    let (mut names, mut table) = (String::new(), String::new());
    let mut count = 0;
    for line in text.lines().map(str::trim).filter(|l| l.starts_with("X(") && l.contains('"')) {
        let inside = &line[2..line.rfind(')').unwrap()];
        let parts: Vec<&str> = inside.split(',').map(str::trim).collect();
        let [id, name, makes, operands, place] = parts[..] else { panic!("an instruction with other parts: {line}") };
        writeln!(names, "    pub const {id}: u8 = {count};").unwrap();
        writeln!(table, "    Op {{ name: {name}, makes: b{makes}, operands: b{operands}, place: b{place} }},").unwrap();
        count += 1;
    }
    assert!(count > 100, "the instructions of client_script.h aren't written as expected");
    format!("pub mod op {{\n{names}}}\n\npub static OPS: [Op; {count}] = [\n{table}];\n")
}
