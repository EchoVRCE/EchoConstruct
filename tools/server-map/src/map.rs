//! The contents of a file, and reading them from JSON (the "shape" step of F section 13).

use crate::matches::{self, Match};
use crate::read::*;
use crate::scripts::{self, Scripts};
use crate::{Capability, Code, Collision, Host, Problem, limits};
use serde_json::{Map, Value};
use std::collections::BTreeMap;

pub type Point = [f64; 3];

#[derive(Debug)]
pub struct ServerMap {
    pub name: String,
    pub title: String,
    pub author: String,
    /// The maker's own version text.
    pub version: String,
    pub level: u64,
    pub net_fingerprint: [u8; 32],
    pub clients: Vec<Client>,
    pub check: Option<Check>,
    pub requires: Vec<String>,
    pub uses: Vec<String>,
    pub levels: Vec<Level>,
    pub disc: Option<ObjectRef>,
    /// The name of the disc's object.
    pub disc_name: Option<u64>,
    /// Objects without a network number that a script stands on or names.
    pub others: Vec<Other>,
    /// The level whose hash the variable messages carry, as a place in `levels`.
    pub vars_level: usize,
    pub streams: Vec<Vec<Var>>,
    pub events: Events,
    pub balance: Vec<BalanceDoc>,
    pub places: Places,
    pub loose: Vec<LooseObject>,
    pub motions: Vec<Motion>,
    /// What a server may know of matches that the scripts run, by mode (F 10.9).
    pub matches: Vec<Match>,
    pub scripts: Scripts,
    pub modes: Vec<Mode>,
    /// Kinds of match the map can't be played as, and why.
    pub not_for: Vec<NotFor>,
    pub(crate) collision: Option<Collision>,
    pub(crate) targets: BTreeMap<String, Target>,
    pub(crate) vars_level_id: String,
    /// The top-level fields the file has.
    pub(crate) sections: Vec<String>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Platform {
    #[default]
    Pc,
    Quest,
}

#[derive(Debug)]
pub struct Client {
    pub platform: Platform,
    pub level: u64,
    /// Level id, and the hash this client uses for it.
    pub sublevels: BTreeMap<String, u64>,
    /// Level id, and the list this client gets instead of the one in `ids`.
    pub entries: BTreeMap<String, Vec<Entry>>,
}

#[derive(Debug, Default)]
pub struct Check {
    pub symbol: u64,
    pub module: u64,
}

#[derive(Debug)]
pub struct Level {
    pub id: String,
    pub level: u64,
    pub entries: Entries,
}

#[derive(Debug)]
pub enum Entries {
    Listed(Vec<Entry>),
    /// The name of a level whose list the server has itself.
    Use(String),
}

#[derive(Debug)]
pub struct Entry {
    pub name: u64,
    pub handles: Vec<u16>,
    pub start: Start,
}

#[derive(Debug)]
pub struct Other {
    pub name: u64,
    pub level: String,
    pub start: Start,
}

/// Where an object is when its level loads, in the world.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Start {
    /// `None`: the file doesn't say.
    pub position: Option<Point>,
    pub rotation: [f64; 4],
    pub scale: Point,
    /// The object it hangs on, by name.
    pub parent: Option<u64>,
}

#[derive(Debug, Default)]
pub(crate) struct Target {
    /// Level id, entry, instance.
    pub refs: Vec<(String, usize, usize)>,
    pub single: bool,
    /// Filled in when the references are checked.
    pub handles: Vec<u16>,
}

/// An object that a script, a zone or a wall belongs to.
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct MapObject {
    /// The object's name hash, by which scripts know it. All bits set for `global`.
    pub actor: u64,
    /// A place in `levels`.
    pub level: usize,
    /// `None`: it has no network id.
    pub handle: Option<u16>,
}

impl Default for MapObject {
    fn default() -> Self {
        MapObject { actor: u64::MAX, level: 0, handle: None }
    }
}

