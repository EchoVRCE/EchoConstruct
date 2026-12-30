//! What the parts of a file say about each other, the network fingerprint, and the
//! questions a server asks a loaded map.

use crate::map::*;
use crate::read::{Reader, actor, clip};
use crate::matches;
use crate::scripts::Run;
use crate::{Capability, Code, Collision, Host, Problem, hex, limits, name_hash, object_var_key};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::fmt::{Display, Write};
use std::hash::Hash;

const PLAYERS_LEVEL: &str = "r14_glb_global_mp";
/// Handles the players' level has when the server uses its own list for it.
const PLAYERS_HANDLES: u16 = 27;
const EVERYBODY: u16 = 0x0fff;
// The game finds an object by these bits of its handle alone.
const PLACE: u16 = 0x0fff;
/// The game's own rules for arena, combat and lobby (F 10.1).
pub(crate) const RULES_SCRIPTS: [u64; 3] = [0x0831_7e89_cc3a_e611, 0x6fa8_cc9c_d721_a563, 0x3896_5d90_ab25_e230];

/// How many objects a built-in flow takes for a target.
#[derive(Clone, Copy, PartialEq)]
enum Count {
    One,
    OneOrNone,
    Any,
}

/// Targets a built-in flow looks for (F section 5).
fn flow_targets(flow: Flow) -> &'static [(&'static str, Count)] {
    use Count::{Any, One, OneOrNone};
    match flow {
        Flow::Arena | Flow::ArenaPrivate => &[("match", One), ("disc_fx", One), ("rules_panel", One)],
        Flow::CombatCapture => &[("match", One), ("game_state", OneOrNone), ("capture", One), ("gear", Any)],
        Flow::CombatPayload => &[("match", One), ("game_state", OneOrNone), ("payload", One), ("gear", Any)],
        Flow::Scripts | Flow::Relay | Flow::Social => &[],
    }
}

#[derive(Default)]
struct Found(Vec<Problem>);

impl Found {
    fn add(&mut self, code: Code, at: impl Display, text: impl Into<String>) {
        if self.0.len() < limits::PROBLEMS {
            self.0.push(Problem::new(code, at, text));
        }
    }

    /// Notes each value that stands more than once.
    fn unique<T: Eq + Hash + Display>(&mut self, what: &str, items: impl Iterator<Item = (T, String)>) {
        let mut seen = HashSet::new();
        for (value, at) in items {
            if seen.contains(&value) {
                self.add(Code::Twice, at, format!("{what} \"{value}\" stands more than once"));
            } else {
                seen.insert(value);
            }
        }
    }

    fn into_result(self) -> Result<(), Vec<Problem>> {
        if self.0.is_empty() { Ok(()) } else { Err(self.0) }
    }
}

/// References first, then the fingerprint. Fills in the handles behind target names.
/// `skipped` are sections of a version this reader doesn't know; nothing in them is looked for.
pub fn check(map: &mut ServerMap, skipped: &[&str], reader: &mut Reader, file: &[u8], host: &Host) -> Result<(), Vec<Problem>> {
    let mut found = Found::default();
    identity(map, &mut found, file, host);
    ids(map, &mut found);
    vars(map, &mut found);
    events(map, &mut found, skipped);
    places(map, &mut found);
    scripts(map, &mut found);
    matches::check(map, |code, at, text| found.add(code, at, text));
    capabilities(map, &mut found, skipped, reader, host);
    modes(map, &mut found, skipped, host);
    found.into_result()?;

    let mut found = Found::default();
    let seen = map.loose.iter().filter(|o| o.seen_by_zones).count() + usize::from(map.disc.is_some());
    let looking = map.places.zones.iter().filter(|z| z.discs).count();
    if seen * looking > limits::DISC_LOOKS {
        let text = format!("{looking} zones notice discs and there are {seen}: the two numbers multiplied may be {} at most", limits::DISC_LOOKS);
        found.add(Code::TooBig, "/places/zones", text);
    }
    let (moved, most) = (moved_by_motions(map), limits::MOVED_BY_MOTIONS);
    if moved > most {
        let text = format!(
            "too much hangs on the objects that move: with all motions running, {moved} objects would have to be moved in every frame, at most {most} are allowed"
        );
        found.add(Code::TooBig, "/motions", text);
    }
    let sum = fingerprint(map);
    let digits = hex(&sum);
    if sum != map.net_fingerprint {
        found.add(Code::WrongHash, "/map/net_fingerprint", format!("the ids and variables of this file give {digits}"));
    }
    if let Some(check) = &map.check {
        let want = name_hash(&format!("{digits}/{}", map.version));
        if check.symbol != want {
            let text = format!("must be the hash of \"<net_fingerprint>/<map.version>\", {want:016x}");
            found.add(Code::WrongHash, "/map/check/symbol", text);
        }
    }
    found.into_result()
}

