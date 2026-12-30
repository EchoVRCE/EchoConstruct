//! The section `match` (F 10.9): what a server may know of a match that the map's scripts run. Nothing in it is needed to
//! play the map.

use crate::map::{ServerMap, Var, VarType};
use crate::read::*;
use crate::{Code, limits};
use serde_json::Value;

/// All of it has to hold.
pub type When = Vec<Test>;

#[derive(Clone, Debug)]
pub struct Test {
    pub key: u64,
    /// The bits of a value that count, by the variable's type.
    pub mask: u64,
    pub against: Against,
}

#[derive(Clone, Debug)]
pub enum Against {
    Is(Vec<u64>),
    IsNot(Vec<u64>),
    /// Another variable of the same type.
    Unlike(u64),
}

/// The variables or events of each team.
#[derive(Clone, Copy, Debug, Default)]
pub struct Teams {
    pub blue: u64,
    pub orange: u64,
}

#[derive(Clone, Debug, Default)]
pub struct Lock {
    /// `disc`, or the `id` of a loose object.
    pub object: String,
    pub when: When,
    /// Held this just before `when`, the object stays free until the scripts put it somewhere or it is in a goal.
    pub loose_after: Option<When>,
}

#[derive(Clone, Debug, Default)]
pub struct Match {
    /// None: every mode.
    pub gametypes: Option<Vec<String>>,
    pub waits: Option<When>,
    pub plays: Option<When>,
    pub over: Option<When>,
    pub state: Option<u64>,
    pub clock: Option<u64>,
    /// With it the server follows the match as one with points.
    pub score: Option<Teams>,
    pub rounds: Option<Teams>,
    pub rounds_played: Option<u64>,
    pub own_goals: Option<When>,
    /// When the values of the RULES screen are told to the scripts again.
    pub rules_screen: Option<When>,
    /// Events for the scripts: a goal for this team.
    pub goal_for: Option<Teams>,
    /// Events of the scripts.
    pub won_by: Option<Teams>,
    pub over_event: Option<u64>,
    pub restart_event: Option<u64>,
    pub locks: Vec<Lock>,
}

impl Match {
    pub fn is_for(&self, gametype: &str) -> bool {
        self.gametypes.as_ref().is_none_or(|own| own.iter().any(|g| g == gametype))
    }

    /// Variables that only a script with the match's rules writes, and events that only one sends.
    pub(crate) fn of_rules(&self) -> (impl Iterator<Item = u64>, impl Iterator<Item = u64>) {
        let states = [&self.waits, &self.plays, &self.over].into_iter().flatten().flatten().map(|test| test.key);
        let won = self.won_by.map(|t| [t.blue, t.orange]);
        (states.chain(self.shown().map(|(_, key)| key)), won.into_iter().flatten().chain(self.over_event).chain(self.restart_event))
    }

    fn conditions(&self) -> impl Iterator<Item = (String, &When)> {
        let named = [
            ("waits", &self.waits),
            ("plays", &self.plays),
            ("over", &self.over),
            ("own_goals", &self.own_goals),
            ("rules_screen", &self.rules_screen),
        ];
        let locks = self.locks.iter().enumerate().flat_map(|(i, lock)| {
            let loose = lock.loose_after.as_ref().map(|w| (format!("locks/{i}/loose_after"), w));
            std::iter::once((format!("locks/{i}/when"), &lock.when)).chain(loose)
        });
        named.into_iter().filter_map(|(name, when)| Some((name.to_owned(), when.as_ref()?))).chain(locks)
    }

    fn conditions_mut(&mut self) -> impl Iterator<Item = &mut When> {
        let named = [&mut self.waits, &mut self.plays, &mut self.over, &mut self.own_goals, &mut self.rules_screen];
        let locks = self.locks.iter_mut().flat_map(|l| std::iter::once(&mut l.when).chain(&mut l.loose_after));
        named.into_iter().flatten().chain(locks)
    }

    /// The variables it only copies.
    fn shown(&self) -> impl Iterator<Item = (&'static str, u64)> {
        let teams = [("score", self.score), ("rounds", self.rounds)];
        let teams = teams.into_iter().filter_map(|(name, t)| Some((name, t?))).flat_map(|(name, t)| [(name, t.blue), (name, t.orange)]);
        let single = [("state", self.state), ("clock", self.clock), ("rounds_played", self.rounds_played)];
        single.into_iter().filter_map(|(name, key)| Some((name, key?))).chain(teams)
    }
}

const FIELDS: &[&str] =
    &["gametypes", "waits", "plays", "over", "state", "clock", "score", "rounds", "rounds_played", "own_goals", "rules_screen", "events", "locks"];

pub(crate) fn read(r: &mut Reader, v: &Value, at: &At) -> Match {
    let o = r.object(v, at, FIELDS);
    let mut m = Match {
        gametypes: r.optional(&o, "gametypes", list(1, 16, text_up_to(63))),
        waits: r.optional(&o, "waits", when),
        plays: r.optional(&o, "plays", when),
        over: r.optional(&o, "over", when),
        state: r.optional(&o, "state", hash),
        clock: r.optional(&o, "clock", hash),
        score: r.optional(&o, "score", teams),
        rounds: r.optional(&o, "rounds", teams),
        rounds_played: r.optional(&o, "rounds_played", hash),
        own_goals: r.optional(&o, "own_goals", when),
        rules_screen: r.optional(&o, "rules_screen", when),
        locks: r.optional(&o, "locks", list(0, limits::LOCKS, lock)).unwrap_or_default(),
        ..Match::default()
    };
    r.optional(&o, "events", |r, v, at| {
        let o = r.object(v, at, &["goal_for", "won_by", "over", "restart"]);
        m.goal_for = r.optional(&o, "goal_for", teams);
        m.won_by = r.optional(&o, "won_by", teams);
        m.over_event = r.optional(&o, "over", hash);
        m.restart_event = r.optional(&o, "restart", hash);
    });
    m
}