#[derive(Debug, Default)]
pub struct ObjectRef {
    pub level: String,
    /// Its number among the level's moving objects.
    pub entry: u8,
    /// Its number among the level's touchable objects, where that is another one.
    pub touch_entry: Option<u32>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum VarType {
    #[default]
    Int,
    Real,
    Bool,
    Hash,
    Raw,
}

impl VarType {
    pub fn name(self) -> &'static str {
        match self {
            VarType::Int => "int",
            VarType::Real => "real",
            VarType::Bool => "bool",
            VarType::Hash => "hash",
            VarType::Raw => "raw",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Writer {
    #[default]
    None,
    Core,
    Mode,
}

#[derive(Debug)]
pub struct Var {
    pub key: u64,
    pub ty: VarType,
    pub writer: Writer,
    /// A `core` variable goes to the scripts in a mode that takes this piece (F section 6).
    pub part: Option<Piece>,
    /// The start value as on the wire.
    pub raw: u64,
    /// The upper 32 bits are a version; the server raises it with each change.
    pub versioned: bool,
    /// Set for a variable that belongs to one object. Quest has another key for it: `ServerMap::var_key`.
    pub of: Option<VarOf>,
    pub label: String,
}

#[derive(Debug, Default)]
pub struct VarOf {
    pub target: String,
    /// The hash of the variable's plain name.
    pub var: u64,
    /// The object's component that shares it: `FIRST_SCRIPT`, or the name of a further script.
    pub component: u64,
    pub handle: u16,
    /// The target's level, whose hash is in the key, as a place in `levels`.
    pub level: usize,
}

#[derive(Debug, Default)]
pub struct Events {
    pub send: Vec<SendEvent>,
    pub lists: Vec<EventList>,
    pub client: Vec<ClientRule>,
    pub reflexes: Vec<Reflex>,
}

#[derive(Debug)]
pub struct SendEvent {
    pub id: String,
    pub symbol: u64,
    pub module: u64,
    pub target: String,
    pub handle: u16,
    pub filter: u16,
}

#[derive(Debug)]
pub struct EventList {
    pub id: String,
    pub symbols: Vec<u64>,
    pub module: u64,
    pub target: String,
    pub handle: u16,
    pub filter: u16,
}

#[derive(Debug)]
pub struct ClientRule {
    pub symbol: u64,
    pub module: u64,
    pub target: Option<String>,
    pub handle: Option<u16>,
    pub then: Then,
    pub per_second: u8,
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Then {
    Relay,
    /// Ids from `events.send`.
    Answer(Vec<String>),
    /// For the scripts only.
    Mode,
}

#[derive(Debug)]
pub struct Reflex {
    pub on: ReflexOn,
    pub key: u64,
    pub raw: u64,
}

#[derive(Debug)]
pub enum ReflexOn {
    Event { symbol: u64, module: u64, target: Option<String>, handle: Option<u16> },
    TrackPoint(u16),
}

#[derive(Debug)]
pub struct BalanceDoc {
    pub name: String,
    pub json: Map<String, Value>,
}

#[derive(Debug, Default)]
pub struct Places {
    pub goals: Vec<Goal>,
    pub disc_spawns: Vec<DiscSpawn>,
    pub zones: Vec<Zone>,
    pub capture: Option<Capture>,
    pub track: Option<Track>,
    pub breakables: Vec<Breakable>,
    pub stations: Vec<Station>,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Cuboid {
    pub centre: Point,
    /// A unit quaternion, x y z w.
    pub rotation: [f64; 4],
    pub half: Point,
}

impl Default for Cuboid {
    fn default() -> Self {
        Cuboid { centre: [0.0; 3], rotation: [0.0, 0.0, 0.0, 1.0], half: [1.0; 3] }
    }
}

impl Cuboid {
    /// The point in the box's own space, measured from its centre.
    pub fn to_local(&self, p: Point) -> Point {
        let [x, y, z, w] = self.rotation;
        let v: Point = std::array::from_fn(|k| p[k] - self.centre[k]);
        let cross = |a: Point, b: Point| [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]];
        let back = [-x, -y, -z];
        let t = cross(back, v).map(|c| 2.0 * c);
        let u = cross(back, t);
        std::array::from_fn(|k| v[k] + w * t[k] + u[k])
    }

    pub fn contains(&self, p: Point) -> bool {
        let local = self.to_local(p);
        (0..3).all(|k| local[k].abs() <= self.half[k])
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Shape {
    Box(Cuboid),
    Sphere { centre: Point, radius: f64 },
}

impl Default for Shape {
    fn default() -> Self {
        Shape::Box(Cuboid::default())
    }
}

impl Shape {
    /// Touching counts.
    pub fn contains(&self, p: Point) -> bool {
        match self {
            Shape::Box(b) => b.contains(p),
            Shape::Sphere { centre, radius } => {
                let square: f64 = (0..3).map(|k| (p[k] - centre[k]).powi(2)).sum();
                square <= radius * radius
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Team {
    #[default]
    Blue,
    Orange,
    Spectator,
}

#[derive(Debug)]
pub struct Goal {
    pub id: String,
    pub defended_by: Option<Team>,
    pub scored_by: ScoredBy,
    pub area: Cuboid,
    pub zone_centre: Point,
    /// None: the server's own distances. Empty: every throw is zone 0.
    pub zones_from_m: Option<Vec<f64>>,
    /// The object scripts know the goal by.
    pub target: Option<String>,
    pub object: Option<MapObject>,
}

/// Which discs can score in a goal.
#[derive(Debug, Default)]
pub enum ScoredBy {
    #[default]
    MainDisc,
    Any,
    /// The discs' names, and what they name.
    These(Vec<String>, Vec<MapObject>),
}

#[derive(Debug)]
pub struct DiscSpawn {
    pub value: u8,
    pub at: Point,
}

#[derive(Debug)]
pub struct Zone {
    pub id: String,
    pub on: bool,
    pub positions: Vec<Shape>,
    /// The object scripts know the zone by.
    pub target: Option<String>,
    pub object: Option<MapObject>,
    /// The zone's own name on that object, which its events carry.
    pub component: Option<u64>,
    /// Events scripts hear when a player goes in or out.
    pub says_enter: Option<u64>,
    pub says_leave: Option<u64>,
    /// Whom it notices. Discs: and what else is `seen_by_zones`.
    pub players: bool,
    pub discs: bool,
}

#[derive(Debug)]
pub struct Capture {
    pub shapes: Vec<Shape>,
    pub lock_ms: u32,
    pub convert_ms: u32,
    pub points_per_second: f64,
    pub points_per_second_empty: f64,
    pub points_to_win: u32,
    pub rounds_to_win: u32,
}

#[derive(Debug)]
pub struct Track {
    pub points: Vec<TrackPoint>,
    pub touch_entry: u8,
    pub speed_mps: f64,
    pub attacker_factor: Vec<f64>,
    pub accel_mps2: f64,
    pub back_after_ms: u32,
    pub back_factor: f64,
    pub back_per_defender: f64,
    pub auto_mps: f64,
    pub checkpoint_adds_ms: u32,
}

#[derive(Debug)]
pub struct TrackPoint {
    pub n: u16,
    pub m: f64,
    pub at: Point,
    pub kind: Option<TrackKind>,
    /// The event scripts hear when the payload gets there for the first time.
    pub says: Option<u64>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TrackKind {
    Checkpoint,
    Stop,
    End,
}

#[derive(Debug)]
pub struct Breakable {
    pub id: String,
    pub slot: u8,
    pub target: String,
    /// A level id. `None` is the map itself.
    pub level: Option<String>,
    pub health: f64,
    pub area: Cuboid,
    pub offset_z: f64,
    pub back_after_ms: u32,
    pub key: Option<u64>,
    pub up_raw: u64,
    pub down_raw: u64,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum StationKind {
    #[default]
    Gear,
    Ability,
}

#[derive(Debug)]
pub struct Station {
    pub target: String,
    pub kind: StationKind,
    pub keys: Vec<u64>,
}

#[derive(Debug)]
pub struct LooseObject {
    pub id: String,
    pub object: ObjectRef,
    /// It is a disc: it can score, and has a disc's shape if it brings none.
    pub disc: bool,
    /// Zones that notice discs notice it.
    pub seen_by_zones: bool,
    /// The object scripts know it by.
    pub target: Option<String>,
    pub actor: Option<MapObject>,
    /// The first is home. Position and rotation.
    pub places: Vec<(Point, [f64; 4])>,
    pub hull: Vec<Point>,
    pub home_after_ms: u32,
}

/// A straight way an object goes while a script has this part of it switched on (F 9.4).
#[derive(Debug)]
pub struct Motion {
    pub target: String,
    pub object: MapObject,
    /// The name scripts switch it by.
    pub part: u64,
    pub from: Point,
    pub to: Point,
    pub speed_mps: f64,
    pub repeat: Repeat,
    /// Before it starts, and before each new round.
    pub wait_ms: u32,
    /// Degrees a second about the object's own axes.
    pub spin: Point,
    pub on: bool,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Repeat {
    /// Stops at the end, switches itself off and is ready to go again from the start.
    #[default]
    Once,
    BackAndForth,
    /// Jumps back to the start.
    Again,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Flow {
    /// The map's scripts alone.
    Scripts,
    #[default]
    Relay,
    Arena,
    ArenaPrivate,
    CombatCapture,
    CombatPayload,
    Social,
}

const FLOWS: [(&str, Flow); 7] = [
    ("scripts", Flow::Scripts),
    ("relay", Flow::Relay),
    ("arena", Flow::Arena),
    ("arena_private", Flow::ArenaPrivate),
    ("combat_capture", Flow::CombatCapture),
    ("combat_payload", Flow::CombatPayload),
    ("social", Flow::Social),
];

impl Flow {
    pub fn name(self) -> &'static str {
        FLOWS.iter().find(|(_, flow)| *flow == self).map_or("", |(name, _)| name)
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Part {
    #[default]
    Disc,
    Goals,
    Gear,
    Breakables,
    LooseObjects,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Piece {
    #[default]
    Clock,
    Score,
    Rounds,
    Respawn,
    Teams,
}

const PIECES: [(&str, Piece); 5] = [
    ("clock", Piece::Clock),
    ("score", Piece::Score),
    ("rounds", Piece::Rounds),
    ("respawn", Piece::Respawn),
    ("teams", Piece::Teams),
];

#[derive(Debug)]
pub struct Mode {
    pub gametypes: Vec<String>,
    pub flow: Flow,
    pub instead: Option<Flow>,
    pub parts: Vec<Part>,
    /// Pieces the built-in rules leave to the scripts.
    pub takes: Vec<Piece>,
    /// Variables that begin with another value than in `streams`: key and raw.
    pub start: Vec<(u64, u64)>,
    /// Players in a team, if the maker set it.
    pub team_size: Option<u8>,
    /// The map's scripts run in this mode, on the host the file was read for.
    pub scripts: bool,
}

#[derive(Debug)]
pub struct NotFor {
    pub gametypes: Vec<String>,
    /// For people.
    pub text: String,
}

impl Mode {
    /// What the host runs. `None`: it can't play this mode.
    pub fn runs(&self) -> Option<Flow> {
        if self.scripts || !self.needs_scripts() { Some(self.flow) } else { self.instead }
    }

    /// Players only meet there: nothing has to end it.
    pub(crate) fn is_lobby(&self) -> bool {
        self.gametypes.iter().all(|g| g.get(..6).is_some_and(|start| start.eq_ignore_ascii_case("social")))
    }

    pub(crate) fn needs_scripts(&self) -> bool {
        self.flow == Flow::Scripts || !self.takes.is_empty()
    }
}

/// Everything before the shape: `format`, `version`, `requires`, and the size without collision.
/// Returns the sections to leave alone, because they have a version this reader doesn't know, and that size.
pub fn check_head(root: &Value, bytes: usize, host: &Host) -> Result<(Vec<&'static str>, usize), Vec<Problem>> {
    let one = |code, at: &str, text: String| Err(vec![Problem::new(code, at, text)]);
    if root.get("format").and_then(Value::as_str) != Some("echo-server-map") {
        return one(Code::NotThisFormat, "/format", "must be \"echo-server-map\"; this is another kind of file".into());
    }
    if root.get("version").and_then(Value::as_f64) != Some(1.0) {
        return one(Code::NewerVersion, "/version", "this reader knows version 1 only".into());
    }
    let texts = |field: &str| root.get(field).and_then(Value::as_array).into_iter().flatten().filter_map(Value::as_str);
    let lacks = |c: &str| Capability::parse(c).is_none_or(|c| !host.have.contains(&c));
    let mut missing: Vec<String> = texts("requires").filter(|c| lacks(c)).map(clip).collect();
    let mut skipped = Vec::new();
    for listed in texts("uses") {
        let Some((section, version)) = listed.split_once('/') else { continue };
        if version == "1" {
            continue;
        }
        let Some(known) = Capability::ALL.into_iter().find(|c| c.name() == section) else { continue };
        if matches!(known, Capability::Ids | Capability::Vars) {
            missing.push(clip(listed));
        } else {
            skipped.push(known.name());
        }
    }
    if !missing.is_empty() {
        missing.truncate(limits::PROBLEMS);
        return one(Code::Needs, "/requires", format!("this server lacks {}", missing.join(", ")));
    }
    let programs = root.pointer("/scripts/programs").and_then(Value::as_array).into_iter().flatten();
    let blobs = programs.filter_map(|p| p.get("data")).chain(root.pointer("/collision/data"));
    let blob_bytes: usize = blobs.filter_map(Value::as_str).map(str::len).sum();
    let json_bytes = bytes.saturating_sub(blob_bytes);
    if json_bytes > limits::JSON_BYTES {
        return one(Code::TooBig, "", "more than 4 MiB besides collision.data and scripts.programs[].data".into());
    }
    Ok((skipped, json_bytes))
}

const DAY_MS: i64 = 86_400_000;

fn ms(r: &mut Reader, v: &Value, at: &At) -> u32 {
    whole(0, DAY_MS)(r, v, at) as u32
}

fn factor(r: &mut Reader, v: &Value, at: &At) -> f64 {
    number_in(0.0, 1000.0)(r, v, at)
}

fn point(r: &mut Reader, v: &Value, at: &At) -> Point {
    vector::<3>(-10_000.0, 10_000.0)(r, v, at)
}

/// Within reach of the game's object message (F 9.3).
fn near_point(r: &mut Reader, v: &Value, at: &At) -> Point {
    vector::<3>(-250.0, 250.0)(r, v, at)
}

const NO_ROTATION: [f64; 4] = [0.0, 0.0, 0.0, 1.0];

fn rotation(r: &mut Reader, v: &Value, at: &At) -> [f64; 4] {
    let before = r.problems.len();
    let q = vector::<4>(-1.001, 1.001)(r, v, at);
    let length = q.iter().map(|c| c * c).sum::<f64>().sqrt();
    if length < 0.5 {
        if r.problems.len() == before {
            r.bad(at, "a rotation shorter than 0.5");
        }
        return NO_ROTATION;
    }
    q.map(|c| c / length)
}

fn cuboid(r: &mut Reader, v: &Value, at: &At) -> Cuboid {
    let o = r.object(v, at, &["centre", "rotation", "half"]);
    let half = |r: &mut Reader, v: &Value, at: &At| {
        let half = vector::<3>(0.0, 10_000.0)(r, v, at);
        if v.is_array() && half.contains(&0.0) {
            r.bad(at, "each value must be above 0");
        }
        half
    };
    Cuboid {
        centre: r.required(&o, "centre", point),
        rotation: r.optional(&o, "rotation", rotation).unwrap_or(NO_ROTATION),
        half: r.required(&o, "half", half),
    }
}

fn shape(r: &mut Reader, v: &Value, at: &At) -> Shape {
    let o = r.object(v, at, &["box", "sphere"]);
    if v.is_object() && o.has("box") == o.has("sphere") {
        r.bad(at, "a shape is either a box or a sphere");
    }
    let sphere = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["centre", "radius"]);
        Shape::Sphere { centre: r.required(&o, "centre", point), radius: r.required(&o, "radius", number_above_0(1000.0)) }
    };
    if let Some(shape) = r.optional(&o, "sphere", sphere) {
        return shape;
    }
    Shape::Box(r.optional(&o, "box", cuboid).unwrap_or_default())
}

pub fn read_map(r: &mut Reader, root: &Value, skipped: &[&str]) -> ServerMap {
    let at = &At::ROOT;
    let o = r.object(
        root,
        at,
        &[
            "format",
            "version",
            "requires",
            "uses",
            "note",
            "map",
            "ids",
            "vars",
            "events",
            "balance",
            "places",
            "collision",
            "objects",
            "motions",
            "scripts",
            "match",
            "modes",
            "not_for",
        ],
    );
    let section = |name: &str| !skipped.contains(&name);
    let mut map = r.required(&o, "map", |r, v, at| Some(identity(r, v, at))).unwrap_or_else(empty_map);
    map.sections = root.as_object().into_iter().flat_map(Map::keys).cloned().collect();
    map.requires = r.required(&o, "requires", list(0, 32, capability));
    map.uses = r.optional(&o, "uses", list(0, 32, capability)).unwrap_or_default();
    r.optional(&o, "note", text);
    r.required(&o, "ids", |r, v, at| {
        let o = r.object(v, at, &["levels", "targets", "disc", "others"]);
        map.levels = r.required(&o, "levels", list(1, 16, level));
        map.targets = r.optional(&o, "targets", targets).unwrap_or_default();
        r.optional(&o, "disc", |r, v, at| {
            let o = r.object(v, at, &["level", "entry", "touch_entry", "name"]);
            map.disc = Some(object_ref(r, &o));
            map.disc_name = r.optional(&o, "name", hash);
        });
        map.others = r.optional(&o, "others", list(0, 2048, other)).unwrap_or_default();
    });
    r.required(&o, "vars", |r, v, at| {
        let o = r.object(v, at, &["level", "streams"]);
        map.vars_level_id = r.required(&o, "level", name);
        map.streams = r.required(&o, "streams", list(0, 8, list(0, 1024, var)));
    });
    if section("events") {
        map.events = r.optional(&o, "events", events).unwrap_or_default();
    }
    if section("balance") {
        map.balance = r.optional(&o, "balance", balance).unwrap_or_default();
    }
    if section("places") {
        map.places = r.optional(&o, "places", places).unwrap_or_default();
    }
    if section("collision") {
        r.optional(&o, "collision", collision_fields);
    }
    if section("objects") {
        map.loose = r.optional(&o, "objects", objects).unwrap_or_default();
    }
    if section("motions") {
        map.motions = r.optional(&o, "motions", list(0, limits::MOTIONS, motion)).unwrap_or_default();
    }
    if section("scripts") {
        map.scripts = r.optional(&o, "scripts", scripts::read).unwrap_or_default();
    }
    if section("match") {
        map.matches = r.optional(&o, "match", list(0, 16, matches::read)).unwrap_or_default();
    }
    map.modes = r.required(&o, "modes", list(1, 16, mode));
    map.not_for = r.optional(&o, "not_for", list(1, 16, not_for)).unwrap_or_default();
    map
}

fn capability(r: &mut Reader, v: &Value, at: &At) -> String {
    let s = string(r, v, at);
    let ok = s.split_once('/').is_some_and(|(section, version)| {
        !section.is_empty()
            && section.bytes().all(|b| b.is_ascii_lowercase() || b == b'_')
            && !version.is_empty()
            && version.bytes().all(|b| b.is_ascii_digit())
    });
    if v.is_string() && !ok {
        r.bad(at, format!("\"{}\" isn't a capability such as \"ids/1\"", clip(s)));
    }
    s.to_owned()
}

fn empty_map() -> ServerMap {
    ServerMap {
        name: String::new(),
        title: String::new(),
        author: String::new(),
        version: String::new(),
        level: 0,
        net_fingerprint: [0; 32],
        clients: Vec::new(),
        check: None,
        requires: Vec::new(),
        uses: Vec::new(),
        levels: Vec::new(),
        disc: None,
        disc_name: None,
        others: Vec::new(),
        vars_level: 0,
        streams: Vec::new(),
        events: Events::default(),
        balance: Vec::new(),
        places: Places::default(),
        loose: Vec::new(),
        motions: Vec::new(),
        matches: Vec::new(),
        modes: Vec::new(),
        not_for: Vec::new(),
        collision: None,
        targets: BTreeMap::new(),
        scripts: Scripts::default(),
        vars_level_id: String::new(),
        sections: Vec::new(),
    }
}

fn identity(r: &mut Reader, v: &Value, at: &At) -> ServerMap {
    let known = ["name", "title", "author", "version", "level", "made_with", "net_fingerprint", "clients", "check"];
    let o = r.object(v, at, &known);
    r.optional(&o, "made_with", text);
    let version = |r: &mut Reader, v: &Value, at: &At| {
        let s = text_up_to(32)(r, v, at);
        if v.is_string() && s.is_empty() {
            r.bad(at, "must not be empty");
        }
        s
    };
    ServerMap {
        name: r.required(&o, "name", name),
        title: r.optional(&o, "title", text).unwrap_or_default(),
        author: r.optional(&o, "author", text).unwrap_or_default(),
        version: r.required(&o, "version", version),
        level: r.required(&o, "level", hash),
        net_fingerprint: r.required(&o, "net_fingerprint", sha256),
        clients: r.required(&o, "clients", list(1, 2, client)),
        check: r.optional(&o, "check", |r, v, at| {
            let o = r.object(v, at, &["symbol", "module"]);
            Check { symbol: r.required(&o, "symbol", hash), module: r.required(&o, "module", hash) }
        }),
        ..empty_map()
    }
}

fn client(r: &mut Reader, v: &Value, at: &At) -> Client {
    let o = r.object(v, at, &["platform", "level", "sublevels", "entries"]);
    Client {
        platform: r.required(&o, "platform", word(&[("pc", Platform::Pc), ("quest", Platform::Quest)])),
        level: r.required(&o, "level", hash),
        sublevels: r.optional(&o, "sublevels", |r, v, at| by_level(r, v, at, hash)).unwrap_or_default(),
        entries: r.optional(&o, "entries", |r, v, at| by_level(r, v, at, list(0, 2048, entry))).unwrap_or_default(),
    }
}

fn by_level<T>(r: &mut Reader, v: &Value, at: &At, mut read: impl FnMut(&mut Reader, &Value, &At) -> T) -> BTreeMap<String, T> {
    let Some(fields) = v.as_object().filter(|f| f.len() <= 16) else {
        r.bad(at, "must be an object with at most 16 fields");
        return BTreeMap::new();
    };
    fields.iter().map(|(id, v)| (id.clone(), read(r, v, &at.field(id)))).collect()
}

fn entry(r: &mut Reader, v: &Value, at: &At) -> Entry {
    let o = r.object(v, at, &["name", "handles", "note", "position", "rotation", "scale", "parent"]);
    r.optional(&o, "note", text);
    let start = start(r, &o);
    Entry { name: r.required(&o, "name", hash), handles: r.required(&o, "handles", list(1, 256, handle)), start }
}

fn other(r: &mut Reader, v: &Value, at: &At) -> Other {
    let o = r.object(v, at, &["name", "level", "note", "position", "rotation", "scale", "parent"]);
    r.optional(&o, "note", text);
    let start = start(r, &o);
    Other { name: r.required(&o, "name", hash), level: r.required(&o, "level", name), start }
}

fn start(r: &mut Reader, o: &Object) -> Start {
    Start {
        position: r.optional(o, "position", point),
        rotation: r.optional(o, "rotation", rotation).unwrap_or(NO_ROTATION),
        scale: r.optional(o, "scale", point).unwrap_or([1.0; 3]),
        parent: r.optional(o, "parent", hash),
    }
}

fn level(r: &mut Reader, v: &Value, at: &At) -> Level {
    let o = r.object(v, at, &["id", "name", "level", "use", "entries"]);
    if v.is_object() && o.has("use") == o.has("entries") {
        r.bad(at, "a level has either \"entries\" or \"use\"");
    }
    r.optional(&o, "name", text);
    Level {
        id: r.required(&o, "id", name),
        level: r.required(&o, "level", hash),
        entries: match r.optional(&o, "use", text_up_to(63)) {
            Some(name) => Entries::Use(name),
            None => Entries::Listed(r.optional(&o, "entries", list(0, 2048, entry)).unwrap_or_default()),
        },
    }
}

fn targets(r: &mut Reader, v: &Value, at: &At) -> BTreeMap<String, Target> {
    let mut out = BTreeMap::new();
    let Some(fields) = v.as_object() else {
        r.bad(at, "must be an object");
        return out;
    };
    if fields.len() > limits::TARGETS {
        let text = format!("has {} targets, at most {} are allowed", fields.len(), limits::TARGETS);
        r.problem(Code::TooBig, at, text);
        return out;
    }
    for (id, v) in fields {
        let at = &at.field(id);
        if !is_name(id) {
            r.bad(at, "a target's name uses a to z, 0 to 9 and _, a letter first, at most 63");
        }
        let single = v.is_string();
        let refs = if single { vec![entry_ref(r, v, at)] } else { list(1, 64, entry_ref)(r, v, at) };
        out.insert(id.clone(), Target { refs, single, handles: Vec::new() });
    }
    out
}

/// `main/20` or `main/20#1`.
fn entry_ref(r: &mut Reader, v: &Value, at: &At) -> (String, usize, usize) {
    let s = string(r, v, at);
    let number = |s: &str, digits: usize| {
        let ok = (1..=digits).contains(&s.len()) && s.bytes().all(|b| b.is_ascii_digit());
        ok.then(|| s.parse().ok()).flatten()
    };
    let parsed = s.split_once('/').filter(|(level, _)| is_name(level)).and_then(|(level, rest)| {
        let (entry, instance) = rest.split_once('#').unwrap_or((rest, "0"));
        Some((level.to_owned(), number(entry, 4)?, number(instance, 3)?))
    });
    parsed.unwrap_or_else(|| {
        if v.is_string() {
            r.bad(at, format!("\"{}\" must look like \"main/20\" or \"main/20#1\"", clip(s)));
        }
        Default::default()
    })
}

fn object_ref(r: &mut Reader, o: &Object) -> ObjectRef {
    let entry = r.required(o, "entry", whole(0, 127)) as u8;
    let touch_entry = r.optional(o, "touch_entry", whole(0, 65_535)).map(|n| n as u32).filter(|n| *n != u32::from(entry));
    ObjectRef { level: r.required(o, "level", name), entry, touch_entry }
}

fn var(r: &mut Reader, v: &Value, at: &At) -> Var {
    let o = r.object(v, at, &["key", "type", "writer", "part", "raw", "start", "versioned", "of", "label"]);
    let types = [VarType::Int, VarType::Real, VarType::Bool, VarType::Hash, VarType::Raw].map(|t| (t.name(), t));
    let ty = r.required(&o, "type", word(&types));
    let writer = r.required(&o, "writer", word(&[("none", Writer::None), ("core", Writer::Core), ("mode", Writer::Mode)]));
    let part = r.optional(&o, "part", word(&PIECES));
    if part.is_some() && writer != Writer::Core {
        r.bad(&at.field("part"), "goes only with \"writer\": \"core\"");
    }
    if v.is_object() && o.has("raw") == o.has("start") {
        r.bad(at, "needs exactly one of \"raw\" and \"start\"");
    }
    let start = |r: &mut Reader, v: &Value, at: &At| match ty {
        VarType::Int => u64::from(whole(i64::from(i32::MIN), i64::from(i32::MAX))(r, v, at) as i32 as u32),
        VarType::Real => u64::from(real(r, v, at).to_bits()),
        VarType::Bool => u64::from(boolean(r, v, at)),
        VarType::Hash => hash(r, v, at),
        VarType::Raw => {
            r.bad(at, "a variable of type raw needs \"raw\", not \"start\"");
            0
        }
    };
    let raw = r.optional(&o, "raw", hash).or_else(|| r.optional(&o, "start", start));
    Var {
        key: r.required(&o, "key", hash),
        ty,
        writer,
        part,
        raw: raw.unwrap_or_default(),
        versioned: r.optional(&o, "versioned", boolean).unwrap_or_default(),
        of: r.optional(&o, "of", |r, v, at| {
            let o = r.object(v, at, &["target", "var", "component"]);
            VarOf {
                target: r.required(&o, "target", target_name),
                var: r.required(&o, "var", hash),
                component: r.optional(&o, "component", hash).unwrap_or(crate::FIRST_SCRIPT),
                ..VarOf::default()
            }
        }),
        label: r.optional(&o, "label", text).unwrap_or_default(),
    }
}

fn filter(r: &mut Reader, v: &Value, at: &At) -> u16 {
    let n = v.as_f64();
    if n != Some(5.0) && n != Some(13.0) {
        r.bad(at, "must be 5 or 13");
    }
    if n == Some(5.0) { 5 } else { 13 }
}

fn events(r: &mut Reader, v: &Value, at: &At) -> Events {
    let o = r.object(v, at, &["send", "lists", "client", "reflexes"]);
    let send = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["id", "symbol", "module", "target", "filter"]);
        SendEvent {
            id: r.required(&o, "id", name),
            symbol: r.required(&o, "symbol", hash),
            module: r.required(&o, "module", hash),
            target: r.required(&o, "target", target_name),
            handle: 0,
            filter: r.required(&o, "filter", filter),
        }
    };
    let event_list = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["id", "symbols", "module", "target", "filter"]);
        EventList {
            id: r.required(&o, "id", name),
            symbols: r.required(&o, "symbols", list(1, 64, hash)),
            module: r.required(&o, "module", hash),
            target: r.required(&o, "target", target_name),
            handle: 0,
            filter: r.required(&o, "filter", filter),
        }
    };
    Events {
        send: r.optional(&o, "send", list(0, 512, send)).unwrap_or_default(),
        lists: r.optional(&o, "lists", list(0, 64, event_list)).unwrap_or_default(),
        client: r.optional(&o, "client", list(0, 256, client_rule)).unwrap_or_default(),
        reflexes: r.optional(&o, "reflexes", list(0, 1024, reflex)).unwrap_or_default(),
    }
}

fn client_rule(r: &mut Reader, v: &Value, at: &At) -> ClientRule {
    let o = r.object(v, at, &["symbol", "module", "target", "then", "answer", "per_second", "id"]);
    let then = r.required(&o, "then", word(&[("relay", 0), ("answer", 1), ("mode", 2)]));
    let answer = r.optional(&o, "answer", list(1, 8, name));
    r.optional(&o, "id", name);
    if v.is_object() && answer.is_some() != (then == 1) {
        r.bad(at, "\"answer\" goes with \"then\": \"answer\" and with nothing else");
    }
    ClientRule {
        symbol: r.required(&o, "symbol", hash),
        module: r.required(&o, "module", hash),
        target: r.optional(&o, "target", target_name),
        handle: None,
        then: match then {
            1 => Then::Answer(answer.unwrap_or_default()),
            2 => Then::Mode,
            _ => Then::Relay,
        },
        per_second: r.optional(&o, "per_second", whole(1, 20)).unwrap_or(5) as u8,
    }
}

fn reflex(r: &mut Reader, v: &Value, at: &At) -> Reflex {
    let o = r.object(v, at, &["on", "key", "raw"]);
    let on = |r: &mut Reader, v: &Value, at: &At| {
        if v.get("track_point").is_some() {
            let o = r.object(v, at, &["track_point"]);
            return Some(ReflexOn::TrackPoint(r.required(&o, "track_point", whole(0, 65_535)) as u16));
        }
        let o = r.object(v, at, &["symbol", "module", "target"]);
        Some(ReflexOn::Event {
            symbol: r.required(&o, "symbol", hash),
            module: r.required(&o, "module", hash),
            target: r.optional(&o, "target", target_name),
            handle: None,
        })
    };
    Reflex {
        on: r.required(&o, "on", on).unwrap_or(ReflexOn::TrackPoint(0)),
        key: r.required(&o, "key", hash),
        raw: r.required(&o, "raw", hash),
    }
}

fn balance(r: &mut Reader, v: &Value, at: &At) -> Vec<BalanceDoc> {
    let o = r.object(v, at, &["docs"]);
    let doc = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["name", "json"]);
        r.required(&o, "json", |r, v, at| {
            if !v.is_object() {
                r.bad(at, "must be an object");
            }
        });
        BalanceDoc { name: r.required(&o, "name", text_up_to(127)), json: Map::new() }
    };
    r.required(&o, "docs", list(1, 64, doc))
}

/// Settings can be most of a file, so they are moved out of the parsed one at the end, not copied.
pub fn move_balance(root: &mut Value, map: &mut ServerMap) {
    let docs = root.pointer_mut("/balance/docs").and_then(Value::as_array_mut).into_iter().flatten();
    for (doc, v) in map.balance.iter_mut().zip(docs) {
        if let Some(Value::Object(json)) = v.get_mut("json").map(Value::take) {
            doc.json = json;
        }
    }
}

fn places(r: &mut Reader, v: &Value, at: &At) -> Places {
    let o = r.object(v, at, &["goals", "disc_spawns", "zones", "capture", "track", "breakables", "stations"]);
    let disc_spawn = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["value", "at"]);
        DiscSpawn { value: r.required(&o, "value", whole(0, 255)) as u8, at: r.required(&o, "at", near_point) }
    };
    let zone = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["id", "on", "positions", "target", "component", "says", "notices"]);
        let says = |r: &mut Reader, v: &Value, at: &At| {
            let o = r.object(v, at, &["enter", "leave"]);
            if v.is_object() && !o.has("enter") && !o.has("leave") {
                r.bad(at, "needs \"enter\", \"leave\" or both");
            }
            (r.optional(&o, "enter", hash), r.optional(&o, "leave", hash))
        };
        let (says_enter, says_leave) = r.optional(&o, "says", says).unwrap_or_default();
        let notices = r.optional(&o, "notices", words_once(&[("players", "players"), ("discs", "discs")])).unwrap_or_else(|| vec!["players"]);
        Zone {
            id: r.required(&o, "id", name),
            on: r.optional(&o, "on", boolean).unwrap_or(true),
            positions: r.required(&o, "positions", list(1, 32, shape)),
            target: r.optional(&o, "target", object_name),
            object: None,
            component: r.optional(&o, "component", hash),
            says_enter,
            says_leave,
            players: notices.contains(&"players"),
            discs: notices.contains(&"discs"),
        }
    };
    let station = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["target", "kind", "keys"]);
        Station {
            target: r.required(&o, "target", target_name),
            kind: r.required(&o, "kind", word(&[("gear", StationKind::Gear), ("ability", StationKind::Ability)])),
            keys: r.required(&o, "keys", list(1, 2, hash)),
        }
    };
    Places {
        goals: r.optional(&o, "goals", list(0, limits::GOALS, goal)).unwrap_or_default(),
        disc_spawns: r.optional(&o, "disc_spawns", list(0, 256, disc_spawn)).unwrap_or_default(),
        zones: r.optional(&o, "zones", list(0, 1024, zone)).unwrap_or_default(),
        capture: r.optional(&o, "capture", capture),
        track: r.optional(&o, "track", track),
        breakables: r.optional(&o, "breakables", list(0, 1024, breakable)).unwrap_or_default(),
        stations: r.optional(&o, "stations", list(0, 512, station)).unwrap_or_default(),
    }
}

fn rising(r: &mut Reader, at: &At, values: impl Iterator<Item = f64> + Clone, equal_ok: bool) {
    if values.clone().zip(values.skip(1)).any(|(a, b)| b < a || (b == a && !equal_ok)) {
        r.bad(at, "the distances must rise");
    }
}

fn goal(r: &mut Reader, v: &Value, at: &At) -> Goal {
    let o = r.object(v, at, &["id", "defended_by", "box", "zone_centre", "zones_from_m", "target", "scored_by"]);
    let area = r.required(&o, "box", cuboid);
    let zones_from_m = |r: &mut Reader, v: &Value, at: &At| {
        let list = list(0, 7, factor)(r, v, at);
        rising(r, at, list.iter().copied(), false);
        list
    };
    let scored_by = |r: &mut Reader, v: &Value, at: &At| match v.as_str() {
        Some("any") => ScoredBy::Any,
        Some(_) => {
            r.bad(at, "must be \"any\" or a list of discs");
            ScoredBy::MainDisc
        }
        None => ScoredBy::These(list(1, 128, object_name)(r, v, at), Vec::new()),
    };
    let sides = [("blue", Some(Team::Blue)), ("orange", Some(Team::Orange)), ("none", None)];
    Goal {
        id: r.required(&o, "id", name),
        defended_by: r.required(&o, "defended_by", word(&sides)),
        scored_by: r.optional(&o, "scored_by", scored_by).unwrap_or_default(),
        area,
        zone_centre: r.optional(&o, "zone_centre", point).unwrap_or(area.centre),
        zones_from_m: r.optional(&o, "zones_from_m", zones_from_m),
        target: r.optional(&o, "target", object_name),
        object: None,
    }
}

fn capture(r: &mut Reader, v: &Value, at: &At) -> Capture {
    let known =
        ["shapes", "lock_ms", "convert_ms", "points_per_second", "points_per_second_empty", "points_to_win", "rounds_to_win"];
    let o = r.object(v, at, &known);
    Capture {
        shapes: r.required(&o, "shapes", list(1, 16, shape)),
        lock_ms: r.optional(&o, "lock_ms", ms).unwrap_or(45_000),
        convert_ms: r.optional(&o, "convert_ms", ms).unwrap_or(4_000),
        points_per_second: r.optional(&o, "points_per_second", factor).unwrap_or(1.0),
        points_per_second_empty: r.optional(&o, "points_per_second_empty", factor).unwrap_or(0.5),
        points_to_win: r.optional(&o, "points_to_win", whole(1, 10_000)).unwrap_or(75) as u32,
        rounds_to_win: r.optional(&o, "rounds_to_win", whole(1, 100)).unwrap_or(2) as u32,
    }
}

fn track(r: &mut Reader, v: &Value, at: &At) -> Track {
    let known = [
        "points",
        "touch_entry",
        "speed_mps",
        "attacker_factor",
        "accel_mps2",
        "back_after_ms",
        "back_factor",
        "back_per_defender",
        "auto_mps",
        "checkpoint_adds_ms",
    ];
    let o = r.object(v, at, &known);
    let kinds = [("checkpoint", Some(TrackKind::Checkpoint)), ("stop", Some(TrackKind::Stop)), ("end", Some(TrackKind::End))];
    let track_point = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["n", "m", "at", "kind", "says"]);
        TrackPoint {
            n: r.required(&o, "n", whole(0, 65_535)) as u16,
            m: r.required(&o, "m", number_in(0.0, 10_000.0)),
            at: r.required(&o, "at", point),
            kind: r.optional(&o, "kind", word(&kinds)).flatten(),
            says: r.optional(&o, "says", hash),
        }
    };
    let points = |r: &mut Reader, v: &Value, at: &At| {
        let points = list(2, 1024, track_point)(r, v, at);
        rising(r, at, points.iter().map(|p| p.m), true);
        let end = points.iter().position(|p| p.kind == Some(TrackKind::End));
        if end.map(|i| i + 1) != Some(points.len()) {
            r.bad(at, "the last point, and only that one, must have \"kind\": \"end\"");
        }
        points
    };
    Track {
        points: r.required(&o, "points", points),
        touch_entry: r.optional(&o, "touch_entry", whole(0, 127)).unwrap_or(105) as u8,
        speed_mps: r.optional(&o, "speed_mps", factor).unwrap_or(1.25),
        attacker_factor: r.optional(&o, "attacker_factor", list(0, 16, factor)).unwrap_or_else(|| vec![1.0, 1.2, 1.3, 1.35]),
        accel_mps2: r.optional(&o, "accel_mps2", factor).unwrap_or(1.0),
        back_after_ms: r.optional(&o, "back_after_ms", ms).unwrap_or(6_000),
        back_factor: r.optional(&o, "back_factor", factor).unwrap_or(0.2),
        back_per_defender: r.optional(&o, "back_per_defender", factor).unwrap_or(0.1),
        auto_mps: r.optional(&o, "auto_mps", factor).unwrap_or(0.15),
        checkpoint_adds_ms: r.optional(&o, "checkpoint_adds_ms", ms).unwrap_or(120_000),
    }
}