fn identity(map: &ServerMap, found: &mut Found, file: &[u8], host: &Host) {
    let own = name_hash(&map.name);
    let quest = name_hash(&format!("{}_lowspec", map.name));
    if map.level != own {
        found.add(Code::WrongHash, "/map/level", format!("the hash of \"{}\" is {own:016x}", map.name));
    }
    if map.clients.len() == 2 && map.clients[0].platform == map.clients[1].platform {
        found.add(Code::Twice, "/map/clients/1/platform", "one row per platform");
    }
    for (i, client) in map.clients.iter().enumerate() {
        let (want, rule) = match client.platform {
            Platform::Pc => (map.level, "must equal map.level"),
            Platform::Quest => (quest, "must be the hash of the map's name with _lowspec"),
        };
        if client.level != want {
            found.add(Code::WrongHash, format!("/map/clients/{i}/level"), format!("{rule}, {want:016x}"));
        }
        for (id, hash) in &client.sublevels {
            let at = format!("/map/clients/{i}/sublevels/{}", clip(id));
            match map.levels.iter().position(|l| l.id == *id) {
                None => found.add(Code::BadRef, at, "no level with this id in ids.levels"),
                Some(0) if *hash != want => found.add(Code::WrongHash, at, format!("the map itself is {want:016x} here")),
                Some(_) => {}
            }
        }
    }
    let stock = host.stock.iter().find(|name| {
        let hashes = [name_hash(name), name_hash(&format!("{name}_lowspec"))];
        hashes.contains(&map.level) || hashes.contains(&own) || hashes.contains(&quest)
    });
    if let Some(stock) = stock {
        let sum: [u8; 32] = Sha256::digest(file).into();
        let mut allowed = host.allowed.iter().filter(|(name, _)| name == stock).map(|(_, sum)| sum).peekable();
        let why = if allowed.peek().is_some() { "allowed another file for it" } else { "hasn't switched this file on for it" };
        if !allowed.any(|a| *a == sum) {
            found.add(Code::StockLevel, "/map/name", format!("{stock} is a level of the game, and the host {why}"));
        }
    }
}

fn listed(level: &Level) -> &[Entry] {
    match &level.entries {
        Entries::Listed(entries) => entries,
        Entries::Use(_) => &[],
    }
}

fn ids(map: &mut ServerMap, found: &mut Found) {
    let at_level = |i: usize| format!("/ids/levels/{i}");
    found.unique("level id", map.levels.iter().enumerate().map(|(i, l)| (l.id.as_str(), at_level(i) + "/id")));
    found.unique("level", map.levels.iter().enumerate().map(|(i, l)| (hex(&l.level.to_be_bytes()), at_level(i) + "/level")));
    if map.levels[0].level != map.level {
        found.add(Code::WrongHash, "/ids/levels/0/level", "the first level must be the map itself, with the hash in map.level");
    }

    let mut taken = HashSet::new();
    let mut handles = 0;
    let mut take = |found: &mut Found, handle: u16, at: String| {
        if handle & PLACE == EVERYBODY {
            found.add(Code::BadValue, at, format!("handle {handle:04x} is reserved"));
        } else if !taken.insert(handle & PLACE) {
            found.add(Code::Twice, at, format!("handle {handle:04x} is in use already (the last three digits count)"));
        }
    };
    for (i, level) in map.levels.iter().enumerate() {
        let Entries::Use(name) = &level.entries else { continue };
        if name != PLAYERS_LEVEL {
            found.add(Code::BadRef, at_level(i) + "/use", format!("only \"{PLAYERS_LEVEL}\" can be used"));
        }
        handles += usize::from(PLAYERS_HANDLES);
        for handle in 0..PLAYERS_HANDLES {
            take(found, handle, at_level(i) + "/use");
        }
    }
    for (i, level) in map.levels.iter().enumerate() {
        handles += listed(level).iter().map(|e| e.handles.len()).sum::<usize>();
        if handles > limits::HANDLES {
            found.add(Code::TooBig, "/ids", format!("more than {} handles", limits::HANDLES));
            break;
        }
        for (e, entry) in listed(level).iter().enumerate() {
            for (h, handle) in entry.handles.iter().enumerate() {
                take(found, *handle, format!("/ids/levels/{i}/entries/{e}/handles/{h}"));
            }
        }
    }

    client_ids(map, found, &mut taken);
    others(map, found);

    let levels: HashMap<&str, &Level> = map.levels.iter().map(|l| (l.id.as_str(), l)).collect();
    for (name, target) in &mut map.targets {
        let at = format!("/ids/targets/{name}");
        if name == "global" {
            found.add(Code::Twice, &at, "global is always defined and can't be given again");
        }
        for (level, entry, instance) in &target.refs {
            let handle = levels.get(level.as_str()).and_then(|l| listed(l).get(*entry)?.handles.get(*instance));
            match handle {
                Some(handle) => target.handles.push(*handle),
                None => found.add(Code::BadRef, &at, format!("no object {level}/{entry}#{instance}")),
            }
        }
    }
    map.targets.insert("global".into(), Target { refs: Vec::new(), single: true, handles: vec![EVERYBODY] });
    if let Some(disc) = &map.disc {
        known_level(map, found, &disc.level, "/ids/disc/level");
    }
}

