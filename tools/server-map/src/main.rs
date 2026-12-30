#![forbid(unsafe_code)]

use echo_script::{Act, Call, HostStep, Limits, Value};
use echo_server_map::*;
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::fs::File;
use std::io::{Read, Write as _};
use std::process::ExitCode;
use std::sync::OnceLock;

const USAGE: &str = "\
Reads and checks Echo server map files.

  server-map-check check [--have a,b,c] [--steps LIST] [--allow-stock NAME] FILE...
      Problems and warnings, one per line.
      --have         what the server can: ids, vars, events, balance, places, collision, objects, motions,
                     scripts, match (default: what Echo-RS has, all but events)
      --steps        the script steps the server has: what `echo-rs --script-steps` prints. Without it, steps aren't checked
      --allow-stock  as if the host had switched these files on for the game's level NAME
  server-map-check steps FILE
      The script steps the map needs, each with the scripts that use it.
  server-map-check ids FILE
      The ids with their handles, the targets, and the disc's id for each kind of client.

Exit code: 0 fine, 1 refused, 2 wrong use.";

/// The levels Echo-RS has data of its own for.
const STOCK: [&str; 8] = [
    "mpl_arena_a",
    "mpl_lobby_b2",
    "mpl_combat_dyson",
    "mpl_combat_combustion",
    "mpl_combat_fission",
    "mpl_combat_fission_climax",
    "mpl_combat_gauss",
    "r14_glb_global_mp",
];

struct Options {
    have: Vec<Capability>,
    allow_stock: Vec<String>,
    knows_steps: bool,
    files: Vec<String>,
}

fn options(args: &[String]) -> Result<Options, String> {
    let mut o = Options { have: Capability::ALL.into_iter().filter(|c| *c != Capability::Events).collect(), allow_stock: Vec::new(), knows_steps: false, files: Vec::new() };
    let mut args = args.iter();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--have" => {
                let names = args.next().ok_or("--have needs a list")?;
                let parse = |n: &str| Capability::parse(&format!("{n}/1")).ok_or(format!("unknown capability \"{n}\""));
                o.have = names.split(',').filter(|n| !n.is_empty()).map(parse).collect::<Result<_, _>>()?;
            }
            "--allow-stock" => o.allow_stock.push(args.next().ok_or("--allow-stock needs a level name")?.clone()),
            "--steps" => {
                let path = args.next().ok_or("--steps needs a file")?;
                let list = std::fs::read_to_string(path).map_err(|e| format!("{path}: {e}"))?;
                if STEPS.set(step_list(&list)?).is_err() {
                    return Err("--steps can stand only once".into());
                }
                o.knows_steps = true;
            }
            other if other.starts_with("--") => return Err(format!("unknown option {other}")),
            file => o.files.push(file.to_owned()),
        }
    }
    if o.files.is_empty() { Err("which file?".into()) } else { Ok(o) }
}

/// The server whose list of steps was given. Nothing runs here.
struct Server;

static STEPS: OnceLock<Vec<HostStep<Server>>> = OnceLock::new();

impl echo_script::Host for Server {
    fn steps() -> &'static [HostStep<Server>] {
        STEPS.get().map_or(&[], Vec::as_slice)
    }
}

/// Rows of server version, step, output (empty if it acts) and inputs (`*`: any). The program keeps them until it ends.
fn step_list(list: &str) -> Result<Vec<HostStep<Server>>, String> {
    let keep = |s: &str| -> &'static str { s.to_owned().leak() };
    let rows = list.lines().enumerate().filter(|(_, row)| !row.trim().is_empty() && !row.starts_with('#'));
    rows.map(|(i, row)| {
        let columns: Vec<_> = row.split('\t').collect();
        let [_version, step, output, inputs] = columns[..] else {
            return Err(format!("the list of steps, line {}: needs version, step, output and inputs, with tabs between", i + 1));
        };
        let any_input = inputs.split(',').any(|s| s == "*");
        let inputs = inputs.split(',').filter(|s| !s.is_empty()).map(keep).collect::<Vec<_>>().leak();
        Ok(match output {
            _ if any_input => HostStep::not_here(keep(step), keep(output), inputs, Value::None),
            "" => HostStep::act(keep(step), inputs, |_: &mut Server, _: &Call| Act::Done),
            _ => HostStep::ask(keep(step), keep(output), inputs, |_: &mut Server, _: &Call| Value::None),
        })
    })
    .collect()
}

/// At most one byte more than a file may have.
fn read(path: &str) -> std::io::Result<Vec<u8>> {
    let mut bytes = Vec::new();
    File::open(path)?.take(limits::FILE_BYTES as u64 + 1).read_to_end(&mut bytes)?;
    Ok(bytes)
}