fn breakable(r: &mut Reader, v: &Value, at: &At) -> Breakable {
    let known = ["id", "slot", "target", "level", "health", "box", "offset_z", "back_after_ms", "key", "up_raw", "down_raw"];
    let o = r.object(v, at, &known);
    Breakable {
        id: r.required(&o, "id", name),
        slot: r.required(&o, "slot", whole(0, 255)) as u8,
        target: r.required(&o, "target", target_name),
        level: r.optional(&o, "level", name),
        health: r.required(&o, "health", number_above_0(100_000.0)),
        area: r.required(&o, "box", cuboid),
        offset_z: r.optional(&o, "offset_z", number_in(-100.0, 100.0)).unwrap_or(0.0),
        back_after_ms: r.optional(&o, "back_after_ms", ms).unwrap_or(30_000),
        key: r.optional(&o, "key", hash),
        up_raw: r.optional(&o, "up_raw", hash).unwrap_or(1),
        down_raw: r.optional(&o, "down_raw", hash).unwrap_or(0),
    }
}

/// Only the fields; the block itself has its own step.
fn collision_fields(r: &mut Reader, v: &Value, at: &At) {
    let known = ["layout", "packing", "bodies", "triangles", "size", "sha256", "objects_pass", "objects", "data"];
    let o = r.object(v, at, &known);
    let object = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["body", "target", "on"]);
        r.required(&o, "body", whole(0, i64::from(u32::MAX)));
        r.required(&o, "target", object_name);
        r.optional(&o, "on", boolean);
    };
    r.optional(&o, "objects", list(0, limits::OBJECT_BODIES, object));
    let any = || whole(0, i64::from(u32::MAX));
    r.required(&o, "layout", word(&[("tri-cm16/1", ())]));
    r.required(&o, "packing", word(&[("zstd+base64", ())]));
    r.required(&o, "bodies", any());
    r.required(&o, "triangles", any());
    r.required(&o, "size", any());
    r.required(&o, "sha256", |r, v, at| {
        sha256(r, v, at);
    });
    r.optional(&o, "objects_pass", list(0, limits::BODIES, any()));
    r.required(&o, "data", |r, v, at| {
        string(r, v, at);
    });
}