fn others(map: &ServerMap, found: &mut Found) {
    let entries = || map.levels.iter().enumerate().flat_map(|(l, level)| listed(level).iter().enumerate().map(move |(e, entry)| (l, e, entry)));
    let mut parents: HashMap<u64, Option<u64>> = HashMap::new();
    for (_, _, entry) in entries() {
        // the first of two objects with one name counts
        parents.entry(entry.name).or_insert(entry.start.parent);
    }
    for (i, other) in map.others.iter().enumerate() {
        let at = format!("/ids/others/{i}");
        known_level(map, found, &other.level, format!("{at}/level"));
        if parents.insert(other.name, other.start.parent).is_some() {
            found.add(Code::Twice, format!("{at}/name"), format!("{:016x} is listed already", other.name));
        }
    }
    let named = entries().map(|(l, e, entry)| (format!("/ids/levels/{l}/entries/{e}/parent"), entry.name, entry.start.parent));
    let named = named.chain(map.others.iter().enumerate().map(|(i, o)| (format!("/ids/others/{i}/parent"), o.name, o.start.parent)));
    let mut ends: HashSet<u64> = HashSet::new();
    for (at, name, parent) in named {
        let mut chain = vec![name];
        let mut next = parent;
        while let Some(above) = next.filter(|n| !ends.contains(n)) {
            let Some(parent) = parents.get(&above) else {
                found.add(Code::BadRef, &at, format!("{above:016x} is neither in entries nor in others"));
                break;
            };
            if chain.contains(&above) {
                found.add(Code::BadRef, &at, "the object hangs on itself");
                break;
            }
            chain.push(above);
            next = *parent;
        }
        ends.extend(chain);
    }
}

/// How many objects move in a frame when all motions run, one counted for each motion that moves it or something it hangs
/// on. No object may hang on itself.
fn moved_by_motions(map: &ServerMap) -> usize {
    let mut own: HashMap<u64, usize> = HashMap::new();
    for motion in &map.motions {
        *own.entry(motion.object.actor).or_default() += 1;
    }
    if own.is_empty() {
        return 0;
    }
    let mut parents: HashMap<u64, Option<u64>> = HashMap::new();
    let entries = map.levels.iter().flat_map(listed).map(|e| (e.name, e.start.parent));
    for (name, parent) in entries.chain(map.others.iter().map(|o| (o.name, o.start.parent))) {
        parents.entry(name).or_insert(parent);
    }
    let mut moved_by: HashMap<u64, usize> = HashMap::new();
    for name in parents.keys().chain(own.keys()) {
        let mut chain = Vec::new();
        let mut next = Some(*name);
        while let Some(object) = next.filter(|n| !moved_by.contains_key(n)) {
            chain.push(object);
            next = parents.get(&object).copied().flatten();
        }
        let mut motions = next.map_or(0, |above| moved_by[&above]);
        for object in chain.into_iter().rev() {
            motions += own.get(&object).copied().unwrap_or(0);
            moved_by.insert(object, motions);
        }
    }
    moved_by.values().sum()
}

/// An object keeps its number whatever a client calls it, so a client's own list takes the numbers
/// of the same level, and unused ones only for objects the other clients lack.
fn client_ids(map: &ServerMap, found: &mut Found, taken: &mut HashSet<u16>) {
    for (c, client) in map.clients.iter().enumerate() {
        let mut total = 0;
        for (id, entries) in &client.entries {
            let at = format!("/map/clients/{c}/entries/{}", clip(id));
            let Some(level) = map.levels.iter().find(|l| l.id == *id) else {
                found.add(Code::BadRef, at, "no level with this id in ids.levels");
                continue;
            };
            total += entries.iter().map(|e| e.handles.len()).sum::<usize>();
            if total > limits::HANDLES {
                found.add(Code::TooBig, at, format!("more than {} handles", limits::HANDLES));
                break;
            }
            let shared: HashSet<u16> = match &level.entries {
                Entries::Listed(entries) => entries.iter().flat_map(|e| &e.handles).copied().collect(),
                Entries::Use(_) => (0..PLAYERS_HANDLES).collect(),
            };
            let mut seen = HashSet::new();
            for (e, entry) in entries.iter().enumerate() {
                for (h, handle) in entry.handles.iter().enumerate() {
                    let at = format!("{at}/{e}/handles/{h}");
                    if handle & PLACE == EVERYBODY {
                        found.add(Code::BadValue, at, format!("handle {handle:04x} is reserved"));
                    } else if !seen.insert(handle & PLACE) || !(shared.contains(handle) || taken.insert(handle & PLACE)) {
                        found.add(Code::Twice, at, format!("handle {handle:04x} belongs to another object"));
                    }
                }
            }
        }
    }
}

