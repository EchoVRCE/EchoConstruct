//! Rule 14: an object that is put together again (`a.join`) is one the code already holds.
//!
//! Each value gets a number, the same for the same work on the same values. An object's place (space, index, generation) is
//! known by the object it was read from, through every `select`; so the three parts of a join belong together when they
//! come from the same place by the same choices.

use std::collections::HashMap;

use crate::code::Value;
use crate::program::op;
use crate::refuse::{Checked, Refused, ensure};

const SPACE: u8 = 1;
const INDEX: u8 = 2;
const GENERATION: u8 = 4;
const OBJECT: u8 = 8;

/// The place of no object: all ones.
const NOWHERE: u32 = 0;

/// Marks a choice between two places, beside the instructions' own numbers.
const CHOICE: u8 = 255;

#[derive(Default)]
pub struct Origins {
    numbers: HashMap<(u8, [u64; 4]), u32>,
    /// What a value says about an object's place: which parts of it, and of which one.
    places: HashMap<u32, (u8, u32)>,
    /// Counts up when a variable or a parameter may have changed.
    age: u64,
}

impl Origins {
    pub fn changed(&mut self) {
        self.age += 1;
    }

    fn entry(&mut self, key: (u8, [u64; 4])) -> u32 {
        let next = self.numbers.len() as u32 + 1;
        *self.numbers.entry(key).or_insert(next)
    }

    fn choice(&mut self, condition: u64, a: u32, b: u32) -> u32 {
        if a == b { a } else { self.entry((CHOICE, [condition, a.into(), b.into(), 0])) }
    }

    fn object(&self, number: u64) -> u32 {
        self.places.get(&(number as u32)).map_or(number as u32, |(_, place)| *place)
    }

    /// The number of what this instruction makes from `operands`, whose values stand there by their own numbers.
    pub fn number(&mut self, op: u8, mut operands: [u64; 4], made: u64) -> u32 {
        let [a, b, c, _] = operands;
        if let Some(last) = operands.last_mut() {
            match op {
                op::VAR | op::VAR_PART | op::PARAM | op::PARAM_PART => *last = self.age,
                // two runs of a value block, or of a function, may answer differently
                op::VALUE | op::RESULT => *last = made,
                _ => {}
            }
        }
        let number = self.entry((op, operands));
        let place = match op {
            op::A_SPACE => Some((SPACE, self.object(a))),
            op::A_INDEX => Some((INDEX, self.object(a))),
            op::A_GENERATION => Some((GENERATION, self.object(a))),
            op::CONST_Q if a == u64::MAX => Some((SPACE, NOWHERE)),
            op::CONST_I if a == 0xffff_ffff || a == 0xffff => Some((INDEX | GENERATION, NOWHERE)),
            op::CONST_A | op::A_NAMED => Some((OBJECT, NOWHERE)),
            op::A_JOIN => Some((OBJECT, self.object(a))),
            op::SELECT => self.chosen(a, b as u32, c as u32),
            _ => None,
        };
        if let Some(place) = place {
            self.places.insert(number, place);
        }
        number
    }

    fn chosen(&mut self, condition: u64, a: u32, b: u32) -> Option<(u8, u32)> {
        // An object without a known origin is its own place.
        let of = |all: &HashMap<u32, (u8, u32)>, number| all.get(&number).copied().unwrap_or((OBJECT, number));
        let ((parts, a), (other, b)) = (of(&self.places, a), of(&self.places, b));
        let both = parts & other;
        (both != 0).then(|| (both, self.choice(condition, a, b)))
    }

    pub fn check_join(&self, [space, index, generation]: [Value; 3]) -> Checked {
        let of = |value: Value, part: u8| {
            let known = self.places.get(&value.number).filter(|(parts, _)| parts & part != 0);
            known.map(|(_, place)| *place).ok_or_else(|| Refused::new(14, "an object made of numbers"))
        };
        let place = of(space, SPACE)?;
        ensure(of(index, INDEX)? == place && of(generation, GENERATION)? == place, 14, "an object made of two others")
    }
}
