//! Bytes to lists: rules 1 to 5. A count is held against its limit and against what is left of the file before a list
//! grows, so a program never takes more than a fixed multiple of its file's size.

use std::collections::HashSet;
use std::hash::Hash;

use crate::program::*;
use crate::refuse::{Checked, Refused, ensure};

pub const FILE_BYTES: usize = 2 << 20;

const THREADS: u32 = 4096;
const THREAD_DATA: u32 = 2048;
const TYPES: usize = 512;
const INPUTS_OF_ONE: usize = 640;
const TEXTS: usize = 4096;
const TEXT_BYTES: usize = 1023;
const NAME_LISTS: usize = 128;
const NAMES: usize = 4096;
const VARIABLES: usize = 4096;
const FUNCTIONS: usize = 1024;
const PARAMETERS_OF_ONE: usize = 160;
const RUNNING: u32 = 256;
const CURVES: usize = 1024;
const NUMBERS_OF_A_CURVE: usize = 2048;
const VALUES: usize = 4096;
const INSTRUCTIONS_OF_A_VALUE: usize = 4096;
const STEPS: usize = 16384;
const INSTRUCTIONS_OF_A_STEP: usize = 1024;
const EXITS: usize = 65535;
const CLIPS: usize = 4096;
const ENTRIES: usize = 512;
const LISTENERS: usize = 1024;
const WAITS: usize = 256;
const WATCHES: usize = 64;
const SAVED: usize = 2048;

struct Reader<'a> {
    rest: &'a [u8],
}

impl<'a> Reader<'a> {
    fn take(&mut self, count: usize) -> Checked<&'a [u8]> {
        let (taken, rest) = self.rest.split_at_checked(count).ok_or_else(|| Refused::new(1, "the file ends early"))?;
        self.rest = rest;
        Ok(taken)
    }

    /// A little-endian number of `size` bytes.
    fn number(&mut self, size: usize) -> Checked<u64> {
        Ok(self.take(size)?.iter().rev().fold(0, |n, byte| n << 8 | u64::from(*byte)))
    }

    fn u8(&mut self) -> Checked<u8> {
        Ok(self.number(1)? as u8)
    }

    fn u16(&mut self) -> Checked<u32> {
        Ok(self.number(2)? as u32)
    }

    fn u32(&mut self) -> Checked<u32> {
        Ok(self.number(4)? as u32)
    }

    fn u64(&mut self) -> Checked<u64> {
        self.number(8)
    }

    fn i64(&mut self) -> Checked<i64> {
        Ok(self.number(8)? as i64)
    }

    fn flag(&mut self) -> Checked<u8> {
        self.up_to(1, "a flag is neither 0 nor 1")
    }

    fn up_to(&mut self, last: u8, what: &str) -> Checked<u8> {
        let number = self.u8()?;
        ensure(number <= last, 3, what)?;
        Ok(number)
    }

    fn count(&mut self, width: usize, limit: usize, what: &str) -> Checked<usize> {
        let count = self.number(width)? as usize;
        if count > limit {
            return Err(Refused::new(2, format!("{count} {what}, more than {limit}")));
        }
        ensure(count <= self.rest.len(), 1, "the file ends early")?;
        Ok(count)
    }
}

fn length<T>(all: &[T]) -> u32 {
    all.len() as u32
}

/// Keeps the bytes with a zero behind them and gives their number.
pub fn keep(p: &mut Program, bytes: &[u8]) -> u32 {
    p.bytes.push(Range { first: length(&p.pool), count: length(bytes) });
    p.pool.extend_from_slice(bytes);
    p.pool.push(0);
    length(&p.bytes) - 1
}

fn text(p: &mut Program, r: &mut Reader, width: usize) -> Checked<u32> {
    let size = r.count(width, TEXT_BYTES, "bytes in a text")?;
    let bytes = r.take(size)?;
    ensure(!bytes.contains(&0), 5, "a text holds a zero byte")?;
    Ok(keep(p, bytes))
}

