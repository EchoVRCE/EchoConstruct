//! A small JSON reader for files from strangers. It refuses a key given twice, which common readers let pass, and
//! counts commas, brackets and nesting while it reads, so that a small file can't fill the memory.

use std::borrow::Cow;

const MOST_PARTS: u32 = 250_000;
const DEEPEST: u32 = 16;

pub(crate) enum Json<'a> {
    Null,
    Flag(bool),
    Number(f64),
    Text(Cow<'a, str>),
    List(Vec<Json<'a>>),
    Object(Vec<(Cow<'a, str>, Json<'a>)>),
}

impl<'a> Json<'a> {
    pub fn get(&self, key: &str) -> Option<&Json<'a>> {
        self.object().iter().find(|(k, _)| k == key).map(|(_, v)| v)
    }

    pub fn at(&self, k: usize) -> Option<&Json<'a>> {
        self.list().get(k)
    }

    pub fn list(&self) -> &[Json<'a>] {
        if let Json::List(l) = self { l } else { &[] }
    }

    pub fn object(&self) -> &[(Cow<'a, str>, Json<'a>)] {
        if let Json::Object(o) = self { o } else { &[] }
    }

    pub fn text(&self) -> Option<&str> {
        if let Json::Text(t) = self {
            Some(t)
        } else {
            None
        }
    }

    pub fn number(&self) -> Option<f64> {
        if let Json::Number(n) = self {
            Some(*n)
        } else {
            None
        }
    }

    /// 45 and 45.0 are both whole. Everything the format counts lies far below the 2^53 a double holds exactly.
    pub fn whole(&self) -> Option<i64> {
        self.number()
            .filter(|n| n.fract() == 0.0 && n.abs() < 9e15)
            .map(|n| n as i64)
    }

    /// A hash, as the format writes it: 16 small hex digits in a text.
    pub fn hash(&self) -> Option<u64> {
        let small = |t: &&str| t.len() == 16 && !t.bytes().any(|b| b.is_ascii_uppercase());
        self.text().filter(small)?;
        self.bits()
    }

    /// Up to 16 hex digits in a text.
    pub fn bits(&self) -> Option<u64> {
        let digits = self
            .text()
            .filter(|t| t.bytes().all(|b| b.is_ascii_hexdigit()))?;
        u64::from_str_radix(digits, 16).ok()
    }
}

#[derive(Debug, PartialEq)]
pub(crate) enum Broken {
    /// Over one of the limits.
    TooBig(&'static str),
    /// Not JSON, at this byte.
    At(usize, &'static str),
}

pub(crate) fn parse(text: &str) -> Result<Json<'_>, Broken> {
    let mut reader = Reader {
        text,
        at: 0,
        parts: 0,
    };
    let value = reader.value(0)?;
    match reader.peek() {
        None => Ok(value),
        Some(_) => reader.fail("something after the end"),
    }
}

struct Reader<'a> {
    text: &'a str,
    at: usize,
    parts: u32,
}

impl<'a> Reader<'a> {
    fn fail<T>(&self, why: &'static str) -> Result<T, Broken> {
        Err(Broken::At(self.at, why))
    }