fn known_level(map: &ServerMap, found: &mut Found, id: &str, at: impl Display) {
    if !map.levels.iter().any(|l| l.id == id) {
        found.add(Code::BadRef, at, format!("no level \"{id}\" in ids.levels"));
    }
}

fn vars(map: &mut ServerMap, found: &mut Found) {
    known_level(map, found, &map.vars_level_id, "/vars/level");
    map.vars_level = map.levels.iter().position(|l| l.id == map.vars_level_id).unwrap_or_default();
    let rows = map.streams.iter().enumerate().flat_map(|(s, rows)| rows.iter().enumerate().map(move |(i, row)| (s, i, row)));
    found.unique("variable", rows.map(|(s, i, row)| (hex(&row.key.to_be_bytes()), format!("/vars/streams/{s}/{i}/key"))));

    let ServerMap { streams, targets, levels, .. } = map;
    let rows = streams.iter_mut().enumerate().flat_map(|(s, rows)| rows.iter_mut().enumerate().map(move |(i, row)| (s, i, row)));
    for (s, i, row) in rows {
        let Some(of) = &mut row.of else { continue };
        let Ok(object) = find_object(targets, levels, &of.target).map_err(|why| {
            found.add(Code::BadRef, format!("/vars/streams/{s}/{i}/of/target"), why);
        }) else {
            continue;
        };
        of.handle = object.handle.unwrap_or_default();
        of.level = object.level;
        let want = object_var_key(levels[of.level].level, of.handle, of.component, of.var);
        if row.key != want {
            let text = format!("the variable {:016x} of \"{}\" has the key {want:016x}", of.var, of.target);
            found.add(Code::WrongHash, format!("/vars/streams/{s}/{i}/key"), text);
        }
    }
}

/// The handle of a target that must be one object.
fn single(targets: &BTreeMap<String, Target>, found: &mut Found, name: &str, at: impl Display) -> u16 {
    match targets.get(name) {
        Some(t) if t.single => return t.handles.first().copied().unwrap_or_default(),
        Some(_) => found.add(Code::BadRef, at, format!("the target \"{name}\" is a list, and this needs a single object")),
        None if name.starts_with("actor/") => {
            found.add(Code::BadRef, at, "only scripts, zones, goals and walls can name an object without a network id");
        }
        None => found.add(Code::BadRef, at, format!("no target \"{name}\" in ids.targets")),
    }
    0
}

/// The object behind a target's name or `actor/<hash>`.
fn find_object(targets: &BTreeMap<String, Target>, levels: &[Level], name: &str) -> Result<MapObject, String> {
    let place = |id: &str| levels.iter().position(|l| l.id == id);
    if let Some((actor, level)) = actor(name) {
        let level = level.map_or(Some(0), place).ok_or_else(|| format!("\"{name}\": no such level in ids.levels"))?;
        return Ok(MapObject { actor, level, handle: None });
    }
    let target = targets.get(name).ok_or_else(|| format!("no target \"{name}\" in ids.targets"))?;
    if !target.single {
        return Err(format!("the target \"{name}\" is a list, and this needs a single object"));
    }
    let handle = target.handles.first().copied();
    let Some((level, entry, _)) = target.refs.first() else {
        return Ok(MapObject { handle, ..MapObject::default() });
    };
    let level = place(level).unwrap_or_default();
    let actor = levels.get(level).and_then(|l| listed(l).get(*entry)).map_or(u64::MAX, |e| e.name);
    Ok(MapObject { actor, level, handle })
}

fn object(targets: &BTreeMap<String, Target>, levels: &[Level], found: &mut Found, name: &str, at: impl Display) -> MapObject {
    find_object(targets, levels, name).unwrap_or_else(|why| {
        found.add(Code::BadRef, at, why);
        MapObject::default()
    })
}

