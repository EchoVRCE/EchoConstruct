//! Turns JSON values into typed ones. A reader function always returns a value: after a
//! mistake it notes the problem and returns a stand-in, which nobody sees, since a file
//! with problems is never handed out.

use crate::{Code, Problem, Warning, limits};
use serde_json::{Map, Value};
use std::collections::BTreeSet;
use std::fmt;

/// A place in the file, as a chain up to the root. Printed as a JSON pointer.
#[derive(Clone, Copy)]
pub struct At<'p> {
    up: Option<&'p At<'p>>,
    key: Key<'p>,
}

#[derive(Clone, Copy)]
enum Key<'p> {
    Name(&'p str),
    Index(usize),
}

impl At<'_> {
    pub const ROOT: At<'static> = At { up: None, key: Key::Index(0) };

    pub fn field<'p>(&'p self, name: &'p str) -> At<'p> {
        At { up: Some(self), key: Key::Name(name) }
    }

    pub fn item(&self, index: usize) -> At<'_> {
        At { up: Some(self), key: Key::Index(index) }
    }
}

impl fmt::Display for At<'_> {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let Some(up) = self.up else { return Ok(()) };
        up.fmt(f)?;
        match self.key {
            Key::Name(name) => write!(f, "/{}", clip(name).replace('~', "~0").replace('/', "~1")),
            Key::Index(i) => write!(f, "/{i}"),
        }
    }
}

/// Text from the file, short and safe enough for a log line.
pub fn clip(text: &str) -> String {
    text.chars().filter(|c| !c.is_control()).take(40).collect()
}

#[derive(Default)]
pub struct Reader {
    pub problems: Vec<Problem>,
    pub warnings: Vec<Warning>,
    unknown: BTreeSet<String>,
}

pub struct Object<'v, 'p> {
    fields: Option<&'v Map<String, Value>>,
    pub at: &'p At<'p>,
}

impl<'v> Object<'v, '_> {
    pub fn get(&self, name: &str) -> Option<&'v Value> {
        self.fields?.get(name)
    }

    pub fn has(&self, name: &str) -> bool {
        self.get(name).is_some()
    }
}

impl Reader {
    pub fn problem(&mut self, code: Code, at: &At, text: impl Into<String>) {
        if self.problems.len() < limits::PROBLEMS {
            self.problems.push(Problem::new(code, at, text));
        }
    }

    pub fn bad(&mut self, at: &At, text: impl Into<String>) {
        self.problem(Code::BadValue, at, text);
    }

    pub fn warn(&mut self, at: impl fmt::Display, text: impl Into<String>) {
        if self.warnings.len() < limits::PROBLEMS {
            self.warnings.push(Warning { at: at.to_string(), text: text.into() });
        }
    }

    /// An object. Fields that aren't in `known` are warned about, once per name.
    pub fn object<'v, 'p>(&mut self, v: &'v Value, at: &'p At<'p>, known: &[&str]) -> Object<'v, 'p> {
        let fields = v.as_object();
        if fields.is_none() {
            self.bad(at, "must be an object");
        }
        for name in fields.into_iter().flat_map(Map::keys) {
            if !known.contains(&name.as_str()) && self.warnings.len() < limits::PROBLEMS && self.unknown.insert(clip(name)) {
                self.warn(at.field(name), "unknown field, ignored");
            }
        }
        Object { fields, at }
    }

    pub fn required<T: Default>(&mut self, o: &Object, name: &str, read: impl FnOnce(&mut Reader, &Value, &At) -> T) -> T {
        if o.fields.is_some() && !o.has(name) {
            self.bad(o.at, format!("\"{name}\" is missing"));
        }
        self.optional(o, name, read).unwrap_or_default()
    }

    pub fn optional<T>(&mut self, o: &Object, name: &str, read: impl FnOnce(&mut Reader, &Value, &At) -> T) -> Option<T> {
        o.get(name).map(|v| read(self, v, &o.at.field(name)))
    }
}

pub fn boolean(r: &mut Reader, v: &Value, at: &At) -> bool {
    v.as_bool().unwrap_or_else(|| {
        r.bad(at, "must be true or false");
        false
    })
}

pub fn string<'v>(r: &mut Reader, v: &'v Value, at: &At) -> &'v str {
    v.as_str().unwrap_or_else(|| {
        r.bad(at, "must be a text");
        ""
    })
}

/// Free text for people.
pub fn text(r: &mut Reader, v: &Value, at: &At) -> String {
    text_up_to(1000)(r, v, at)
}

pub fn text_up_to(most: usize) -> impl Fn(&mut Reader, &Value, &At) -> String {
    move |r, v, at| {
        let s = string(r, v, at);
        if s.chars().count() > most {
            r.problem(Code::TooBig, at, format!("over {most} characters"));
        }
        s.to_owned()
    }
}

pub fn is_name(s: &str) -> bool {
    s.len() <= 63
        && s.starts_with(|c: char| c.is_ascii_lowercase())
        && s.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'_')
}

pub fn name(r: &mut Reader, v: &Value, at: &At) -> String {
    let s = string(r, v, at);
    if v.is_string() && !is_name(s) {
        r.bad(at, format!("\"{}\" isn't a name: a to z, 0 to 9 and _, a letter first, at most 63", clip(s)));
    }
    s.to_owned()
}

/// An object by its own name hash: `actor/<16 hex>`, or `actor/<16 hex>/<level id>`.
pub fn actor(s: &str) -> Option<(u64, Option<&str>)> {
    let rest = s.strip_prefix("actor/")?;
    let (digits, level) = rest.split_once('/').map_or((rest, None), |(digits, level)| (digits, Some(level)));
    let ok = is_hex(digits, 16) && level.is_none_or(is_name);
    ok.then(|| u64::from_str_radix(digits, 16).ok()).flatten().map(|hash| (hash, level))
}

