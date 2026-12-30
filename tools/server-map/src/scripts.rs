//! The section `scripts` (F 10): its rows, and unpacking the programs.

use crate::map::{Flow, MapObject, Mode, ServerMap, Writer};
use crate::matches::Match;
use crate::read::*;
use crate::refs::RULES_SCRIPTS;
use crate::{Code, Problem, blob, json, limits, name_hash};
use serde_json::Value;
use std::collections::{HashMap, HashSet};

#[derive(Debug, Default)]
pub struct Scripts {
    pub programs: Vec<Program>,
    /// In the order in which they run.
    pub run: Vec<Run>,
    /// What the map's maker couldn't put into the file.
    pub missing: Vec<Missing>,
    /// The parts of the objects scripts ask about, by object. Each has its type and its own name.
    pub parts: HashMap<u64, Vec<(u64, u64)>>,
    /// Start values of variables that an object has for itself, by object and variable.
    pub locals: HashMap<(u64, u64), SetValue>,
    /// The lists of objects, in the level's order.
    pub lists: Vec<ObjectList>,
    pub bits: Vec<BitField>,
}

/// A list as its object has it when the match begins.
#[derive(Debug)]
pub struct ObjectList {
    pub object: u64,
    pub component: u64,
    /// The name hash of the type, one of `LIST_TYPES`.
    pub kind: u64,
    /// It never holds more values.
    pub most: usize,
    pub start: Vec<SetValue>,
}

#[derive(Debug)]
pub struct BitField {
    pub object: u64,
    pub component: u64,
    /// Name hashes of its bits, the lowest first.
    pub names: Vec<u64>,
}

const LIST_TYPES: [&str; 7] = ["FLAG", "INT", "REAL", "SYMBOL", "ACTOR", "REAL2", "REAL3"];

fn fits(ty: &str, value: &SetValue) -> bool {
    match value {
        SetValue::Flag(_) => ty == "FLAG",
        SetValue::Int(_) => ty == "INT",
        SetValue::Real(_) => ty == "REAL",
        SetValue::Symbol(_) => matches!(ty, "SYMBOL" | "ACTOR"),
        SetValue::Vector(_) => matches!(ty, "REAL2" | "REAL3"),
        SetValue::Text(_) | SetValue::None => false,
    }
}

#[derive(Debug)]
pub struct Program {
    pub id: String,
    /// Set for a script of the game.
    pub from: Option<FromGame>,
    /// The program as JSON, size and sum checked. Empty if the host lacks `scripts/1`.
    pub text: String,
    size: usize,
    pub(crate) role: Role,
}

/// Something one script can get from another, by the hash of its name.
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub(crate) enum Link {
    /// A variable or function of the other script.
    Own(u64),
    Shared(u64),
    Event(u64),
}

/// What a program has to do with others and with the match. Empty once the programs are loaded.
#[derive(Debug, Default)]
pub(crate) struct Role {
    /// It ends the match, or keeps one of the variables that belong to the rules.
    pub rules: bool,
    /// It can end the match, or sends an event that only the running script knows.
    pub ends: bool,
    /// It sends the event that calls everybody to the lobby.
    pub calls_home: bool,
    /// It follows that event: in a player's game nothing else does.
    pub goes_home: bool,
    /// Variables it reads, functions of others whose results it uses, and events it waits for.
    pub relies_on: HashSet<Link>,
    /// Its own variables and functions, the shared variables it writes and the events it sends.
    pub gives: Vec<Link>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct FromGame {
    pub script: u64,
    /// The maker changed it.
    pub changed: bool,
}

/// A script on an object.
#[derive(Debug)]
pub struct Run {
    /// A place in `programs`.
    pub program: usize,
    /// The script's own hash, which its events carry.
    pub module: u64,
    pub target: String,
    pub object: MapObject,
    pub optional: bool,
    /// Empty: all.
    pub gametypes: Vec<String>,
    /// Start values for this object, by the variable's name.
    pub set: Vec<(String, SetValue)>,
    pub(crate) program_id: String,
}

impl Run {
    pub fn runs_in(&self, gametype: &str) -> bool {
        self.gametypes.is_empty() || self.gametypes.iter().any(|g| g == gametype)
    }