fn events(map: &mut ServerMap, found: &mut Found, skipped: &[&str]) {
    let ServerMap { events, targets, streams, places, .. } = map;
    let ids = events.send.iter().enumerate().map(|(i, e)| (e.id.as_str(), format!("/events/send/{i}/id")));
    let lists = events.lists.iter().enumerate().map(|(i, e)| (e.id.as_str(), format!("/events/lists/{i}/id")));
    found.unique("event", ids.chain(lists));

    for (i, e) in events.send.iter_mut().enumerate() {
        e.handle = single(targets, found, &e.target, format!("/events/send/{i}/target"));
    }
    for (i, e) in events.lists.iter_mut().enumerate() {
        e.handle = single(targets, found, &e.target, format!("/events/lists/{i}/target"));
    }
    let sent: HashSet<&str> = events.send.iter().map(|e| e.id.as_str()).collect();
    for (i, c) in events.client.iter_mut().enumerate() {
        c.handle = c.target.as_ref().map(|t| single(targets, found, t, format!("/events/client/{i}/target")));
        if let Then::Answer(ids) = &c.then {
            for (k, id) in ids.iter().enumerate().filter(|(_, id)| !sent.contains(id.as_str())) {
                found.add(Code::BadRef, format!("/events/client/{i}/answer/{k}"), format!("no event \"{id}\" in events.send"));
            }
        }
    }

    let writers: HashMap<u64, Writer> = streams.iter().flatten().map(|v| (v.key, v.writer)).collect();
    let for_mode = |found: &mut Found, key: u64, at: String| match writers.get(&key) {
        Some(Writer::Mode) => {}
        Some(_) => found.add(Code::BadRef, at, format!("the variable {key:016x} must have \"writer\": \"mode\"")),
        None => found.add(Code::BadRef, at, format!("no variable {key:016x} in vars.streams")),
    };
    let track_points: HashSet<u16> = places.track.iter().flat_map(|t| &t.points).map(|p| p.n).collect();
    let mut written = HashSet::new();
    for (i, reflex) in events.reflexes.iter_mut().enumerate() {
        for_mode(found, reflex.key, format!("/events/reflexes/{i}/key"));
        written.insert(reflex.key);
        match &mut reflex.on {
            ReflexOn::Event { target, handle, .. } => {
                *handle = target.as_ref().map(|t| single(targets, found, t, format!("/events/reflexes/{i}/on/target")));
            }
            ReflexOn::TrackPoint(n) => {
                if !track_points.contains(n) && !skipped.contains(&"places") {
                    let at = format!("/events/reflexes/{i}/on/track_point");
                    found.add(Code::BadRef, at, format!("no track point with \"n\": {n}"));
                }
            }
        }
    }
    for (i, b) in places.breakables.iter().enumerate() {
        let Some(key) = b.key else { continue };
        let at = format!("/places/breakables/{i}/key");
        if written.insert(key) {
            for_mode(found, key, at);
        } else {
            found.add(Code::Twice, at, format!("something else writes the variable {key:016x} already"));
        }
    }
    for (i, station) in places.stations.iter().enumerate() {
        for (k, key) in station.keys.iter().enumerate().filter(|(_, key)| !writers.contains_key(key)) {
            let at = format!("/places/stations/{i}/keys/{k}");
            found.add(Code::BadRef, at, format!("no variable {key:016x} in vars.streams"));
        }
    }
}

fn places(map: &mut ServerMap, found: &mut Found) {
    let ServerMap { places, loose, motions, targets, levels, .. } = map;
    for (i, zone) in places.zones.iter_mut().enumerate() {
        let at = format!("/places/zones/{i}/target");
        zone.object = zone.target.as_ref().map(|target| object(targets, levels, found, target, at));
    }
    for (i, goal) in places.goals.iter_mut().enumerate() {
        let at = format!("/places/goals/{i}/target");
        goal.object = goal.target.as_ref().map(|target| object(targets, levels, found, target, at));
        if let ScoredBy::These(names, discs) = &mut goal.scored_by {
            let named = names.iter().enumerate();
            discs.extend(named.map(|(k, name)| object(targets, levels, found, name, format!("/places/goals/{i}/scored_by/{k}"))));
        }
    }
    for (i, thing) in loose.iter_mut().enumerate() {
        let at = format!("/objects/loose/{i}/target");
        thing.actor = thing.target.as_ref().map(|target| object(targets, levels, found, target, at));
    }
    let mut of_object: BTreeMap<u64, usize> = BTreeMap::new();
    for (i, motion) in motions.iter_mut().enumerate() {
        motion.object = object(targets, levels, found, &motion.target, format!("/motions/{i}/target"));
        let count = of_object.entry(motion.object.actor).or_default();
        *count += 1;
        if *count == limits::MOTIONS_OF_AN_OBJECT + 1 {
            let text = format!("an object has at most {} motions", limits::MOTIONS_OF_AN_OBJECT);
            found.add(Code::TooBig, format!("/motions/{i}"), text);
        }
    }
    let parts = motions.iter().enumerate();
    let parts = parts.map(|(i, m)| (format!("{:016x}/{:016x}", m.object.actor, m.part), format!("/motions/{i}/part")));
    found.unique("motion of an object", parts);

    let map = &*map;
    let places = &map.places;
    let mut names = |part: &str, ids: Vec<&str>, reserved: &str| {
        for (i, _) in ids.iter().enumerate().filter(|(_, id)| **id == reserved) {
            found.add(Code::Twice, format!("{part}/{i}/id"), format!("\"{reserved}\" is reserved"));
        }
        found.unique("id", ids.into_iter().enumerate().map(|(i, id)| (id, format!("{part}/{i}/id"))));
    };
    names("/places/zones", places.zones.iter().map(|z| z.id.as_str()).collect(), "any");
    names("/places/goals", places.goals.iter().map(|g| g.id.as_str()).collect(), "any");
    names("/places/breakables", places.breakables.iter().map(|b| b.id.as_str()).collect(), "any");
    names("/objects/loose", map.loose.iter().map(|o| o.id.as_str()).collect(), "disc");

    let spawns = places.disc_spawns.iter().enumerate();
    found.unique("disc spawn", spawns.map(|(i, s)| (s.value, format!("/places/disc_spawns/{i}/value"))));
    let points = places.track.iter().flat_map(|t| &t.points).enumerate();
    found.unique("track point", points.map(|(i, p)| (p.n, format!("/places/track/points/{i}/n"))));

    for (i, b) in places.breakables.iter().enumerate() {
        single(&map.targets, found, &b.target, format!("/places/breakables/{i}/target"));
        if let Some(level) = &b.level {
            known_level(map, found, level, format!("/places/breakables/{i}/level"));
        }
    }
    for (i, s) in places.stations.iter().enumerate() {
        single(&map.targets, found, &s.target, format!("/places/stations/{i}/target"));
    }

    for (i, o) in map.loose.iter().enumerate() {
        known_level(map, found, &o.object.level, format!("/objects/loose/{i}/level"));
    }
    let targets = map.loose.iter().enumerate().filter_map(|(i, o)| Some((o.target.as_deref()?, format!("/objects/loose/{i}/target"))));
    found.unique("target of a loose object", targets);
    let disc = map.disc.iter().map(|d| (format!("{}/{}", d.level, d.entry), "/ids/disc".to_owned()));
    let loose = map.loose.iter().enumerate();
    let loose = loose.map(|(i, o)| (format!("{}/{}", o.object.level, o.object.entry), format!("/objects/loose/{i}/entry")));
    found.unique("moving object", disc.chain(loose));
    let touched = |o: &ObjectRef, at: String| Some((format!("{}/{}", o.level, o.touch_entry?), format!("{at}/touch_entry")));
    let disc = map.disc.iter().filter_map(|d| touched(d, "/ids/disc".into()));
    let loose = map.loose.iter().enumerate().filter_map(|(i, o)| touched(&o.object, format!("/objects/loose/{i}")));
    found.unique("touchable object", disc.chain(loose));
}