fn objects(r: &mut Reader, v: &Value, at: &At) -> Vec<LooseObject> {
    let o = r.object(v, at, &["loose"]);
    let place = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["at", "rotation"]);
        (r.required(&o, "at", near_point), r.optional(&o, "rotation", rotation).unwrap_or(NO_ROTATION))
    };
    let loose = |r: &mut Reader, v: &Value, at: &At| {
        let o = r.object(v, at, &["id", "level", "entry", "touch_entry", "disc", "seen_by_zones", "target", "places", "hull", "home_after_ms"]);
        let disc = r.optional(&o, "disc", boolean).unwrap_or(false);
        LooseObject {
            id: r.required(&o, "id", name),
            object: object_ref(r, &o),
            disc,
            seen_by_zones: r.optional(&o, "seen_by_zones", boolean).unwrap_or(disc),
            target: r.optional(&o, "target", object_name),
            actor: None,
            places: r.required(&o, "places", list(1, 32, place)),
            hull: r.optional(&o, "hull", list(4, 64, near_point)).unwrap_or_default(),
            home_after_ms: r.optional(&o, "home_after_ms", ms).unwrap_or(300_000),
        }
    };
    r.required(&o, "loose", list(1, 256, loose))
}

/// The shortest way: any shorter, and its time is nothing a frame can count.
const LEAST_WAY: f64 = 1e-4;

