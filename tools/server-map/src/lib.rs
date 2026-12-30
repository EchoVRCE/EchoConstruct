//! Reads and checks Echo server map files. `FORMAT.md` is the specification;
//! "F 9.2" in a comment means its section 9.2.
#![forbid(unsafe_code)]

mod blob;
mod collision;
mod json;
mod map;
mod matches;
#[cfg(feature = "programs")]
pub mod programs;
mod read;
mod refs;
mod scripts;

use std::fmt;

pub use collision::{Body, BodyObject, Collision};
pub use map::*;
pub use matches::{Against, Lock, Match, Teams, Test, When};
pub use refs::{ClientRow, fingerprint};
pub use scripts::{BitField, FromGame, Missing, ObjectList, Program, Run, Scripts, SetValue, WhyMissing};

use read::Reader;

/// F section 2. Fixed, not a setting: a file is good for every reader or for none.
pub mod limits {
    pub const FILE_BYTES: usize = 16 << 20;
    pub const JSON_BYTES: usize = 4 << 20;
    pub const NESTING: usize = 48;
    /// Commas and opening brackets outside of texts.
    pub const JSON_VALUES: usize = 250_000;
    pub const HANDLES: usize = 4_096;
    pub const TARGETS: usize = 1_024;
    /// A server keeps what each disc touches as one bit a goal.
    pub const GOALS: usize = 64;
    pub const COLLISION_BYTES: usize = 8 << 20;
    pub const WINDOW_LOG: u32 = 23;
    pub const BODIES: usize = 256;
    pub const TRIANGLES: usize = 600_000;
    /// Bodies that belong to an object, and the triangles of one of them.
    pub const OBJECT_BODIES: usize = 64;
    pub const MOTIONS: usize = 1_024;
    pub const MOTIONS_OF_AN_OBJECT: usize = 64;
    /// Objects moved in a frame when all motions run: for each motion its own object and all that hangs on it.
    pub const MOVED_BY_MOTIONS: usize = 131_072;
    /// Zones that notice discs, times the discs and other loose objects they see: all of them may lie on one another.
    pub const DISC_LOOKS: usize = 50_000;
    pub const OBJECT_TRIANGLES: usize = 4_096;
    /// Bodies and triangles of all objects standing in a match, with the copies scripts create.
    pub const STANDING_BODIES: usize = 1_024;
    pub const STANDING_TRIANGLES: usize = 65_536;
    pub const CELLS_PER_TRIANGLE: usize = 4_096;
    pub const GRID_ENTRIES: usize = 1_500_000;
    pub const TRIANGLES_PER_CELL: usize = 8_192;
    pub const PROGRAMS: usize = 512;
    pub const RUNNING: usize = 1_024;
    /// Rows of `scripts.missing`, and the objects of one row.
    pub const MISSING: usize = 512;
    pub const MISSING_TARGETS: usize = 1_024;
    /// Objects in `scripts.parts`, and the parts of one of them.
    pub const OBJECTS_WITH_PARTS: usize = 1_024;
    pub const PARTS: usize = 256;
    pub const LOCALS: usize = 1_024;
    pub const LISTS: usize = 1_024;
    /// In one list, and in all of a file.
    pub const LIST_VALUES: usize = 1_024;
    pub const ALL_LIST_VALUES: usize = 4_096;
    pub const BIT_FIELDS: usize = 1_024;
    /// Unpacked, one and all of them.
    pub const PROGRAM_BYTES: usize = 1 << 20;
    pub const PROGRAMS_BYTES: usize = 8 << 20;
    pub const PROGRAM_NESTING: usize = 16;
    /// Locked objects of a row of `match`, the tests of a condition, and the values of one.
    pub const LOCKS: usize = 129;
    pub const TESTS: usize = 8;
    pub const TEST_VALUES: usize = 32;
    pub const PROBLEMS: usize = 20;
    /// What a loaded file may keep in memory, its walls among it.
    pub const KEPT_BYTES: usize = 64 << 20;
}

/// Memory that is kept for each byte of the file's JSON and of an unpacked program, at most (`tests/memory.rs`).
const KEPT_A_JSON_BYTE: usize = 6;
#[cfg(feature = "programs")]
const KEPT_A_PROGRAM_BYTE: usize = 5;

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub enum Capability {
    Ids,
    Vars,
    Events,
    Balance,
    Places,
    Collision,
    Objects,
    Motions,
    Scripts,
    Match,
}

impl Capability {
    pub const ALL: [Capability; 10] = [
        Capability::Ids,
        Capability::Vars,
        Capability::Events,
        Capability::Balance,
        Capability::Places,
        Capability::Collision,
        Capability::Objects,
        Capability::Motions,
        Capability::Scripts,
        Capability::Match,
    ];

    /// The name without its version. All are at version 1.
    pub fn name(self) -> &'static str {
        match self {
            Capability::Ids => "ids",
            Capability::Vars => "vars",
            Capability::Events => "events",
            Capability::Balance => "balance",
            Capability::Places => "places",
            Capability::Collision => "collision",
            Capability::Objects => "objects",
            Capability::Motions => "motions",
            Capability::Scripts => "scripts",
            Capability::Match => "match",
        }
    }

    /// From `"places/1"`.
    pub fn parse(text: &str) -> Option<Capability> {
        let name = text.strip_suffix("/1")?;
        Capability::ALL.into_iter().find(|c| c.name() == name)
    }
}

/// F section 13. `NeedsStep` comes only from [`programs::load`], which knows the server's steps.
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub enum Code {
    TooBig,
    NotJson,
    NotThisFormat,
    NewerVersion,
    Needs,
    NeedsStep,
    BadValue,
    BadRef,
    Twice,
    WrongHash,
    StockLevel,
    BadCollision,
    BadScript,
}

