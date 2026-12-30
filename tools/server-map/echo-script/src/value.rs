use std::fmt;

use crate::ops::number_to_integer;

/// What a script computes with.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub enum Value {
    #[default]
    None,
    Int(i32),
    Real(f32),
    Flag(bool),
    /// A symbol, an actor or a player id: 64 bits.
    Symbol(u64),
    /// A text, kept by the script it belongs to. A host reads it with [`Call::text`](crate::Call::text).
    Text(TextId),
    /// Two to four reals: a place, a direction, a rotation, a colour.
    Vector([f32; 4]),
}

/// Where a script keeps a text. Means nothing to another script.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct TextId(pub(crate) u32);

/// What a value is, where that is known before the script runs. Such a value fits into a cell of 64 bits: a real as its
/// bits, an int without its sign's copies, a flag as 0 or 1.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum Type {
    Real,
    Int,
    Flag,
    Symbol,
    /// Text, vector, nothing, or only known while the script runs. Doesn't lie in a cell.
    Loose,
}

pub(crate) fn real_of(cell: u64) -> f32 {
    f32::from_bits(cell as u32)
}

pub(crate) fn cell_of(real: f32) -> u64 {
    u64::from(real.to_bits())
}

impl Type {
    pub fn of(value: Value) -> Type {
        match value {
            Value::Real(_) => Type::Real,
            Value::Int(_) => Type::Int,
            Value::Flag(_) => Type::Flag,
            Value::Symbol(_) => Type::Symbol,
            Value::None | Value::Text(_) | Value::Vector(_) => Type::Loose,
        }
    }

    pub fn value(self, cell: u64) -> Value {
        match self {
            Type::Real => Value::Real(real_of(cell)),
            Type::Int => Value::Int(cell as i32),
            Type::Flag => Value::Flag(cell != 0),
            Type::Symbol => Value::Symbol(cell),
            Type::Loose => Value::None,
        }
    }
}

impl Value {
    /// The value turned into this type, as a cell.
    #[inline]
    pub(crate) fn cell(self, of: Type) -> u64 {
        match of {
            Type::Real => cell_of(self.real()),
            Type::Int => u64::from(self.int() as u32),
            Type::Flag => u64::from(self.flag()),
            Type::Symbol => self.symbol(),
            Type::Loose => 0,
        }
    }

    pub fn int(self) -> i32 {
        match self {
            Value::Int(i) => i,
            Value::Flag(b) => i32::from(b),
            Value::Real(r) => number_to_integer(r),
            Value::Symbol(s) => s as i32,
            _ => 0,
        }
    }

    pub fn real(self) -> f32 {
        match self {
            Value::Real(r) => r,
            Value::Int(i) => i as f32,
            Value::Flag(b) => f32::from(u8::from(b)),
            _ => 0.0,
        }
    }

    pub fn flag(self) -> bool {
        match self {
            Value::Flag(b) => b,
            Value::Int(i) => i != 0,
            Value::Real(r) => r != 0.0,
            Value::Symbol(s) => s != 0,
            _ => false,
        }
    }

    pub fn symbol(self) -> u64 {
        match self {
            Value::Symbol(s) => s,
            Value::Int(i) => i64::from(i) as u64,
            _ => 0,
        }
    }

    pub fn vector(self) -> [f32; 4] {
        match self {
            Value::Vector(v) => v,
            v => [v.real(), 0.0, 0.0, 0.0],
        }
    }

    /// Number `k` of a vector, 0 where there is none.
    pub fn lane(self, k: usize) -> f32 {
        self.vector().get(k).copied().unwrap_or(0.0)
    }

    /// Nothing can tell the two apart. 0 and -0 aren't the same here, and "not a number" is.
    pub(crate) fn same_bits(self, other: Value) -> bool {
        match (self, other) {
            (Value::Real(a), Value::Real(b)) => a.to_bits() == b.to_bits(),
            (Value::Vector(a), Value::Vector(b)) => a.map(f32::to_bits) == b.map(f32::to_bits),
            (a, b) => a == b,
        }
    }

    /// The symbol, unless it is one of the two that mean "nobody": 0 and all bits set.
    pub(crate) fn somebody(self) -> Option<u64> {
        Some(self.symbol()).filter(|s| *s != 0 && *s != u64::MAX)
    }
}

/// At most 63 bytes, filled up with zeros, as the game keeps its texts.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Text([u8; 64]);

impl Text {
    pub const MAX: usize = 63;
    pub const EMPTY: Text = Text([0; 64]);

    /// Cut to 63 bytes, between two letters, and at a zero byte.
    pub fn new(text: &str) -> Text {
        let mut end = text
            .bytes()
            .position(|b| b == 0)
            .unwrap_or(text.len())
            .min(Text::MAX);
        while !text.is_char_boundary(end) {
            end -= 1;
        }
        let mut out = Text::EMPTY;
        out.push(text.as_bytes().get(..end).unwrap_or(&[]));
        out
    }

    pub fn bytes(&self) -> &[u8] {
        self.0.get(..self.len()).unwrap_or(&[])
    }

    /// The text up to the first broken letter. Joining two texts can cut the last one in half.
    pub fn as_str(&self) -> &str {
        self.bytes().utf8_chunks().next().map_or("", |c| c.valid())
    }

    pub(crate) fn len(&self) -> usize {
        self.0.iter().position(|b| *b == 0).unwrap_or(Text::MAX)
    }

    /// Adds bytes at the end; what doesn't fit falls off.
    pub(crate) fn push(&mut self, bytes: &[u8]) {
        let free = self.len()..Text::MAX;
        for (to, from) in self.0.get_mut(free).into_iter().flatten().zip(bytes) {
            *to = *from;
        }
    }

    pub(crate) fn all_bytes(&self) -> &[u8; 64] {
        &self.0
    }

    pub(crate) fn uppercase(mut self) -> Text {
        self.0.make_ascii_uppercase();
        self
    }

    pub(crate) fn lowercase(mut self) -> Text {
        self.0.make_ascii_lowercase();
        self
    }
}

impl fmt::Write for Text {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        self.push(s.as_bytes());
        Ok(())
    }
}

impl fmt::Debug for Text {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        self.as_str().fmt(f)
    }
}

/// The game's name hash (CSymbol64): how events, variables and functions are named.
pub const fn symbol(name: &str) -> u64 {
    symbol_of(name.as_bytes())
}

/// The symbol of a name that begins as `symbol`'s does and goes on with `more`.
pub const fn symbol_after(symbol: u64, more: &str) -> u64 {
    go_on(symbol, more.as_bytes())
}

pub(crate) const fn symbol_of(name: &[u8]) -> u64 {
    go_on(u64::MAX, name)
}

const fn go_on(mut hash: u64, mut name: &[u8]) -> u64 {
    while let [byte, rest @ ..] = name {
        let (top, mut mixed, mut bit) = (hash >> 56, byte.to_ascii_lowercase() as u64, 0);
        while bit < 8 {
            if top >> bit & 1 == 1 {
                mixed ^= 0x2B59_2653_5897_936A << bit;
            }
            bit += 1;
        }
        hash = mixed ^ (hash << 8);
        name = rest;
    }
    hash
}