fn teams(r: &mut Reader, v: &Value, at: &At) -> Teams {
    let o = r.object(v, at, &["blue", "orange"]);
    Teams { blue: r.required(&o, "blue", hash), orange: r.required(&o, "orange", hash) }
}

fn lock(r: &mut Reader, v: &Value, at: &At) -> Lock {
    let o = r.object(v, at, &["object", "when", "loose_after"]);
    Lock { object: r.required(&o, "object", name), when: r.required(&o, "when", when), loose_after: r.optional(&o, "loose_after", when) }
}

fn when(r: &mut Reader, v: &Value, at: &At) -> When {
    list(1, limits::TESTS, test)(r, v, at).into_iter().flatten().collect()
}

fn test(r: &mut Reader, v: &Value, at: &At) -> Option<Test> {
    let o = r.object(v, at, &["key", "is", "is_not", "unlike"]);
    let key = r.required(&o, "key", hash);
    let is = r.optional(&o, "is", list(1, limits::TEST_VALUES, plain)).map(Against::Is);
    let is_not = r.optional(&o, "is_not", list(1, limits::TEST_VALUES, plain)).map(Against::IsNot);
    let unlike = r.optional(&o, "unlike", hash).map(Against::Unlike);
    let mut given = [is, is_not, unlike].into_iter().flatten();
    let (Some(against), None) = (given.next(), given.next()) else {
        r.bad(at, "needs exactly one of \"is\", \"is_not\" and \"unlike\"");
        return None;
    };
    Some(Test { key, mask: 0, against })
}

/// `true`, a whole number, or 16 hex digits.
fn plain(r: &mut Reader, v: &Value, at: &At) -> u64 {
    match v {
        Value::Bool(b) => u64::from(*b),
        Value::Number(_) => u64::from(whole(i64::from(i32::MIN), i64::from(i32::MAX))(r, v, at) as i32 as u32),
        _ => hash(r, v, at),
    }
}

fn mask(ty: VarType) -> u64 {
    match ty {
        VarType::Bool => 0xff,
        VarType::Int | VarType::Real => 0xffff_ffff,
        VarType::Hash | VarType::Raw => u64::MAX,
    }
}

/// Every variable and object exists; gives each test the bits that count. `found`: what, where, and what is wrong.
pub(crate) fn check(map: &mut ServerMap, mut found: impl FnMut(Code, String, String)) {
    let ServerMap { matches, streams, loose, disc, modes, .. } = map;
    let var = |key: u64| -> Option<&Var> { streams.iter().flatten().find(|v| v.key == key) };
    let mut taken: Vec<&str> = Vec::new();
    for (i, m) in matches.iter().enumerate() {
        let at = |field: &str| format!("/match/{i}/{field}");
        for mode in modes.iter().flat_map(|mode| &mode.gametypes).filter(|g| m.is_for(g)) {
            if taken.contains(&mode.as_str()) {
                found(Code::Twice, at("gametypes"), format!("\"{}\" has a row already", clip(mode)));
            }
            taken.push(mode);
        }
        for (field, key) in m.shown().filter(|(_, key)| var(*key).is_none()) {
            found(Code::BadRef, at(field), format!("no variable {key:016x} in vars.streams"));
        }
        for (field, when) in m.conditions() {
            for test in when {
                let Some(own) = var(test.key) else {
                    found(Code::BadRef, at(&field), format!("no variable {:016x} in vars.streams", test.key));
                    continue;
                };
                match &test.against {
                    Against::Unlike(other) if var(*other).is_none_or(|o| o.ty != own.ty) => {
                        found(Code::BadRef, at(&field), format!("no variable {other:016x} of the same type in vars.streams"));
                    }
                    Against::Is(values) | Against::IsNot(values) if values.iter().any(|v| v & !mask(own.ty) != 0) => {
                        found(Code::BadValue, at(&field), format!("a value doesn't fit the type of the variable {:016x}", test.key));
                    }
                    _ => {}
                }
            }
        }
        for (k, lock) in m.locks.iter().enumerate() {
            let there = if lock.object == "disc" { disc.is_some() } else { loose.iter().any(|o| o.id == lock.object) };
            if !there {
                found(Code::BadRef, at(&format!("locks/{k}/object")), format!("no disc or loose object \"{}\"", clip(&lock.object)));
            }
            if m.locks[..k].iter().any(|before| before.object == lock.object) {
                found(Code::Twice, at(&format!("locks/{k}/object")), format!("\"{}\" has a lock already", clip(&lock.object)));
            }
        }
    }
    for test in matches.iter_mut().flat_map(Match::conditions_mut).flatten() {
        test.mask = var(test.key).map_or(u64::MAX, |v| mask(v.ty));
    }
}