fn once<T: Hash + Eq>(all: impl IntoIterator<Item = T>, what: &str) -> Checked {
    let mut seen = HashSet::new();
    ensure(all.into_iter().all(|one| seen.insert(one)), 4, what)
}

fn code(p: &mut Program, r: &mut Reader, limit: usize) -> Checked<Range> {
    let count = r.count(2, limit, "instructions in one place")?;
    let first = length(&p.instructions);
    for _ in 0..count {
        let number = r.u8()?;
        let op = OPS.get(usize::from(number)).ok_or_else(|| Refused::new(3, format!("the instruction {number} isn't known")))?;
        let operands = length(&p.operands);
        for letter in op.operands {
            let operand = match letter {
                b'b' => {
                    let size = r.count(1, 255, "bytes")?;
                    let bytes = r.take(size)?;
                    u64::from(keep(p, bytes))
                }
                b'n' | b'h' | b'P' => r.u64()?,
                b'i' => r.number(4)?,
                b'A' | b'p' | b'B' => r.number(1)?,
                _ => r.number(2)?,
            };
            p.operands.push(operand);
        }
        p.instructions.push(Instruction { op: number, ty: 0, count: op.operands.len() as u16, first: operands });
    }
    Ok(Range { first, count: count as u32 })
}

fn condition(r: &mut Reader) -> Checked<Condition> {
    let kind = r.up_to(3, "a test of an unknown kind")?;
    let of = match kind {
        ANY => 0,
        CONSTANT => r.u64()?,
        _ => r.number(2)?,
    };
    Ok(Condition { of, kind, unused: [0; 7] })
}

pub fn read(file: &[u8]) -> Checked<Program> {
    if file.len() > FILE_BYTES {
        return Err(Refused::new(2, format!("the file has {} bytes, more than {FILE_BYTES}", file.len())));
    }
    let mut p = Program::default();
    let mut r = Reader { rest: file };
    ensure(r.take(4)? == b"ECSP", 1, "this is no script program")?;
    let version = r.u32()?;
    if version != 1 {
        return Err(Refused::new(1, format!("a script program of version {version}, which this map loader doesn't know")));
    }
    let r = &mut r;
    p.threads = r.u16()?;
    p.thread_data = r.u16()?;
    ensure(p.threads <= THREADS && p.thread_data <= THREAD_DATA, 2, "too many threads")?;

    types(&mut p, r)?;
    texts(&mut p, r)?;
    variables(&mut p, r)?;
    functions(&mut p, r)?;
    for _ in 0..r.count(2, CURVES, "curves")? {
        let (fps, start, end) = (r.u32()?, r.u32()?, r.u32()?);
        let count = r.count(2, NUMBERS_OF_A_CURVE, "numbers in a curve")?;
        let keys = Range { first: length(&p.curve_keys), count: count as u32 };
        for _ in 0..count {
            p.curve_keys.push(r.u32()?);
        }
        p.curves.push(Curve { fps, start, end, keys });
    }
    for number in 0..r.count(2, VALUES, "value blocks")? {
        let code = code(&mut p, r, INSTRUCTIONS_OF_A_VALUE).map_err(|e| e.at(|| format!("value block {number}")))?;
        p.values.push(ValueBlock { code, ..ValueBlock::default() });
    }
    for _ in 0..r.count(2, STEPS, "steps")? {
        let id = r.u64()?;
        ensure(p.steps.last().is_none_or(|last| last.id < id), 4, "the steps' numbers don't ascend")?;
        let code = code(&mut p, r, INSTRUCTIONS_OF_A_STEP).map_err(|e| e.at(|| format!("step {id:x}")))?;
        p.steps.push(Step { id, code, ..Step::default() });
    }
    exits(&mut p, r)?;
    starts(&mut p, r)?;
    ensure(r.rest.is_empty(), 1, "bytes stand after the end of the program")?;
    Ok(p)
}