    /// The first gametype of the mode in which this script runs.
    pub(crate) fn gametype_in<'m>(&self, mode: &'m Mode) -> Option<&'m str> {
        mode.gametypes.iter().map(String::as_str).find(|g| self.runs_in(g))
    }
}

#[derive(Clone, PartialEq, Debug, Default)]
pub enum SetValue {
    #[default]
    None,
    Int(i32),
    Real(f32),
    Flag(bool),
    /// A symbol or an actor.
    Symbol(u64),
    Text(String),
    /// Two to four numbers, the rest 0.
    Vector([f32; 4]),
}

#[derive(Debug)]
pub struct Missing {
    pub script: u64,
    pub targets: Vec<String>,
    pub why: WhyMissing,
    /// The nodes that can't be read.
    pub steps: Vec<String>,
    /// One sentence for people, without control characters.
    pub text: String,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum WhyMissing {
    #[default]
    NoGraph,
    UnreadStep,
}

pub fn read(r: &mut Reader, v: &Value, at: &At) -> Scripts {
    let o = r.object(v, at, &["programs", "run", "missing", "parts", "locals", "lists", "bits"]);
    let programs = r.optional(&o, "programs", list(0, limits::PROGRAMS, program)).unwrap_or_default();
    if programs.iter().map(|p| p.size).sum::<usize>() > limits::PROGRAMS_BYTES {
        r.problem(Code::TooBig, at, format!("the programs unpack to over {} bytes in all", limits::PROGRAMS_BYTES));
    }
    let part = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["type", "name"]);
        (r.required(&o, "type", hash), r.required(&o, "name", hash))
    };
    let parts = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["object", "has"]);
        (r.required(&o, "object", hash), r.required(&o, "has", list(0, limits::PARTS, part)))
    };
    let local = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["object", "name", "start"]);
        ((r.required(&o, "object", hash), r.required(&o, "name", hash)), r.required(&o, "start", set_value))
    };
    let object_list = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["object", "component", "type", "most", "start"]);
        let list = ObjectList {
            object: r.required(&o, "object", hash),
            component: r.required(&o, "component", hash),
            kind: r.required(&o, "type", hash),
            most: r.required(&o, "most", whole(0, 65_535)) as usize,
            start: r.optional(&o, "start", list(0, limits::LIST_VALUES, set_value)).unwrap_or_default(),
        };
        match LIST_TYPES.iter().find(|ty| name_hash(ty) == list.kind) {
            None => r.bad(&at.field("type"), "isn't the name hash of FLAG, INT, REAL, SYMBOL, ACTOR, REAL2 or REAL3"),
            Some(ty) if !list.start.iter().all(|v| fits(ty, v)) => r.bad(&at.field("start"), "has a value of another type"),
            _ => {}
        }
        list
    };
    let bit_field = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["object", "component", "names"]);
        BitField { object: r.required(&o, "object", hash), component: r.required(&o, "component", hash), names: r.required(&o, "names", list(0, 32, hash)) }
    };
    let lists = r.optional(&o, "lists", list(0, limits::LISTS, object_list)).unwrap_or_default();
    if lists.iter().map(|l| l.start.len()).sum::<usize>() > limits::ALL_LIST_VALUES {
        r.problem(Code::TooBig, at, format!("the lists begin with over {} values in all", limits::ALL_LIST_VALUES));
    }
    Scripts {
        lists,
        bits: r.optional(&o, "bits", list(0, limits::BIT_FIELDS, bit_field)).unwrap_or_default(),
        parts: r.optional(&o, "parts", list(0, limits::OBJECTS_WITH_PARTS, parts)).unwrap_or_default().into_iter().collect(),
        locals: r.optional(&o, "locals", list(0, limits::LOCALS, local)).unwrap_or_default().into_iter().collect(),
        programs,
        run: r.required(&o, "run", list(0, limits::RUNNING, run)),
        missing: r.optional(&o, "missing", list(0, limits::MISSING, missing)).unwrap_or_default(),
    }
}