fn scripts(map: &mut ServerMap, found: &mut Found) {
    let ServerMap { scripts, targets, levels, .. } = map;
    let ids = scripts.programs.iter().map(|p| p.id.as_str()).enumerate();
    found.unique("program", ids.clone().map(|(i, id)| (id, format!("/scripts/programs/{i}/id"))));
    let programs: HashMap<&str, usize> = ids.map(|(i, id)| (id, i)).collect();
    let mut running = HashSet::new();
    for (i, run) in scripts.run.iter_mut().enumerate() {
        run.object = object(targets, levels, found, &run.target, format!("/scripts/run/{i}/target"));
        match programs.get(run.program_id.as_str()) {
            Some(program) => run.program = *program,
            None => {
                let text = format!("no program \"{}\" in scripts.programs", run.program_id);
                found.add(Code::BadRef, format!("/scripts/run/{i}/program"), text);
                continue;
            }
        }
        if let Some(from) = scripts.programs[run.program].from {
            running.insert((from.script, run.object));
        }
    }
    for (i, row) in scripts.missing.iter().enumerate() {
        for (t, target) in row.targets.iter().enumerate() {
            let at = format!("/scripts/missing/{i}/targets/{t}");
            let object = object(targets, levels, found, target, &at);
            if running.contains(&(row.script, object)) {
                found.add(Code::Twice, at, format!("the script {:016x} runs on this object, so it isn't missing", row.script));
            }
        }
    }
    for (i, run) in map.scripts.run.iter().enumerate() {
        let from = map.scripts.programs.get(run.program).and_then(|p| p.from);
        if from.is_some_and(|from| RULES_SCRIPTS.contains(&from.script)) {
            no_second_rules(map, found, i, run);
        }
    }
}

/// F 10.1, "Nobody counts twice".
fn no_second_rules(map: &ServerMap, found: &mut Found, row: usize, run: &Run) {
    for mode in &map.modes {
        // a flow this reader doesn't know was read as its `instead`, which runs without scripts
        if matches!(mode.flow, Flow::Scripts | Flow::Relay) || mode.instead == Some(mode.flow) {
            continue;
        }
        if let Some(gametype) = run.gametype_in(mode) {
            let (flow, gametype) = (mode.flow.name(), clip(gametype));
            let text = format!(
                "these are the game's own rules, and in {gametype} the server's {flow} rules count already; use \"flow\": \"scripts\""
            );
            found.add(Code::Twice, format!("/scripts/run/{row}/program"), text);
        }
    }
}