fn types(p: &mut Program, r: &mut Reader) -> Checked {
    for _ in 0..r.count(2, TYPES, "step types")? {
        p.step_types.push(StepType { hash: r.u64()?, ..StepType::default() });
    }
    for _ in 0..r.count(2, TYPES, "expression types")? {
        let hash = r.u64()?;
        let count = r.count(2, INPUTS_OF_ONE, "inputs of an expression")?;
        let inputs = Range { first: length(&p.inputs), count: count as u32 };
        for _ in 0..count {
            let (name, kind, width) = (r.u64()?, r.up_to(7, "an input of an unknown type")?, r.u8()?);
            ensure((1..=64).contains(&width), 3, "the size of an input")?;
            p.inputs.push(Input { name, kind, width, unused: [0; 6] });
        }
        p.expression_types.push(ExpressionType { hash, inputs, ..ExpressionType::default() });
    }
    Ok(())
}

fn texts(p: &mut Program, r: &mut Reader) -> Checked {
    for _ in 0..r.count(2, TEXTS, "texts")? {
        let text = text(p, r, 2)?;
        p.texts.push(text);
    }
    once((0..p.texts.len() as u64).map(|t| p.text(t)), "a text stands there twice")?;
    for _ in 0..r.count(1, NAME_LISTS, "name lists")? {
        let kind = r.u64()?;
        let left = NAMES - p.names.len();
        let count = r.count(2, left, "names in the lists")?;
        let names = Range { first: length(&p.names), count: count as u32 };
        for _ in 0..count {
            let name = text(p, r, 1)?;
            p.names.push(name);
        }
        p.name_lists.push(NameList { kind, names });
    }
    once(p.name_lists.iter().map(|l| l.kind), "a name list stands there twice")
}

fn variables(p: &mut Program, r: &mut Reader) -> Checked {
    for _ in 0..r.count(2, VARIABLES, "variables")? {
        let kind = r.up_to(11, "a variable of an unknown kind")?;
        let name = r.u64()?;
        let has_id = r.flag()?;
        let id = if has_id == 1 { r.u64()? } else { 0 };
        let size = r.count(1, 255, "bytes")?;
        let start = r.take(size)?;
        let wanted = if kind == OBJECT { 8 } else { KINDS.get(usize::from(kind)).map_or(0, |k| k.size) };
        ensure(size == 0 || size == wanted, 5, "a start value of the wrong size")?;
        ensure(size == 0 || kind != STRING || start.contains(&0), 5, "a string's start value has no end")?;
        let initial = if size == 0 { u32::MAX } else { keep(p, start) };
        p.variables.push(Variable { name, id, kind, has_id, unused: 0, initial });
    }
    once(p.variables.iter().map(|v| (v.name, v.kind)), "a variable stands there twice")
}

fn functions(p: &mut Program, r: &mut Reader) -> Checked {
    for _ in 0..r.count(2, FUNCTIONS, "functions")? {
        let count = r.count(1, 255, "names of a function")?;
        ensure(count > 0, 3, "a function without a name")?;
        let names = Range { first: length(&p.function_names), count: count as u32 };
        for _ in 0..count {
            p.function_names.push(r.u64()?);
        }
        let display = text(p, r, 1)?;
        let count = r.count(1, PARAMETERS_OF_ONE, "parameters of a function")?;
        let params = Range { first: length(&p.params), count: count as u32 };
        for _ in 0..count {
            let kind = r.up_to(11, "a parameter of an unknown kind")?;
            let (name, actor_name) = (r.u64()?, r.flag()?);
            p.params.push(Param { name, kind, actor_name, unused: 0, unused2: 0 });
        }
        once(params.of(&p.params).iter().map(|a| a.name), "a parameter stands there twice")?;
        let (running, start, full_running) = (r.u32()?, r.u16()?, r.u32()?);
        ensure(running <= RUNNING && full_running <= RUNNING, 2, "too many running calls of a function")?;
        let full_start = if full_running == 0 { NO_STEP } else { r.u16()? };
        p.functions.push(Function { names, params, display, running, full_running, start, full_start, unused: 0 });
    }
    once(&p.function_names, "a function's name stands there twice")
}