fn program(r: &mut Reader, v: &Value, at: &At) -> Program {
    let o = r.object(v, at, &["id", "language", "from", "packing", "size", "sha256", "data"]);
    r.optional(&o, "language", word(&[("graph", ())]));
    r.required(&o, "packing", word(&[("zstd+base64", ())]));
    let size = |r: &mut Reader, v: &Value, at: &At| {
        let size = whole(2, i64::from(u32::MAX))(r, v, at) as usize;
        if size > limits::PROGRAM_BYTES {
            r.problem(Code::TooBig, at, format!("at most {} bytes for a program", limits::PROGRAM_BYTES));
        }
        size
    };
    r.required(&o, "sha256", |r, v, at| {
        sha256(r, v, at);
    });
    r.required(&o, "data", |r, v, at| {
        string(r, v, at);
    });
    let from = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["script", "changed"]);
        FromGame { script: r.required(&o, "script", hash), changed: r.required(&o, "changed", boolean) }
    };
    Program {
        id: r.required(&o, "id", name),
        from: r.optional(&o, "from", from),
        text: String::new(),
        size: r.required(&o, "size", size),
        role: Role::default(),
    }
}

fn run(r: &mut Reader, v: &Value, at: &At) -> Run {
    let o = r.object(v, at, &["program", "module", "target", "optional", "gametypes", "set"]);
    let set = |r: &mut Reader, v: &Value, at: &At| match v.as_object() {
        Some(values) if values.len() <= 256 => {
            values.iter().map(|(variable, v)| (variable.clone(), set_value(r, v, &at.field(variable)))).collect()
        }
        _ => {
            r.bad(at, "must be an object with at most 256 fields");
            Vec::new()
        }
    };
    Run {
        program: 0,
        module: r.required(&o, "module", hash),
        target: r.required(&o, "target", object_name),
        object: MapObject::default(),
        optional: r.optional(&o, "optional", boolean).unwrap_or_default(),
        gametypes: r.optional(&o, "gametypes", list(1, 16, text_up_to(63))).unwrap_or_default(),
        set: r.optional(&o, "set", set).unwrap_or_default(),
        program_id: r.required(&o, "program", name),
    }
}

/// A plain input of F 10.3, such as `{"i": 5}`.
fn set_value(r: &mut Reader, v: &Value, at: &At) -> SetValue {
    let Some((kind, value)) = v.as_object().filter(|o| o.len() == 1).and_then(|o| o.iter().next()) else {
        r.bad(at, "must look like {\"i\": 5}, with one of i, r, b, s, a, t, v");
        return SetValue::None;
    };
    let at = &at.field(kind);
    match kind.as_str() {
        "i" => SetValue::Int(whole(i64::from(i32::MIN), i64::from(i32::MAX))(r, value, at) as i32),
        "r" => SetValue::Real(real(r, value, at)),
        "b" => SetValue::Flag(boolean(r, value, at)),
        "s" | "a" => SetValue::Symbol(hash(r, value, at)),
        "t" => {
            let text = string(r, value, at);
            if text.len() > 63 {
                r.problem(Code::TooBig, at, "over 63 bytes");
            }
            SetValue::Text(text.to_owned())
        }
        "v" => {
            let mut lanes = [0.0; 4];
            for (lane, n) in lanes.iter_mut().zip(list(2, 4, real)(r, value, at)) {
                *lane = n;
            }
            SetValue::Vector(lanes)
        }
        _ => {
            r.bad(at, "unknown kind of value, known are i, r, b, s, a, t, v");
            SetValue::None
        }
    }
}

fn missing(r: &mut Reader, v: &Value, at: &At) -> Missing {
    let o = r.object(v, at, &["script", "targets", "why", "steps", "text"]);
    let why = [("no_graph", WhyMissing::NoGraph), ("unread_step", WhyMissing::UnreadStep)];
    Missing {
        script: r.required(&o, "script", hash),
        targets: r.required(&o, "targets", list(1, limits::MISSING_TARGETS, object_name)),
        why: r.required(&o, "why", word(&why)),
        steps: r.optional(&o, "steps", list(0, 64, text_up_to(16))).unwrap_or_default(),
        text: r.required(&o, "text", text).chars().filter(|c| !c.is_control()).collect(),
    }
}