fn motion(r: &mut Reader, v: &Value, at: &At) -> Motion {
    let o = r.object(v, at, &["target", "part", "from", "to", "speed_mps", "repeat", "wait_ms", "spin", "on"]);
    let repeats = [("once", Repeat::Once), ("back_and_forth", Repeat::BackAndForth), ("again", Repeat::Again)];
    let motion = Motion {
        target: r.required(&o, "target", object_name),
        object: MapObject::default(),
        part: r.required(&o, "part", hash),
        from: r.required(&o, "from", point),
        to: r.required(&o, "to", point),
        speed_mps: r.required(&o, "speed_mps", number_above_0(10_000.0)),
        repeat: r.optional(&o, "repeat", word(&repeats)).unwrap_or_default(),
        wait_ms: r.optional(&o, "wait_ms", ms).unwrap_or(0),
        spin: r.optional(&o, "spin", vector(-36_000.0, 36_000.0)).unwrap_or_default(),
        on: r.optional(&o, "on", boolean).unwrap_or(false),
    };
    let way = (0..3).map(|k| (motion.to[k] - motion.from[k]).powi(2)).sum::<f64>().sqrt();
    if o.has("from") && o.has("to") && way < LEAST_WAY {
        r.bad(&at.field("to"), "is the same place as from");
    }
    motion
}