fn exits(p: &mut Program, r: &mut Reader) -> Checked {
    let mut last = None;
    for number in 0..r.count(4, EXITS, "exits")? {
        let (from, pin, to) = (r.u16()?, r.u64()?, r.u16()?);
        ensure(last.is_none_or(|l| l < (from, pin)), 4, "the exits don't ascend")?;
        last = Some((from, pin));
        ensure((to as usize) < p.steps.len(), 3, "an exit leads to no step")?;
        let step = p.steps.get_mut(from as usize).ok_or_else(|| Refused::new(3, "an exit of no step"))?;
        if step.exits.count == 0 {
            step.exits.first = number as u32;
        }
        step.exits.count += 1;
        p.exits.push(Exit { pin, to, unused: 0 });
    }
    Ok(())
}

/// Everything that starts a step, and the counters a saved game keeps.
fn starts(p: &mut Program, r: &mut Reader) -> Checked {
    let steps = length(&p.steps);
    let step = |r: &mut Reader| {
        let step = r.u16()?;
        ensure(step < steps, 3, "a start at no step")?;
        Ok(step)
    };
    for f in &p.functions {
        ensure([f.start, f.full_start].iter().all(|s| *s < steps || *s == NO_STEP), 3, "a function starts at no step")?;
    }
    for _ in 0..r.count(2, CLIPS, "clips")? {
        let step = step(r)?;
        let (start_us, end_us, length_us) = (r.i64()?, r.i64()?, r.i64()?);
        p.clips.push(Clip { start_us, end_us, length_us, step, unused: 0 });
    }
    for _ in 0..r.count(2, ENTRIES, "entries")? {
        let when = r.up_to(3, "an entry of an unknown kind")?;
        let checkpoint = if when == 3 { r.u64()? } else { 0 };
        p.entries.push(Entry { checkpoint, step: step(r)?, when, unused: [0; 3] });
    }
    for _ in 0..r.count(2, LISTENERS, "listeners")? {
        let (event, limit) = (r.u64()?, r.u32()?);
        ensure(limit <= RUNNING, 2, "too many threads of a listener")?;
        let (step, direct, once) = (step(r)?, r.flag()?, r.flag()?);
        let (actor, component, gate) = (condition(r)?, condition(r)?, condition(r)?);
        p.listeners.push(Listener { event, limit, step, direct, once, unused: [0; 6], actor, component, gate });
    }
    for _ in 0..r.count(2, WAITS, "waits")? {
        p.waits.push(Wait { event: r.u64()?, step: step(r)?, unused: 0, actor: condition(r)? });
    }
    for _ in 0..r.count(2, WATCHES, "watches")? {
        let variable = r.u16()?;
        ensure((variable as usize) < p.variables.len(), 3, "a watch of no variable")?;
        let (step, limit) = (step(r)?, r.u32()?);
        ensure(limit <= RUNNING, 2, "too many threads of a watch")?;
        p.watches.push(Watch { variable, step, limit, from_outside: r.flag()?, unused: [0; 3] });
    }
    for _ in 0..r.count(2, SAVED, "saved counters")? {
        let of = r.up_to(2, "a saved counter of an unknown kind")?;
        let index = if of == 0 { 0 } else { r.u16()? };
        let all = match of {
            1 => length(&p.listeners),
            2 => length(&p.watches),
            _ => 1,
        };
        ensure(index < all, 3, "a saved counter of nothing")?;
        let within = r.up_to(2, "a saved counter in an unknown list")?;
        let group = if within == 0 { 0 } else { r.u64()? };
        p.saved.push(Saved { group, key: r.u64()?, index, of, within, unused: [0; 2] });
    }
    Ok(())
}
