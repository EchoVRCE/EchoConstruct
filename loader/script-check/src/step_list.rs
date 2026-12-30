//! The list of the game's steps and expressions a map may use: data/client_steps.tsv, whose head says what its columns hold.

use std::collections::BTreeMap;

pub const INT: u8 = 0;
pub const REAL: u8 = 1;
pub const SYMBOL: u8 = 2;
pub const SOUND_SYMBOL: u8 = 3;
pub const FLAG: u8 = 4;
pub const TEXT_POINTER: u8 = 5;
pub const TEXT: u8 = 6;
pub const OBJECT: u8 = 7;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Class {
    Free,
    Checked,
    Game,
    Refused,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Limit {
    /// Lowest and highest, for whole numbers and reals.
    Range(f64, f64),
    /// One of these; at most two of them when they aren't neighbours, for the host's guard.
    OneOf(Vec<f64>),
    /// -1 or a player's number.
    User,
    /// A place in a list that is as long as this expression, by its type hash, answers.
    Below(u64),
    /// Where a list takes a new entry: 0 to the length of the list the step's `actor` and `component` name.
    Place,
    Finite,
    /// A vector with a length.
    NonZero,
    TextBytes(usize),
    /// Opens in the player's browser: see `is_link`.
    Link,
    /// A map doesn't set it.
    Unset,
}

#[derive(Clone, Debug)]
pub struct Port {
    pub name: String,
    pub hash: u64,
    pub kind: u8,
    pub size: u8,
    pub must: bool,
    /// Bit 0 PC, bit 1 Quest.
    pub platforms: u8,
    pub limits: Vec<Limit>,
}

#[derive(Clone, Debug)]
pub struct Row {
    pub name: String,
    pub class: Class,
    pub platforms: u8,
    pub inputs: Vec<Port>,
    pub outputs: Vec<Port>,
    /// Makes or searches something: the host counts it for each frame.
    pub counted: bool,
    /// Reaches other scripts.
    pub scope: bool,
    /// How often it may run in a frame and at all; 0: no limit.
    pub per_frame: u32,
    pub per_script: u32,
}

#[derive(Default)]
pub struct StepList {
    steps: BTreeMap<u64, Row>,
    expressions: BTreeMap<u64, Row>,
    /// The kinds the game's own scripts hold for a function's parameter, both by their name's hash.
    calls: BTreeMap<(u64, u64), Vec<usize>>,
    /// The kinds of the parameters of the functions the game's own scripts have.
    offers: BTreeMap<(u64, u64), Vec<usize>>,
}

/// The game's name hash: CRC-64, letters folded, bytes from 0x80 on with their sign.
pub fn name_hash(name: &str) -> u64 {
    name.bytes().fold(u64::MAX, |hash, byte| {
        let byte = byte.to_ascii_lowercase() as i8 as i64 as u64;
        let top = hash >> 56;
        let folded = (0..8).rev().fold(0, |sum: u64, bit| {
            (if top >> bit & 1 == 1 { sum ^ 0x95AC_9329_AC4B_C9B5 } else { sum }) << 1
        });
        byte ^ folded ^ (hash << 8)
    })
}

impl StepList {
    pub fn step(&self, hash: u64) -> Option<&Row> {
        self.steps.get(&hash)
    }

    pub fn expression(&self, hash: u64) -> Option<&Row> {
        self.expressions.get(&hash)
    }

    pub fn parse(text: &str) -> Result<StepList, String> {
        let mut list = StepList::default();
        for (number, line) in text.lines().enumerate() {
            let line = line.trim_end_matches('\r');
            if line.is_empty() || line.starts_with('#') || line.starts_with("hash\t") {
                continue;
            }
            list.add(line).map_err(|why| format!("line {}: {why}", number + 1))?;
        }
        list.find_counts()?;
        Ok(list)
    }

    /// Adds data/client_calls.tsv: function, parameter, kind, use, and columns only a reader needs.
    pub fn with_calls(mut self, text: &str) -> Result<StepList, String> {
        for (number, line) in text.lines().enumerate().filter(|(_, l)| !l.is_empty() && !l.starts_with('#')) {
            let mut columns = line.split('\t');
            let mut next = || columns.next().unwrap_or_default();
            let (function, parameter, kind) = (hex(next()), hex(next()), next().parse().ok().filter(|k| *k < 12));
            let (Some(function), Some(parameter), Some(kind)) = (function, parameter, kind) else {
                return Err(format!("line {}: {line}", number + 1));
            };
            let rows = if next() == "offer" { &mut self.offers } else { &mut self.calls };
            rows.entry((function, parameter)).or_default().push(kind);
        }
        Ok(self)
    }

    /// What the game's scripts hold when they call a function of this name; empty when none does.
    pub fn kinds_in_calls(&self, function: u64, parameter: u64) -> &[usize] {
        self.calls.get(&(function, parameter)).map_or(&[], Vec::as_slice)
    }

    /// What the game's function of this name takes; what its callers hold when no script of the game has it.
    pub fn kinds_offered(&self, function: u64, parameter: u64) -> &[usize] {
        self.offers.get(&(function, parameter)).map_or_else(|| self.kinds_in_calls(function, parameter), Vec::as_slice)
    }

    /// `below:` names an expression that may stand anywhere in the list; its row knows the type's hash.
    fn find_counts(&mut self) -> Result<(), String> {
        let counts: BTreeMap<u64, u64> = self.expressions.iter().map(|(hash, row)| (name_hash(&row.name), *hash)).collect();
        let rows = self.steps.values_mut().chain(self.expressions.values_mut());
        for limit in rows.flat_map(|r| &mut r.inputs).flat_map(|i| &mut i.limits) {
            if let Limit::Below(name) = limit {
                *name = *counts.get(name).ok_or("below: names no expression of the list")?;
            }
        }
        Ok(())
    }

    fn add(&mut self, line: &str) -> Result<(), String> {
        let columns: Vec<&str> = line.split('\t').collect();
        let [hash, name, kind, class, pc, quest, inputs, outputs, limits, _reason] = columns[..] else {
            return Err(format!("{} columns instead of 10", columns.len()));
        };
        let hash = hex(hash).ok_or_else(|| format!("the hash {hash}"))?;
        let class = match class {
            "free" => Class::Free,
            "checked" => Class::Checked,
            "game" => Class::Game,
            "refused" => Class::Refused,
            _ => return Err(format!("the class {class}")),
        };
        let mut row = Row {
            name: name.to_string(),
            class,
            // `?`: the type has no inputs to find on the PC, but the PC's own scripts use such ones; the host asks the game.
            platforms: u8::from(pc != "no") | u8::from(quest == "yes") << 1,
            inputs: ports(inputs)?,
            outputs: ports(outputs)?,
            counted: false,
            scope: false,
            per_frame: 0,
            per_script: 0,
        };
        for limit in limits.split_whitespace() {
            row.limit(limit).map_err(|why| format!("{name}, {limit}: {why}"))?;
        }
        let place = match kind {
            "step" => &mut self.steps,
            "expression" => &mut self.expressions,
            _ => return Err(format!("the use {kind}")),
        };
        if place.insert(hash, row).is_some() {
            return Err(format!("{name} stands there twice"));
        }
        Ok(())
    }
}

impl Row {
    fn limit(&mut self, text: &str) -> Result<(), String> {
        let (name, value) = text.split_once('=').ok_or("no =")?;
        if name == "step" {
            let number = |s: &str| s.parse().map_err(|_| format!("the number {s}"));
            match value.split_once(':') {
                Some(("frame", n)) => self.per_frame = number(n)?,
                Some(("script", n)) => self.per_script = number(n)?,
                Some(("count", _)) => self.counted = true,
                None if value == "scope" => self.scope = true,
                _ => return Err("unknown".into()),
            }
            return Ok(());
        }
        let hash = port_hash(name);
        let port = self.inputs.iter_mut().find(|p| p.hash == hash).ok_or("no such input")?;
        let number = |s: &str| s.parse::<f64>().map_err(|_| format!("the number {s}"));
        let limit = if let Some(count) = value.strip_prefix("below:") {
            Limit::Below(name_hash(count))
        } else if let Some((low, high)) = value.split_once("..") {
            Limit::Range(number(low)?, number(high)?)
        } else if let Some(bytes) = value.strip_prefix("text:") {
            Limit::TextBytes(bytes.parse().map_err(|_| "the length")?)
        } else {
            match value {
                "user" => Limit::User,
                "finite" => Limit::Finite,
                "nonzero" => Limit::NonZero,
                "unset" => Limit::Unset,
                "https" => Limit::Link,
                "place" => Limit::Place,
                // An object can't be made up (rules 13 and 14), and a name is only ever looked up.
                "actor" => return Ok(()),
                _ if value.starts_with("ref:") => return Ok(()),
                _ => one_of(value.split('|').map(number).collect::<Result<_, _>>()?)?,
            }
        };
        port.limits.push(limit);
        Ok(())
    }
}

/// `https://`, a host name, and only characters a web address may hold (RFC 3986, no single quote). The host has the same
/// rule in script-host/link.cpp.
pub fn is_link(text: &[u8]) -> bool {
    let Some(rest) = text.strip_prefix(b"https://").filter(|_| text.len() <= 2048) else { return false };
    let mut address = rest.split(|b| b"/?#".contains(b)).next().unwrap_or_default().splitn(2, |b| *b == b':');
    let (name, port) = (address.next().unwrap_or_default(), address.next().unwrap_or_default());
    name.first().is_some_and(u8::is_ascii_alphanumeric)
        && name.iter().all(|b| b.is_ascii_alphanumeric() || b"-.".contains(b))
        && port.iter().all(u8::is_ascii_digit)
        && rest.iter().enumerate().all(|(at, b)| match b {
            b'%' => rest.get(at + 1..at + 3).is_some_and(|two| two.iter().all(u8::is_ascii_hexdigit)),
            _ => b.is_ascii_alphanumeric() || b"-._~:/?#[]@!$&()*+,;=".contains(b),
        })
}

#[cfg(test)]
mod tests {
    use super::is_link;

    #[test]
    fn links() {
        for good in ["https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=42s", "https://a.example:8443/a%20b?c=(d)+e,f#g", "https://a"] {
            assert!(is_link(good.as_bytes()), "{good}");
        }
        for bad in [
            "", "https://", "http://a.example", "https:///a", "https://?a", "https://me@a.example", "https://a.example/b c", "https://a.example/\"b",
            "https://a.example/'b", "https://a.example/b|c", "https://a.example/b^c", "https://a.example/<b>", "https://a.example/b\\c",
            "https://a.example/%2", "https://a.example/%PATH%", "https://a.example/b\nc", "https://a:b", "https://-a",
            "file:///C:/Windows/System32/calc.exe", "file://server/share", r"\\server\share\a.exe", "//server/share", r"C:\Windows\System32\calc.exe",
            "/sdcard/a.apk", "calc.exe", "calc.exe https://a.example", "https:calc.exe", r"https:\\server\share", " https://a.example",
            "HTTPS://a.example", "javascript:alert(1)", "data:text/html,a", "intent://a#Intent;scheme=file;end", "content://a/b", "market://a",
            "ms-settings:", "search-ms:query=a", "steam://run/1", "oculus://a", "shell:startup", "https://a.example/\0b",
        ] {
            assert!(!is_link(bad.as_bytes()), "{bad}");
        }
        assert!(!is_link(format!("https://a.example/{}", "b".repeat(2048)).as_bytes()));
    }
}

fn one_of(mut all: Vec<f64>) -> Result<Limit, String> {
    all.sort_by(f64::total_cmp);
    all.dedup();
    let neighbours = all.windows(2).all(|w| w.first().zip(w.last()).is_some_and(|(a, b)| a + 1.0 == *b));
    match (all.first(), all.last()) {
        (Some(&low), Some(&high)) if neighbours => Ok(Limit::Range(low, high)),
        (Some(_), Some(_)) if all.len() == 2 => Ok(Limit::OneOf(all)),
        _ => Err("more than two values that aren't neighbours".into()),
    }
}

fn hex(text: &str) -> Option<u64> {
    u64::from_str_radix(text.strip_prefix("0x")?, 16).ok()
}

fn port_hash(name: &str) -> u64 {
    if name.len() == 18 { hex(name).unwrap_or_else(|| name_hash(name)) } else { name_hash(name) }
}

/// `name:type[:size][:must][@pc|@quest]`, parted by blanks.
fn ports(text: &str) -> Result<Vec<Port>, String> {
    let mut all = Vec::new();
    for word in text.split_whitespace().filter(|w| *w != "-") {
        let (word, platforms) = match word.rsplit_once('@') {
            Some((word, "pc")) => (word, 1),
            Some((word, "quest")) => (word, 2),
            _ => (word, 3),
        };
        let (word, must) = word.strip_suffix(":must").map_or((word, false), |w| (w, true));
        // A name may hold a colon, so the numbers are taken from the end.
        let mut parts: Vec<&str> = word.split(':').collect();
        let mut numbers = Vec::new();
        while let Some(number) = parts.last().and_then(|p| p.parse::<u8>().ok()).filter(|_| parts.len() > 1 && numbers.len() < 2) {
            numbers.insert(0, number);
            parts.pop();
        }
        let (kind, size) = match numbers[..] {
            [kind, size] => (kind, size),
            [kind] => (kind, usual_size(kind).ok_or_else(|| format!("the type of {word}"))?),
            _ => return Err(format!("the input {word}")),
        };
        if kind > OBJECT || size == 0 || size > 64 {
            return Err(format!("the input {word}"));
        }
        let name = parts.join(":");
        all.push(Port { hash: port_hash(&name), name, kind, size, must, platforms, limits: Vec::new() });
    }
    Ok(all)
}

fn usual_size(kind: u8) -> Option<u8> {
    match kind {
        INT | REAL => Some(4),
        SYMBOL | SOUND_SYMBOL | TEXT_POINTER => Some(8),
        FLAG => Some(1),
        TEXT => Some(64),
        OBJECT => Some(24),
        _ => None,
    }
}
