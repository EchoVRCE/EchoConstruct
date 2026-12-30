use std::fmt;

/// Why a program isn't run: the rule of docs/formats/client_script.md it breaks, and where.
#[derive(Debug, Clone, PartialEq)]
pub struct Refused {
    pub rule: u8,
    pub place: Option<String>,
    pub what: String,
}

pub type Checked<T = ()> = Result<T, Refused>;

impl Refused {
    pub fn new(rule: u8, what: impl Into<String>) -> Refused {
        Refused { rule, place: None, what: what.into() }
    }

    pub fn at(mut self, place: impl FnOnce() -> String) -> Refused {
        self.place.get_or_insert_with(place);
        self
    }
}

impl fmt::Display for Refused {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match &self.place {
            Some(place) => write!(f, "{}, {place} (rule {}).", self.what, self.rule),
            None => write!(f, "{} (rule {}).", self.what, self.rule),
        }
    }
}

pub fn ensure(holds: bool, rule: u8, what: &str) -> Checked {
    if holds { Ok(()) } else { Err(Refused::new(rule, what)) }
}