/// A target's name, or an object by its name hash.
pub fn object_name(r: &mut Reader, v: &Value, at: &At) -> String {
    let s = string(r, v, at);
    if s.starts_with("actor/") && actor(s).is_none() {
        r.bad(
            at,
            format!("\"{}\" must look like \"actor/<16 hex digits>\", with \"/<level id>\" if it's on another level", clip(s)),
        );
    }
    target_name(r, v, at)
}

/// The same where only a target's name is allowed. `actor/` is told as a wrong reference later on.
pub fn target_name(r: &mut Reader, v: &Value, at: &At) -> String {
    let s = string(r, v, at);
    if s.starts_with("actor/") { s.to_owned() } else { name(r, v, at) }
}

fn is_hex(s: &str, digits: usize) -> bool {
    s.len() == digits && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn hex(r: &mut Reader, v: &Value, at: &At, digits: usize) -> String {
    let s = string(r, v, at);
    if is_hex(s, digits) {
        return s.to_owned();
    }
    if v.is_string() {
        r.bad(at, format!("\"{}\" must be {digits} lowercase hex digits", clip(s)));
    }
    "0".repeat(digits)
}

pub fn hash(r: &mut Reader, v: &Value, at: &At) -> u64 {
    u64::from_str_radix(&hex(r, v, at, 16), 16).unwrap_or(0)
}

pub fn handle(r: &mut Reader, v: &Value, at: &At) -> u16 {
    u16::from_str_radix(&hex(r, v, at, 4), 16).unwrap_or(0)
}

pub fn sha256(r: &mut Reader, v: &Value, at: &At) -> [u8; 32] {
    let digits = hex(r, v, at, 64);
    std::array::from_fn(|i| u8::from_str_radix(&digits[2 * i..2 * i + 2], 16).unwrap_or(0))
}

pub fn number(r: &mut Reader, v: &Value, at: &At) -> f64 {
    v.as_f64().unwrap_or_else(|| {
        r.bad(at, "must be a number");
        0.0
    })
}

/// A number for a message: `1e300` rather than 301 digits.
fn shown(n: f64) -> String {
    if n == 0.0 || (1e-6..1e15).contains(&n.abs()) { n.to_string() } else { format!("{n:e}") }
}

/// A number that fits a 32-bit float.
pub fn real(r: &mut Reader, v: &Value, at: &At) -> f32 {
    let n = number(r, v, at) as f32;
    if n.is_infinite() {
        r.bad(at, "too large for a 32-bit float");
    }
    n
}

pub fn number_in(low: f64, high: f64) -> impl Fn(&mut Reader, &Value, &At) -> f64 {
    move |r, v, at| {
        let n = number(r, v, at);
        if v.is_number() && !(low..=high).contains(&n) {
            r.bad(at, format!("{} is outside of {low} to {high}", shown(n)));
        }
        n
    }
}

pub fn number_above_0(high: f64) -> impl Fn(&mut Reader, &Value, &At) -> f64 {
    move |r, v, at| {
        let n = number(r, v, at);
        if v.is_number() && !(n > 0.0 && n <= high) {
            r.bad(at, format!("{} must be above 0 and at most {high}", shown(n)));
        }
        n
    }
}

/// A whole number; `45.0` counts as one.
pub fn whole(low: i64, high: i64) -> impl Fn(&mut Reader, &Value, &At) -> i64 {
    move |r, v, at| {
        let n = v.as_i64().or_else(|| v.as_f64().filter(|n| n.fract() == 0.0 && n.abs() < 9e15).map(|n| n as i64));
        match n {
            Some(n) if (low..=high).contains(&n) => n,
            _ => {
                r.bad(at, format!("must be a whole number from {low} to {high}"));
                low
            }
        }
    }
}

/// One of a fixed set of words.
pub fn word<T: Copy>(words: &[(&str, T)]) -> impl Fn(&mut Reader, &Value, &At) -> T {
    move |r, v, at| {
        let s = string(r, v, at);
        if let Some((_, value)) = words.iter().find(|(w, _)| *w == s) {
            return *value;
        }
        if v.is_string() {
            let all: Vec<_> = words.iter().map(|(w, _)| *w).collect();
            r.bad(at, format!("unknown word \"{}\", known are {}", clip(s), all.join(", ")));
        }
        words[0].1
    }
}

pub fn list<T>(
    least: usize,
    most: usize,
    item: impl Fn(&mut Reader, &Value, &At) -> T,
) -> impl Fn(&mut Reader, &Value, &At) -> Vec<T> {
    move |r, v, at| {
        let Some(items) = v.as_array() else {
            r.bad(at, "must be a list");
            return Vec::new();
        };
        if items.len() < least {
            r.bad(at, format!("has {} entries, needs at least {least}", items.len()));
        }
        if items.len() > most {
            r.problem(Code::TooBig, at, format!("has {} entries, at most {most} are allowed", items.len()));
            return Vec::new();
        }
        items.iter().enumerate().map(|(i, v)| item(r, v, &at.item(i))).collect()
    }
}

/// N numbers within the same range.
pub fn vector<const N: usize>(low: f64, high: f64) -> impl Fn(&mut Reader, &Value, &At) -> [f64; N] {
    move |r, v, at| {
        let mut out = [0.0; N];
        match v.as_array() {
            Some(items) if items.len() == N => {
                for (i, v) in items.iter().enumerate() {
                    out[i] = number_in(low, high)(r, v, &at.item(i));
                }
            }
            _ => r.bad(at, format!("must be a list of {N} numbers")),
        }
        out
    }
}