/// Unpacks every program, one after the other, and looks for two writers of one variable.
pub fn unpack(map: &mut ServerMap, block: &Value) -> Result<(), Vec<Problem>> {
    let mut problems = Vec::new();
    let blocks = block.get("programs").and_then(Value::as_array).into_iter().flatten();
    let mut writes = Vec::new();
    let mut of_rules: HashSet<u64> = map.streams.iter().flatten().filter(|v| v.writer == Writer::Core).map(|v| v.key).collect();
    let mut events = HashSet::from([END_EVENT]);
    for (keys, sent) in map.matches.iter().map(Match::of_rules) {
        of_rules.extend(keys);
        events.extend(sent);
    }
    for (i, block) in blocks.enumerate().take(map.scripts.programs.len()) {
        let program = &mut map.scripts.programs[i];
        match unpack_one(block, i, program, &events) {
            Ok(keys) => {
                program.role.rules |= keys.iter().any(|w| of_rules.contains(&w.key));
                program.role.gives.extend(keys.iter().map(|w| Link::Shared(w.key)));
                writes.push(keys);
            }
            Err(problem) => {
                writes.push(Vec::new());
                if problems.len() < limits::PROBLEMS {
                    problems.push(problem);
                }
            }
        }
    }
    if problems.is_empty() {
        two_writers(map, &writes, &mut problems);
    }
    if problems.is_empty() { Ok(()) } else { Err(problems) }
}

/// A step that writes a shared variable whose key stands in the script.
struct Write {
    key: u64,
    step: String,
}

fn unpack_one(block: &Value, i: usize, program: &mut Program, events: &HashSet<u64>) -> Result<Vec<Write>, Problem> {
    let at = format!("/scripts/programs/{i}");
    let bad = |text: String| Problem::new(Code::BadScript, &at, format!("\"{}\" {text}", program.id));
    let raw = blob::unpack(block, &at, program.size, Code::BadScript)?;
    let json = json::parse(&raw, limits::PROGRAM_NESTING).map_err(|p| match p.code {
        Code::TooBig => Problem::new(Code::TooBig, &at, format!("\"{}\": {}", program.id, p.text)),
        _ => bad(format!("isn't good JSON: {}", p.text)),
    })?;
    if json.get("program").and_then(Value::as_f64) != Some(1.0) {
        return Err(bad("isn't a program of version 1".into()));
    }
    let text = String::from_utf8(raw).map_err(|_| bad("isn't UTF-8".into()))?;
    program.text = text;
    program.role = role(&json, events);
    program.role.rules |= program.from.is_some_and(|from| RULES_SCRIPTS.contains(&from.script));
    Ok(shared_writes(&json))
}

/// The two ways in which scripts end a match: this step, and this event to everybody.
const END_STEP: &str = "R15NetReturnToLobbyNode";
const END_EVENT: u64 = 0x6574_2a42_0357_6093;

/// The questions that answer with a shared variable.
const SHARED_READS: [&str; 4] = ["R15NetFlag", "R15NetInt", "R15NetReal", "R15NetSymbol"];