    fn rest(&self) -> &'a str {
        self.text.get(self.at..).unwrap_or("")
    }

    /// The next byte that isn't a blank.
    fn peek(&mut self) -> Option<u8> {
        let blanks = self
            .rest()
            .bytes()
            .take_while(|b| matches!(b, b' ' | b'\t' | b'\n' | b'\r'))
            .count();
        self.at += blanks;
        self.rest().bytes().next()
    }

    fn eat(&mut self, byte: u8) -> bool {
        let there = self.peek() == Some(byte);
        self.at += usize::from(there);
        there
    }

    fn part(&mut self) -> Result<(), Broken> {
        self.parts += 1;
        if self.parts > MOST_PARTS {
            Err(Broken::TooBig("commas and brackets"))
        } else {
            Ok(())
        }
    }

    fn value(&mut self, depth: u32) -> Result<Json<'a>, Broken> {
        match self.peek() {
            Some(b'{' | b'[') if depth == DEEPEST => Err(Broken::TooBig("nesting")),
            Some(b'{') => self.object(depth + 1),
            Some(b'[') => self.list(depth + 1),
            Some(b'"') => Ok(Json::Text(self.text()?)),
            Some(b'-' | b'0'..=b'9') => self.number(),
            _ => {
                for (word, value) in [
                    ("true", Json::Flag(true)),
                    ("false", Json::Flag(false)),
                    ("null", Json::Null),
                ] {
                    if self.rest().starts_with(word) {
                        self.at += word.len();
                        return Ok(value);
                    }
                }
                self.fail("a value was expected")
            }
        }
    }

    fn list(&mut self, depth: u32) -> Result<Json<'a>, Broken> {
        self.at += 1;
        self.part()?;
        let mut list = Vec::new();
        if self.eat(b']') {
            return Ok(Json::List(list));
        }
        loop {
            list.push(self.value(depth)?);
            if self.eat(b']') {
                return Ok(Json::List(list));
            }
            if !self.eat(b',') {
                return self.fail("a comma or ] was expected");
            }
            self.part()?;
        }
    }

    fn object(&mut self, depth: u32) -> Result<Json<'a>, Broken> {
        self.at += 1;
        self.part()?;
        let mut object = Vec::new();
        if self.eat(b'}') {
            return Ok(Json::Object(object));
        }
        loop {
            if self.peek() != Some(b'"') {
                return self.fail("a key was expected");
            }
            let key = self.text()?;
            if !self.eat(b':') {
                return self.fail("a colon was expected");
            }
            object.push((key, self.value(depth)?));
            if self.eat(b'}') {
                break;
            }
            if !self.eat(b',') {
                return self.fail("a comma or } was expected");
            }
            self.part()?;
        }
        let mut keys: Vec<&str> = object.iter().map(|(k, _)| k.as_ref()).collect();
        keys.sort_unstable();
        if keys.windows(2).any(|pair| matches!(pair, [a, b] if a == b)) {
            return self.fail("a key is there twice");
        }
        Ok(Json::Object(object))
    }

    fn number(&mut self) -> Result<Json<'a>, Broken> {
        let rest = self.rest();
        let digits = |s: &str| s.bytes().take_while(u8::is_ascii_digit).count();
        let mut n = usize::from(rest.starts_with('-'));
        let whole = rest.get(n..).unwrap_or("");
        let count = digits(whole);
        if count == 0 || count > 1 && whole.starts_with('0') {
            return self.fail("a number was expected");
        }
        n += count;
        if let Some(fraction) = rest.get(n..).and_then(|r| r.strip_prefix('.')) {
            let count = digits(fraction);
            if count == 0 {
                return self.fail("digits were expected after the point");
            }
            n += 1 + count;
        }
        if let Some(power) = rest.get(n..).and_then(|r| r.strip_prefix(['e', 'E'])) {
            let sign = usize::from(power.starts_with(['+', '-']));
            let count = digits(power.get(sign..).unwrap_or(""));
            if count == 0 {
                return self.fail("digits were expected in the power of ten");
            }
            n += 1 + sign + count;
        }
        match rest
            .get(..n)
            .and_then(|r| r.parse::<f64>().ok())
            .filter(|x| x.is_finite())
        {
            Some(x) => {
                self.at += n;
                Ok(Json::Number(x))
            }
            None => self.fail("the number is too large"),
        }
    }

    fn text(&mut self) -> Result<Cow<'a, str>, Broken> {
        self.at += 1;
        let mut whole = String::new();
        loop {
            let rest = self.rest();
            let Some(n) = rest
                .bytes()
                .position(|b| b == b'"' || b == b'\\' || b < b' ')
            else {
                return self.fail("a text doesn't end");
            };
            let (plain, stop) = (rest.get(..n).unwrap_or(""), rest.as_bytes().get(n));
            self.at += n + 1;
            match stop {
                Some(b'"') if whole.is_empty() => return Ok(Cow::Borrowed(plain)),
                Some(b'"') => return Ok(Cow::Owned(whole + plain)),
                Some(b'\\') => {
                    whole.push_str(plain);
                    whole.push(self.escaped()?);
                }
                _ => return self.fail("a control character in a text"),
            }
        }
    }

    fn escaped(&mut self) -> Result<char, Broken> {
        let sign = self.rest().bytes().next();
        self.at += usize::from(sign.is_some_and(|b| b.is_ascii()));
        Ok(match sign {
            Some(c @ (b'"' | b'\\' | b'/')) => char::from(c),
            Some(b'b') => '\u{8}',
            Some(b'f') => '\u{c}',
            Some(b'n') => '\n',
            Some(b'r') => '\r',
            Some(b't') => '\t',
            Some(b'u') => {
                let first = self.four_digits()?;
                // A letter past the first 65,536 is written as two of these.
                let letter = if (0xd800..0xdc00).contains(&first) && self.rest().starts_with("\\u")
                {
                    self.at += 2;
                    let second = self.four_digits()?;
                    if !(0xdc00..0xe000).contains(&second) {
                        return self.fail("half a letter");
                    }
                    0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00)
                } else {
                    first
                };
                match char::from_u32(letter) {
                    Some(c) => c,
                    None => return self.fail("half a letter"),
                }
            }
            _ => return self.fail("an unknown escape"),
        })
    }

    fn four_digits(&mut self) -> Result<u32, Broken> {
        let digits = self
            .rest()
            .get(..4)
            .filter(|d| d.bytes().all(|b| b.is_ascii_hexdigit()));
        match digits.and_then(|d| u32::from_str_radix(d, 16).ok()) {
            Some(n) => {
                self.at += 4;
                Ok(n)
            }
            None => self.fail("four hex digits were expected"),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_what_json_allows_and_nothing_else() {
        let good = parse(r#" {"a":[1,-2.5e1,true,null],"b\u00e9":"x\n\ud83d\ude00"} "#).ok();
        let a: Vec<_> = good
            .iter()
            .flat_map(|j| j.get("a"))
            .flat_map(|a| a.list())
            .map(Json::number)
            .collect();
        assert_eq!(a, [Some(1.0), Some(-25.0), None, None]);
        assert_eq!(
            good.as_ref()
                .and_then(|j| j.get("b\u{e9}"))
                .and_then(Json::text),
            Some("x\n\u{1f600}")
        );

        let bad = [
            "",
            "{",
            "[1,]",
            "{\"a\":1,}",
            "{a:1}",
            "01",
            "1.",
            "-",
            "1e",
            "+1",
            "NaN",
            "1e999",
            "\"\\x\"",
            "\"\\ud800\"",
            "\"\\u00",
            "\"\\\u{e9}\"",
            "\"a\nb\"",
            "[1] 2",
            "{\"a\":1,\"\\u0061\":2}",
            "\u{feff}1",
            "tru",
        ];
        for text in bad {
            assert!(matches!(parse(text), Err(Broken::At(..))), "{text}");
        }
        assert!(matches!(
            parse(&"[".repeat(1_000_000)),
            Err(Broken::TooBig("nesting"))
        ));
        assert!(matches!(
            parse(&format!("[{}0]", "0,".repeat(250_000))),
            Err(Broken::TooBig("commas and brackets"))
        ));
    }
}