/// Words without repeats.
fn words_once<T: Copy + PartialEq>(words: &[(&str, T)]) -> impl Fn(&mut Reader, &Value, &At) -> Vec<T> {
    move |r, v, at| {
        let list = list(0, words.len(), word(words))(r, v, at);
        if (1..list.len()).any(|i| list[..i].contains(&list[i])) && r.problems.is_empty() {
            r.bad(at, "names something twice");
        }
        list
    }
}

fn mode(r: &mut Reader, v: &Value, at: &At) -> Mode {
    let o = r.object(v, at, &["gametypes", "flow", "instead", "parts", "takes", "start", "team_size"]);
    let instead = r.optional(&o, "instead", word(&FLOWS));
    if instead == Some(Flow::Scripts) {
        r.bad(&at.field("instead"), "must be a flow the server has itself, not \"scripts\"");
    }
    let flow = r.required(&o, "flow", |r, v, at| match (v.as_str(), instead) {
        (Some(new), Some(instead)) if !FLOWS.iter().any(|(known, _)| *known == new) => {
            r.warn(at, format!("this reader doesn't know \"{}\" and takes {} instead", clip(new), instead.name()));
            instead
        }
        _ => word(&FLOWS)(r, v, at),
    });
    let parts = [
        ("disc", Part::Disc),
        ("goals", Part::Goals),
        ("gear", Part::Gear),
        ("breakables", Part::Breakables),
        ("loose_objects", Part::LooseObjects),
    ];
    Mode {
        gametypes: r.required(&o, "gametypes", gametypes),
        flow,
        instead,
        parts: r.optional(&o, "parts", words_once(&parts)).unwrap_or_default(),
        takes: r.optional(&o, "takes", words_once(&PIECES)).unwrap_or_default(),
        start: r.optional(&o, "start", list(0, 1024, start_value)).unwrap_or_default(),
        team_size: r.optional(&o, "team_size", whole(1, 16)).map(|n| n as u8),
        scripts: false,
    }
}

fn gametypes(r: &mut Reader, v: &Value, at: &At) -> Vec<String> {
    list(1, 16, text_up_to(63))(r, v, at)
}

fn start_value(r: &mut Reader, v: &Value, at: &At) -> (u64, u64) {
    let o = r.object(v, at, &["key", "raw"]);
    (r.required(&o, "key", hash), r.required(&o, "raw", hash))
}

fn not_for(r: &mut Reader, v: &Value, at: &At) -> NotFor {
    let o = r.object(v, at, &["gametypes", "text"]);
    NotFor { gametypes: r.required(&o, "gametypes", gametypes), text: r.required(&o, "text", text) }
}