/// `events`: those only a script with the rules sends.
fn role(program: &Value, events: &HashSet<u64>) -> Role {
    let rows = |key: &str| program.get(key).and_then(Value::as_array).into_iter().flatten();
    let hash = |v: Option<&Value>| u64::from_str_radix(v?.as_str()?, 16).ok();
    let input = |inputs: Option<&Value>, name: &str| hash(inputs?.get(name)?.get("s"));
    let word = |v: Option<&'_ Value>| v.and_then(Value::as_str).unwrap_or("").to_owned();

    let senders = rows("steps").filter(|s| word(s.get("do")).contains("SendEvent"));
    let any_event = senders.clone().any(|s| s.get("in").and_then(|i| i.get("name")?.get("x")).is_some());
    let inputs = senders.filter_map(|s| s.get("in").and_then(Value::as_object)).flat_map(|inputs| inputs.values());
    let sent: Vec<u64> = inputs.filter_map(|v| hash(v.get("s"))).collect();
    let results: HashSet<String> = rows("values").filter(|v| word(v.get(0)) == "out").map(|v| word(v.get(1))).collect();
    let calls = rows("steps").filter(|s| word(s.get("do")) == "CallExternalFunction" && results.contains(&word(s.get("id"))));
    let asks = rows("values").filter(|v| word(v.get(1)).starts_with("ExternalScript"));
    let reads = asks.filter_map(|v| input(v.get(3), "variablename").or_else(|| input(v.get(3), "name")));
    let own = rows("vars").chain(rows("functions"));
    let own = own.flat_map(|row| [hash(row.get("hash")), hash(row.get("alias"))]).flatten().filter(|h| *h != 0);
    let shared = rows("values").filter(|v| SHARED_READS.contains(&word(v.get(1)).as_str())).filter_map(|v| input(v.get(3), "name"));
    let heard = rows("starts").filter_map(|s| hash(s.get("event")));
    let end_step = rows("steps").any(|s| word(s.get("do")) == END_STEP);
    Role {
        rules: end_step || sent.iter().any(|h| events.contains(h)),
        ends: end_step || any_event || sent.contains(&END_EVENT),
        calls_home: sent.contains(&END_EVENT),
        goes_home: end_step && heard.clone().any(|h| h == END_EVENT),
        relies_on: (calls.filter_map(|s| input(s.get("in"), "function")).chain(reads).map(Link::Own))
            .chain(shared.map(Link::Shared))
            .chain(heard.map(Link::Event))
            .collect(),
        gives: own.map(Link::Own).chain(sent.iter().map(|h| Link::Event(*h))).collect(),
    }
}

fn shared_writes(program: &Value) -> Vec<Write> {
    let steps = program.get("steps").and_then(Value::as_array).into_iter().flatten();
    let writes = steps.filter(|s| s.get("do").and_then(Value::as_str).is_some_and(|d| d.starts_with("R15NetSet")));
    let fixed = writes.filter_map(|step| {
        let input = |name: &str, kind: &str| step.get("in")?.get(name)?.get(kind);
        let unset = |name: &str| {
            step.get("in").and_then(|i| i.get(name)).is_none() || input(name, "b").and_then(Value::as_bool) == Some(false)
        };
        // these put something of the object into the key, so it isn't the plain name
        if !unset("instanced") || !unset("localvars") {
            return None;
        }
        let key = u64::from_str_radix(input("name", "s")?.as_str()?, 16).ok()?;
        Some(Write { key, step: clip(step.get("id").and_then(Value::as_str).unwrap_or("?")) })
    });
    fixed.collect()
}

/// F section 6, "One writer in every mode".
fn two_writers(map: &ServerMap, writes: &[Vec<Write>], problems: &mut Vec<Problem>) {
    let reflexes = map.events.reflexes.iter().map(|r| r.key);
    let by_the_file: HashSet<u64> = reflexes.chain(map.places.breakables.iter().filter_map(|b| b.key)).collect();
    let vars: HashMap<u64, _> = map.streams.iter().flatten().map(|v| (v.key, v)).collect();
    let mut told = HashSet::new();
    for run in &map.scripts.run {
        let program = &map.scripts.programs[run.program];
        for write in writes.get(run.program).into_iter().flatten() {
            let Some(var) = vars.get(&write.key) else { continue };
            let modes = map.modes.iter().filter(|m| m.flow != Flow::Relay);
            let owner = if by_the_file.contains(&write.key) {
                modes.clone().find_map(|m| run.gametype_in(m)).map(|g| (g, "a reflex or breakable of this file writes"))
            } else {
                let kept = |m: &&Mode| match var.writer {
                    Writer::Mode => false,
                    Writer::None => true,
                    Writer::Core => m.flow != Flow::Scripts && !var.part.is_some_and(|part| m.takes.contains(&part)),
                };
                modes.clone().filter(kept).find_map(|m| run.gametype_in(m)).map(|g| (g, "the server keeps"))
            };
            let Some((gametype, owner)) = owner else { continue };
            if problems.len() < limits::PROBLEMS && told.insert((run.program, write.key)) {
                let text = format!(
                    "\"{}\", step {}: writes the variable {:016x}, which in {} {owner}",
                    program.id,
                    write.step,
                    write.key,
                    clip(gametype)
                );
                problems.push(Problem::new(Code::Twice, format!("/scripts/programs/{}", run.program), text));
            }
        }
    }
}