/// F section 3.
fn capabilities(map: &ServerMap, found: &mut Found, skipped: &[&str], reader: &mut Reader, host: &Host) {
    let requires = map.requires.iter().enumerate().map(|(i, c)| (c, format!("/requires/{i}")));
    let uses = map.uses.iter().enumerate().map(|(i, c)| (c, format!("/uses/{i}")));
    let listed: Vec<_> = requires.chain(uses).collect();
    found.unique("capability", listed.iter().cloned());
    let has = |c: Capability| map.sections.iter().any(|s| s == c.name());
    for (text, at) in &listed {
        match Capability::parse(text) {
            None => reader.warn(at, format!("this reader doesn't know \"{}\" and goes on without it", clip(text))),
            Some(c) if !has(c) => {
                found.add(Code::BadRef, at, format!("\"{text}\" is listed, but the file has no such section"));
            }
            Some(_) => {}
        }
    }
    for c in Capability::ALL.into_iter().filter(|c| has(*c) && !host.have.contains(c) && !skipped.contains(&c.name())) {
        reader.warn(format!("/{}", c.name()), format!("this server lacks {}/1 and goes on without this section", c.name()));
    }
}

fn modes(map: &mut ServerMap, found: &mut Found, skipped: &[&str], host: &Host) {
    let gametypes = map.modes.iter().enumerate();
    let gametypes = gametypes.flat_map(|(i, m)| m.gametypes.iter().map(move |g| (g, i)));
    let mut seen = HashSet::new();
    for (gametype, i) in gametypes {
        if !seen.insert(gametype) {
            let text = format!("gametype \"{}\" stands more than once", clip(gametype));
            found.add(Code::Twice, format!("/modes/{i}/gametypes"), text);
        }
    }
    for (i, refused) in map.not_for.iter().enumerate() {
        for gametype in refused.gametypes.iter().filter(|g| seen.contains(g)) {
            let text = format!("gametype \"{}\" stands in modes too", clip(gametype));
            found.add(Code::Twice, format!("/not_for/{i}/gametypes"), text);
        }
    }
    let keys: HashSet<u64> = map.streams.iter().flatten().map(|v| v.key).collect();
    for (i, mode) in map.modes.iter().enumerate() {
        let mut started = HashSet::new();
        for (s, (key, _)) in mode.start.iter().enumerate() {
            let at = || format!("/modes/{i}/start/{s}/key");
            if !keys.contains(key) {
                found.add(Code::BadRef, at(), format!("no variable {key:016x} in vars.streams"));
            } else if !started.insert(key) {
                found.add(Code::Twice, at(), format!("the variable {key:016x} stands twice"));
            }
        }
        for (field, flow) in [("flow", Some(mode.flow)), ("instead", mode.instead)] {
            let Some(flow) = flow else { continue };
            let at = format!("/modes/{i}/{field}");
            let word = flow.name();
            for (name, count) in flow_targets(flow) {
                match map.targets.get(*name) {
                    Some(t) if t.single || *count == Count::Any => {}
                    Some(_) => found.add(Code::BadRef, &at, format!("{word} needs a single target \"{name}\", not a list")),
                    None if *count != Count::One => {}
                    None => found.add(Code::BadRef, &at, format!("{word} needs the target \"{name}\" in ids.targets")),
                }
            }
            if matches!(flow, Flow::Arena | Flow::ArenaPrivate) && map.disc.is_none() {
                found.add(Code::BadRef, &at, format!("{word} needs ids.disc"));
            }
        }
        if mode.needs_scripts() {
            let field = if mode.flow == Flow::Scripts { "flow" } else { "takes" };
            if map.scripts.run.is_empty() && !skipped.contains(&"scripts") {
                let text = "needs a script in scripts.run, and the file has none";
                found.add(Code::BadRef, format!("/modes/{i}/{field}"), text);
            }
            if mode.instead.is_none() && !map.requires.iter().any(|c| c == "scripts/1") {
                let text = "without \"instead\", scripts/1 must be in requires: a server without it can't run this mode";
                found.add(Code::BadRef, format!("/modes/{i}/{field}"), text);
            }
        }
        let no_places = !skipped.contains(&"places");
        for (p, part) in mode.parts.iter().enumerate() {
            let missing = match part {
                Part::Disc if map.disc.is_none() => "disc needs ids.disc",
                Part::Goals if map.places.goals.is_empty() && no_places => "goals needs places.goals",
                Part::Breakables if map.places.breakables.is_empty() && no_places => "breakables needs places.breakables",
                Part::LooseObjects if map.loose.is_empty() && !skipped.contains(&"objects") => "loose_objects needs objects",
                _ => continue,
            };
            found.add(Code::BadRef, format!("/modes/{i}/parts/{p}"), missing);
        }
    }
    let scripts =
        map.sections.iter().any(|s| s == "scripts") && !skipped.contains(&"scripts") && host.have.contains(&Capability::Scripts);
    for mode in &mut map.modes {
        // a flow this reader doesn't know was read as its `instead`, which runs without scripts
        mode.scripts = scripts && mode.flow != Flow::Relay && mode.instead != Some(mode.flow);
    }
}