fn check(o: &Options, path: &str, bytes: &[u8], out: &mut String) -> Option<Checked> {
    let sum: [u8; 32] = Sha256::digest(bytes).into();
    let allowed: Vec<_> = o.allow_stock.iter().map(|name| (name.as_str(), sum)).collect();
    let limits = Limits { allow_missing_steps: !o.knows_steps, ..Limits::default() };
    let checked = load(bytes, &Host { have: &o.have, stock: &STOCK, allowed: &allowed }).and_then(|mut loaded| {
        let programs =
            if o.have.contains(&Capability::Scripts) { Some(programs::load::<Server>(&mut loaded, &limits)?) } else { None };
        Ok((loaded, programs))
    });
    match checked {
        Ok((loaded, programs)) => {
            for warning in loaded.warnings {
                let _ = writeln!(out, "{path}: {warning}");
            }
            Some(Checked { steps: programs.map_or_else(BTreeMap::new, |p| steps(&loaded.map, &p)), map: loaded.map })
        }
        Err(problems) => {
            for problem in problems {
                let _ = writeln!(out, "{path}: {problem}");
            }
            None
        }
    }
}

struct Checked {
    map: ServerMap,
    /// Step, or step.output, and the programs that need it. Empty if the server's own list was given.
    steps: BTreeMap<String, BTreeSet<String>>,
}

fn steps(map: &ServerMap, programs: &programs::Programs<Server>) -> BTreeMap<String, BTreeSet<String>> {
    let mut out: BTreeMap<String, BTreeSet<String>> = BTreeMap::new();
    for (i, missing) in programs.missing_steps() {
        for what in missing {
            let step = what.split_once(" (").map_or(what.as_str(), |(step, _)| step);
            out.entry(step.to_owned()).or_default().insert(map.scripts.programs[i].id.clone());
        }
    }
    out
}

fn summary(Checked { map, steps }: &Checked, bytes: &[u8]) -> String {
    let entries: usize = map.levels.iter().map(|l| if let Entries::Listed(e) = &l.entries { e.len() } else { 0 }).sum();
    let vars: usize = map.streams.iter().map(Vec::len).sum();
    let mut text = format!("fine, {} with {entries} ids, {vars} variables", map.name);
    if let Some(c) = map.collision() {
        let _ = write!(text, ", {} triangles ({} grid entries)", c.triangles, c.grid_entries);
    }
    if !map.scripts.run.is_empty() {
        let _ = write!(text, ", {} scripts on {} objects", map.scripts.programs.len(), map.scripts.run.len());
    }
    if !steps.is_empty() {
        let _ = write!(text, " that need {} kinds of steps (see `steps`)", steps.len());
    }
    let _ = write!(text, "; SHA-256 {}", hex(&Sha256::digest(bytes)));
    text
}

fn ids(map: &ServerMap, out: &mut String) {
    for level in &map.levels {
        let _ = writeln!(out, "level {} {:016x}", level.id, level.level);
        match &level.entries {
            Entries::Use(name) => {
                let _ = writeln!(out, "  the server's own list for {name}");
            }
            Entries::Listed(entries) => {
                for (i, entry) in entries.iter().enumerate() {
                    let handles: Vec<_> = entry.handles.iter().map(|h| format!("{h:04x}")).collect();
                    let _ = writeln!(out, "  {i:4}  {:016x}  {}", entry.name, handles.join(" "));
                }
            }
        }
    }
    for name in map.target_names() {
        let handles: Vec<_> = map.target(name).iter().map(|h| format!("{h:04x}")).collect();
        let _ = writeln!(out, "target {name}: {}", handles.join(" "));
    }
    for client in &map.clients {
        let Some(row) = map.client(client.level) else { continue };
        if let Some((object, entry)) = map.disc_id(row) {
            let _ = writeln!(out, "disc for {:?}: object {object:08x}, entry {entry}", client.platform);
        }
    }
}

fn run(args: &[String]) -> Result<(String, bool), String> {
    let (command, rest) = args.split_first().ok_or(USAGE)?;
    let o = options(rest)?;
    let mut out = String::new();
    let mut all_fine = true;
    match command.as_str() {
        "check" => {}
        "ids" | "steps" if o.files.len() == 1 => {}
        "ids" | "steps" => return Err(format!("{command} takes one file")),
        other => return Err(format!("unknown command {other}\n\n{USAGE}")),
    }
    for path in &o.files {
        let bytes = read(path).map_err(|e| format!("{path}: {e}"))?;
        match check(&o, path, &bytes, &mut out) {
            Some(checked) if command == "ids" => ids(&checked.map, &mut out),
            Some(checked) if command == "steps" => {
                for (step, programs) in &checked.steps {
                    let _ = writeln!(out, "{step}\t{}", programs.iter().map(String::as_str).collect::<Vec<_>>().join(","));
                }
            }
            Some(checked) => {
                let _ = writeln!(out, "{path}: {}", summary(&checked, &bytes));
            }
            None => all_fine = false,
        }
    }
    Ok((out, all_fine))
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match run(&args) {
        Ok((out, all_fine)) => {
            // a closed pipe is the reader's choice, not an error of ours
            let _ = std::io::stdout().write_all(out.as_bytes());
            if all_fine { ExitCode::SUCCESS } else { ExitCode::from(1) }
        }
        Err(text) => {
            eprintln!("{text}");
            ExitCode::from(2)
        }
    }
}