impl Code {
    pub const ALL: [Code; 13] = [
        Code::TooBig,
        Code::NotJson,
        Code::NotThisFormat,
        Code::NewerVersion,
        Code::Needs,
        Code::NeedsStep,
        Code::BadValue,
        Code::BadRef,
        Code::Twice,
        Code::WrongHash,
        Code::StockLevel,
        Code::BadCollision,
        Code::BadScript,
    ];

    pub fn name(self) -> &'static str {
        match self {
            Code::TooBig => "too_big",
            Code::NotJson => "not_json",
            Code::NotThisFormat => "not_this_format",
            Code::NewerVersion => "newer_version",
            Code::Needs => "needs",
            Code::NeedsStep => "needs_step",
            Code::BadValue => "bad_value",
            Code::BadRef => "bad_ref",
            Code::Twice => "twice",
            Code::WrongHash => "wrong_hash",
            Code::StockLevel => "stock_level",
            Code::BadCollision => "bad_collision",
            Code::BadScript => "bad_script",
        }
    }
}

/// Why a file can't be used. `at` is a JSON pointer, empty for the whole file.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Problem {
    pub code: Code,
    pub at: String,
    pub text: String,
}

impl Problem {
    pub(crate) fn new(code: Code, at: impl fmt::Display, text: impl Into<String>) -> Problem {
        Problem { code, at: at.to_string(), text: text.into() }
    }
}

impl fmt::Display for Problem {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} at {}: {}", self.code.name(), or_root(&self.at), self.text)
    }
}

/// Something odd that doesn't stop the file from being used.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Warning {
    pub at: String,
    pub text: String,
}

impl fmt::Display for Warning {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "warning at {}: {}", or_root(&self.at), self.text)
    }
}

fn or_root(at: &str) -> &str {
    if at.is_empty() { "/" } else { at }
}

/// What the host says about itself.
#[derive(Clone, Copy)]
pub struct Host<'a> {
    pub have: &'a [Capability],
    /// Level names the server has data of its own for.
    pub stock: &'a [&'a str],
    /// Stock level, and the SHA-256 of the one file allowed for it.
    pub allowed: &'a [(&'a str, [u8; 32])],
}

#[derive(Debug)]
pub struct Loaded {
    pub map: ServerMap,
    pub warnings: Vec<Warning>,
    /// Memory that `map` and its programs keep, rather too much than too little. Without the walls: the host builds his own.
    pub bytes: usize,
}

/// Checks a whole file. Either all of it is good, or there are 1 to 20 problems.
pub fn load(bytes: &[u8], host: &Host) -> Result<Loaded, Vec<Problem>> {
    if bytes.len() > limits::FILE_BYTES {
        return Err(vec![Problem::new(Code::TooBig, "", "the file is over 16 MiB")]);
    }
    let mut root = json::parse(bytes, limits::NESTING).map_err(|p| vec![p])?;
    let (skipped, json_bytes) = map::check_head(&root, bytes.len(), host)?;

    let mut reader = Reader::default();
    let mut map = map::read_map(&mut reader, &root, &skipped);
    if !reader.problems.is_empty() {
        return Err(reader.problems);
    }
    refs::check(&mut map, &skipped, &mut reader, bytes, host)?;
    if let Some(block) = root.get("collision")
        && !skipped.contains(&"collision")
        && host.have.contains(&Capability::Collision)
    {
        map.collision = Some(collision::check(block, &map).map_err(|p| vec![p])?);
    }
    if let Some(block) = root.get("scripts")
        && !skipped.contains(&"scripts")
        && host.have.contains(&Capability::Scripts)
    {
        scripts::unpack(&mut map, block)?;
    }
    map::move_balance(&mut root, &mut map);
    // each of these has to reach the host's log, however many other warnings there are
    let missing = map.scripts.missing.iter().enumerate();
    let missing = missing.map(|(i, row)| Warning { at: format!("/scripts/missing/{i}"), text: format!("script {:016x}: {}", row.script, row.text) });
    let warnings = reader.warnings.into_iter().chain(missing).collect();
    Ok(Loaded { map, warnings, bytes: json_bytes * KEPT_A_JSON_BYTE })
}

/// Lowercase digits, highest first.
pub fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// The game's CSymbol64 of a name.
pub fn name_hash(name: &str) -> u64 {
    name_hash_after(u64::MAX, name)
}

/// The hash of a name that begins with the one `start` is the hash of and goes on with `rest`.
pub fn name_hash_after(start: u64, rest: &str) -> u64 {
    const TABLE: [u64; 256] = {
        let mut table = [0u64; 256];
        let mut i = 0;
        while i < 256 {
            let mut bit = 0;
            while bit < 8 {
                if i >> bit & 1 == 1 {
                    table[i] ^= 0x2B59_2653_5897_936A << bit;
                }
                bit += 1;
            }
            i += 1;
        }
        table
    };
    rest.bytes().fold(start, |v, c| TABLE[(v >> 56) as usize] ^ u64::from(c.to_ascii_lowercase()) ^ (v << 8))
}

/// `ncaScript`: the component most variables of one object belong to, its first script.
pub const FIRST_SCRIPT: u64 = 0x6aea_99ee_b2ba_b6c4;

/// The key of a variable that belongs to one object (F 6). `var` is the hash of its plain name.
pub fn object_var_key(level: u64, handle: u16, component: u64, var: u64) -> u64 {
    name_hash(&format!("{level:016x}|{handle:016x}|{component:016x}|{var:016x}"))
}