/// F section 4.
pub fn fingerprint(map: &ServerMap) -> [u8; 32] {
    let mut text = String::from("echo-net 1\n");
    // writing to a String can't fail
    for level in &map.levels {
        let _ = writeln!(text, "level {:016x}", level.level);
        if let Entries::Use(name) = &level.entries {
            let _ = writeln!(text, "use {name}");
        }
        for entry in listed(level) {
            for handle in &entry.handles {
                let _ = writeln!(text, "id {:016x} {handle:04x}", entry.name);
            }
        }
    }
    for (s, stream) in map.streams.iter().enumerate() {
        for var in stream {
            let _ = writeln!(text, "var {s} {:016x} {}", var.key, var.ty.name());
        }
    }
    for client in map.clients.iter().filter(|c| !c.entries.is_empty()) {
        let _ = writeln!(text, "client {}", if client.platform == Platform::Quest { "quest" } else { "pc" });
        let own = map.levels.iter().enumerate().filter_map(|(i, l)| Some((i, client.entries.get(&l.id)?)));
        for (i, entries) in own {
            let _ = writeln!(text, "level {:016x}", map.level_hash(ClientRow(client), i).unwrap_or_default());
            for entry in entries {
                for handle in &entry.handles {
                    let _ = writeln!(text, "id {:016x} {handle:04x}", entry.name);
                }
            }
        }
    }
    Sha256::digest(text).into()
}

/// The `clients` row a player belongs to.
#[derive(Clone, Copy, Debug)]
pub struct ClientRow<'a>(&'a Client);

impl ClientRow<'_> {
    pub fn platform(&self) -> Platform {
        self.0.platform
    }
}

impl ServerMap {
    /// The row for a client's id request. `None` if the asked level fits no row: such a
    /// request, for the players' level say, decides nothing (F section 4, step 1).
    pub fn client(&self, asked_level: u64) -> Option<ClientRow<'_>> {
        self.clients.iter().find(|c| c.level == asked_level || c.sublevels.values().any(|h| *h == asked_level)).map(ClientRow)
    }

    /// This client's hash for a level of `levels`.
    pub fn level_hash(&self, row: ClientRow<'_>, level: usize) -> Option<u64> {
        let hash = self.levels.get(level)?.level;
        let own = row.0.sublevels.get(&self.levels[level].id).copied();
        Some(own.unwrap_or(if level == 0 { row.0.level } else { hash }))
    }

    /// The key this client uses for a variable. Hashes a text: work the keys out once, not in a frame.
    pub fn var_key(&self, row: ClientRow<'_>, var: &Var) -> u64 {
        let own = var.of.as_ref().and_then(|of| Some(object_var_key(self.level_hash(row, of.level)?, of.handle, of.component, of.var)));
        own.unwrap_or(var.key)
    }

    /// The answer to an id request, as on the wire. `None` if the file has no list for this
    /// level: it isn't one of the map's, or the server's own list is to be used.
    pub fn ids_reply(&self, row: ClientRow<'_>, asked_level: u64) -> Option<Vec<u8>> {
        let level = (0..self.levels.len()).find(|i| self.level_hash(row, *i) == Some(asked_level))?;
        let entries = match (row.0.entries.get(&self.levels[level].id), &self.levels[level].entries) {
            (Some(own), _) => own,
            (None, Entries::Listed(entries)) => entries,
            (None, Entries::Use(_)) => return None,
        };
        let mut wire = asked_level.to_le_bytes().to_vec();
        for entry in entries {
            for _ in &entry.handles {
                wire.extend(entry.name.to_le_bytes());
            }
        }
        wire.extend(entries.iter().flat_map(|e| &e.handles).flat_map(|h| h.to_le_bytes()));
        Some(wire)
    }

    /// How the object message names the disc for this client: object id and entry.
    pub fn disc_id(&self, row: ClientRow<'_>) -> Option<(u32, u8)> {
        let disc = self.disc.as_ref()?;
        let level = self.levels.iter().position(|l| l.id == disc.level)?;
        // the message has room for the low half only
        Some((self.level_hash(row, level)? as u32, disc.entry))
    }

    /// The object behind a target's name or `actor/<hash>`.
    pub fn object(&self, name: &str) -> Result<MapObject, String> {
        find_object(&self.targets, &self.levels, name)
    }

    /// The handles behind a target's name. Empty if there is no such target.
    pub fn target(&self, name: &str) -> &[u16] {
        self.targets.get(name).map_or(&[], |t| &t.handles)
    }

    pub fn target_names(&self) -> impl Iterator<Item = &str> {
        self.targets.keys().map(String::as_str)
    }

    /// `None` if the file has none or the host can't use it.
    pub fn collision(&self) -> Option<&Collision> {
        self.collision.as_ref()
    }

    /// Frees the triangles of `collision` when the host has built walls of his own from them. The bodies and their objects
    /// stay.
    pub fn forget_triangles(&mut self) {
        for body in self.collision.iter_mut().flat_map(|c| &mut c.bodies) {
            (body.vertices, body.triangles) = (Vec::new(), Vec::new());
        }
    }
}
