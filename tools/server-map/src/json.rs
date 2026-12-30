//! JSON with the extra rules of F sections 1 and 2.

use crate::{Code, Problem, limits, read::clip};
use serde::de::{Deserialize, Deserializer, Error, MapAccess, SeqAccess, Visitor};
use serde_json::{Map, Number, Value};
use std::fmt;

/// Refuses what is nested more than `deepest`.
pub fn parse(bytes: &[u8], deepest: usize) -> Result<Value, Problem> {
    let not_json = |text: String| Problem::new(Code::NotJson, "", text);
    count(bytes, deepest)?;
    let text = std::str::from_utf8(bytes).map_err(|e| not_json(format!("byte {} isn't UTF-8", e.valid_up_to())))?;
    if text.starts_with('\u{feff}') {
        return Err(not_json("the file begins with a byte order mark".into()));
    }
    serde_json::from_str::<Strict>(text).map(|s| s.0).map_err(|e| {
        let text = e.to_string();
        let code = if text.starts_with("number out of range") { Code::BadValue } else { Code::NotJson };
        Problem::new(code, "", text)
    })
}

/// Nesting and the number of values, before any parser recurses or allocates.
fn count(bytes: &[u8], deepest: usize) -> Result<(), Problem> {
    let (mut depth, mut values) = (0usize, 0usize);
    let (mut in_text, mut escaped) = (false, false);
    for &b in bytes {
        if in_text {
            match b {
                _ if escaped => escaped = false,
                b'\\' => escaped = true,
                b'"' => in_text = false,
                _ => {}
            }
            continue;
        }
        match b {
            b'"' => in_text = true,
            b'[' | b'{' => {
                depth += 1;
                values += 1;
            }
            b']' | b'}' => depth = depth.saturating_sub(1),
            b',' => values += 1,
            _ => {}
        }
        if depth > deepest {
            return Err(Problem::new(Code::NotJson, "", format!("nested more than {deepest} deep")));
        }
        if values > limits::JSON_VALUES {
            return Err(Problem::new(Code::TooBig, "", format!("more than {} values", limits::JSON_VALUES)));
        }
    }
    Ok(())
}

/// A value in which no object has a key twice.
struct Strict(Value);

impl<'de> Deserialize<'de> for Strict {
    fn deserialize<D: Deserializer<'de>>(d: D) -> Result<Strict, D::Error> {
        d.deserialize_any(StrictVisitor).map(Strict)
    }
}

struct StrictVisitor;

impl<'de> Visitor<'de> for StrictVisitor {
    type Value = Value;

    fn expecting(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str("a JSON value")
    }

    fn visit_unit<E: Error>(self) -> Result<Value, E> {
        Ok(Value::Null)
    }

    fn visit_bool<E: Error>(self, v: bool) -> Result<Value, E> {
        Ok(Value::Bool(v))
    }

    fn visit_i64<E: Error>(self, v: i64) -> Result<Value, E> {
        Ok(v.into())
    }

    fn visit_u64<E: Error>(self, v: u64) -> Result<Value, E> {
        Ok(v.into())
    }

    fn visit_f64<E: Error>(self, v: f64) -> Result<Value, E> {
        Number::from_f64(v).map(Value::Number).ok_or_else(|| E::custom("number out of range"))
    }

    fn visit_str<E: Error>(self, v: &str) -> Result<Value, E> {
        Ok(Value::String(v.to_owned()))
    }

    fn visit_seq<A: SeqAccess<'de>>(self, mut items: A) -> Result<Value, A::Error> {
        let mut list = Vec::new();
        while let Some(Strict(v)) = items.next_element()? {
            list.push(v);
        }
        Ok(Value::Array(list))
    }

    fn visit_map<A: MapAccess<'de>>(self, mut fields: A) -> Result<Value, A::Error> {
        let mut map = Map::new();
        while let Some(key) = fields.next_key::<String>()? {
            if map.contains_key(&key) {
                return Err(A::Error::custom(format!("the key \"{}\" stands twice in one object", clip(&key))));
            }
            let Strict(v) = fields.next_value()?;
            map.insert(key, v);
        }
        Ok(Value::Object(map))
    }
}
