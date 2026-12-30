//! The rules that need the whole program: the game's types, tests, flow, clips and memory.

use std::collections::{HashSet, VecDeque};

use crate::code::{self, Context, Facts, ParamUse, same_kinds};
use crate::program::*;
use crate::refuse::{Checked, Refused, ensure};
use crate::step_list::{Class, Limit, Row, StepList};

/// What the game keeps for one call from another script, and for a saved script. It looks at neither before it is written.
const CALL_BYTES: usize = 768;
const SAVED_BYTES: u64 = 786_432;

/// Farther than any clip, and far from where adding the game's time could overflow.
const LONGEST_CLIP_US: i64 = 1_000_000_000_000_000;

pub struct Limits {
    /// Bit 0 PC, bit 1 Quest.
    pub platform: u8,
    pub memory: u64,
}

pub fn check(p: &mut Program, list: &StepList, limits: &Limits) -> Checked {
    types(p, list, limits.platform)?;

    let mut has_clip = vec![false; p.steps.len()];
    for clip in &p.clips {
        let seen = has_clip.get_mut(clip.step as usize).ok_or_else(|| Refused::new(3, "a clip of no step"))?;
        ensure(!std::mem::replace(seen, true), 26, "two clips of one step")?;
    }
    clips_and_curves(p)?;
    calls_from_outside(p, list)?;

    let mut blocks = Vec::with_capacity(p.values.len());
    for number in 0..p.values.len() {
        let range = p.values.get(number).map_or(Range::default(), |v| v.code);
        let context = Context { list, blocks: &blocks, has_clip: &has_clip };
        let facts = code::check(p, &context, range, None).map_err(|e| e.at(|| format!("value block {number}")))?;
        if let Some(value) = p.values.get_mut(number) {
            (value.ty, value.value_count, value.value_bytes) = (facts.result, facts.values, facts.value_bytes);
        }
        blocks.push((facts.result, facts.uses));
    }
    let mut steps = Vec::with_capacity(p.steps.len());
    for number in 0..p.steps.len() {
        let Step { id, code, .. } = p.steps.get(number).copied().unwrap_or_default();
        let context = Context { list, blocks: &blocks, has_clip: &has_clip };
        let facts = code::check(p, &context, code, Some(number)).map_err(|e| e.at(|| format!("step {id:x}")))?;
        if let Some(step) = p.steps.get_mut(number) {
            (step.value_count, step.value_bytes) = (facts.values, facts.value_bytes);
        }
        steps.push(facts);
    }

    listeners(p, &blocks, &steps)?;
    parameters(p, &steps)?;
    p.memory = memory(p, &steps);
    if p.memory > limits.memory {
        return Err(Refused::new(27, format!("the script needs {} KB of memory, more than {} KB", p.memory >> 10, limits.memory >> 10)));
    }
    ensure(saved_bytes(p, &steps) <= SAVED_BYTES, 29, "a saved game has no room for so many threads and variables")
}

/// Rules 16 and 17 for the types, and their inputs and outputs for the host.
fn types(p: &mut Program, list: &StepList, platform: u8) -> Checked {
    for number in 0..p.step_types.len() {
        let hash = p.step_types.get(number).map_or(0, |s| s.hash);
        let row = allowed(list.step(hash), hash, platform)?;
        let ports = ports(p, row, platform);
        if let Some(step) = p.step_types.get_mut(number) {
            *step = StepType { hash, ports, flags: flags(row), per_frame: row.per_frame, per_script: row.per_script, unused: 0 };
        }
    }
    for number in 0..p.expression_types.len() {
        let ExpressionType { hash, inputs, .. } = p.expression_types.get(number).copied().unwrap_or_default();
        let row = allowed(list.expression(hash), hash, platform)?;
        let file = inputs.of(&p.inputs);
        let same = file.len() == row.inputs.len()
            && file.iter().zip(&row.inputs).all(|(a, b)| a.name == b.hash && a.kind == b.kind && (a.width == b.size || is_short_sound(a)));
        if !same {
            return Err(Refused::new(17, format!("{} has other inputs in the game", row.name)));
        }
        let ports = ports(p, row, platform);
        if let Some(e) = p.expression_types.get_mut(number) {
            *e = ExpressionType { hash, inputs, ports, flags: flags(row), per_frame: row.per_frame, per_script: row.per_script, unused: 0 };
        }
    }
    Ok(())
}

/// The scripts keep a sound's number in 4 bytes, where the list says 8.
fn is_short_sound(input: &Input) -> bool {
    input.kind == crate::step_list::SOUND_SYMBOL && input.width == 4
}

fn allowed(row: Option<&Row>, hash: u64, platform: u8) -> Checked<&Row> {
    let row = row.ok_or_else(|| Refused::new(16, format!("the step type {hash:x} isn't on the list")))?;
    let why = match row.class {
        Class::Game => "is only for the game's own scripts",
        Class::Refused => "isn't allowed in maps",
        _ if row.platforms & platform == 0 => "doesn't exist in this version of the game",
        _ => return Ok(row),
    };
    Err(Refused::new(16, format!("{} {why}", row.name)))
}

fn flags(row: &Row) -> u32 {
    u32::from(row.counted) | u32::from(row.scope) << 1
}

fn ports(p: &mut Program, row: &Row, platform: u8) -> Range {
    let first = p.ports.len() as u32;
    let both = row.inputs.iter().map(|i| (i, 0)).chain(row.outputs.iter().map(|o| (o, 1)));
    for (port, output) in both {
        let guards = Range { first: p.guards.len() as u32, count: 0 };
        p.guards.extend(port.limits.iter().filter_map(|l| guard(l, port.kind)));
        let guards = Range { count: p.guards.len() as u32 - guards.first, ..guards };
        let text = crate::read::keep(p, port.name.as_bytes());
        let present = u8::from(port.platforms & platform != 0);
        p.ports.push(Port { name: port.hash, guards, text, kind: port.kind, size: port.size, output, present });
    }
    Range { first, count: p.ports.len() as u32 - first }
}

fn guard(limit: &Limit, kind: u8) -> Option<Guard> {
    let (what, low, high) = match limit {
        Limit::Range(low, high) if kind == crate::step_list::REAL => (GUARD_REAL, *low, *high),
        Limit::Range(low, high) => (GUARD_WHOLE, *low, *high),
        Limit::OneOf(all) => (GUARD_EITHER, *all.first()?, *all.last()?),
        Limit::User => (GUARD_USER, -1.0, 15.0),
        Limit::Finite => (GUARD_FINITE, 0.0, 0.0),
        Limit::NonZero => (GUARD_LENGTH, 0.0, 0.0),
        Limit::TextBytes(most) => (GUARD_TEXT, 0.0, *most as f64),
        Limit::Below(expression) => (GUARD_BELOW_COUNT, f64::from_bits(*expression), 0.0),
        Limit::Link => (GUARD_LINK, 0.0, 0.0),
        Limit::Place => (GUARD_PLACE, 0.0, 0.0),
        // An input that isn't for maps is never filled.
        Limit::Unset => return None,
    };
    Some(Guard { low, high, what, unused: [0; 7] })
}

/// Rules 28 and 31: any function can be called by another script, and its parameters then lie in the game's place for one
/// call, read and written there with the types the caller holds.
fn calls_from_outside(p: &Program, list: &StepList) -> Checked {
    for f in &p.functions {
        let kinds = f.params.of(&p.params).iter().filter_map(|a| KINDS.get(usize::from(a.kind)));
        let end = kinds.fold(0, |end: usize, k| end.next_multiple_of(k.align) + k.size);
        ensure(end <= CALL_BYTES, 28, "a function's parameters are larger than a call holds")?;
        for name in f.names.of(&p.function_names) {
            for param in f.params.of(&p.params) {
                let ty = KINDS.get(usize::from(param.kind)).map_or(0, |k| k.ty);
                code::check_call(list.kinds_in_calls(*name, param.name), *name, param.name, ty)?;
            }
        }
    }
    Ok(())
}

fn clips_and_curves(p: &Program) -> Checked {
    for clip in &p.clips {
        let far = [clip.start_us, clip.end_us, clip.length_us].iter().any(|t| *t > LONGEST_CLIP_US);
        ensure(clip.start_us >= 0 && clip.end_us >= clip.start_us && clip.length_us >= 0 && !far, 26, "a clip's times")?;
    }
    for curve in &p.curves {
        let keys = curve.keys.of(&p.curve_keys);
        let finite = |bits: &u32| f32::from_bits(*bits).is_finite();
        ensure([curve.fps, curve.start, curve.end].iter().chain(keys).all(finite), 26, "a curve with a number that isn't finite")?;
        ensure(!keys.is_empty() && keys.len().is_multiple_of(6), 26, "a curve's keys")?;
        let times = keys.chunks_exact(6).filter_map(|k| k.first()).map(|t| f32::from_bits(*t));
        ensure(times.is_sorted(), 26, "a curve that runs backwards")?;
    }
    Ok(())
}

/// Rule 25.
fn listeners(p: &Program, blocks: &[(u8, ParamUse)], steps: &[Facts]) -> Checked {
    let test = |c: Condition, ty: u8| {
        let found = match c.kind {
            ANY => return Ok(()),
            CONSTANT => return ensure(ty != b'b' || c.of <= 1, 25, "a flag is neither 0 nor 1"),
            VARIABLE => p.kind_of_variable(c.of).ok_or_else(|| Refused::new(3, "no such variable"))?.ty,
            _ => {
                let (ty, uses) = blocks.get(c.of as usize).copied().ok_or_else(|| Refused::new(3, "no such value block"))?;
                ensure(uses == ParamUse::None, 25, "a test that uses a function's parameter")?;
                ty
            }
        };
        ensure(found == ty, 25, "a test of the wrong type")
    };
    let sent: HashSet<u64> =
        p.instructions.iter().filter(|i| i.op == op::SEND_ONE).filter_map(|i| p.operands_of(*i).first().copied()).collect();
    for (number, l) in p.listeners.iter().enumerate() {
        ensure((l.direct == 1) == sent.contains(&(number as u64)), 25, "a listener for one sender without it, or the other way round")?;
        test(l.actor, b'a')?;
        test(l.component, b'q')?;
        test(l.gate, b'b')?;
    }
    let mut waited = vec![false; steps.len()];
    for w in &p.waits {
        test(w.actor, b'a')?;
        let seen = waited.get_mut(w.step as usize).ok_or_else(|| Refused::new(3, "a wait of no step"))?;
        ensure(!std::mem::replace(seen, true), 25, "two waits of one step")?;
    }
    ensure(steps.iter().zip(&waited).all(|(s, w)| s.waits == *w), 25, "a step that waits for no event, or a wait without its step")?;
    let small = |w: &Watch| p.kind_of_variable(u64::from(w.variable)).is_some_and(|k| matches!(k.ty, b'b' | b'i'));
    ensure(p.watches.iter().all(small), 25, "a watched variable that is neither a flag nor a whole number")
}

/// Rule 22. The functions are put in order of their parameters' kinds; what is common to the first and the last function
/// that reach a step is common to all of them. So two walks through the graph are enough.
fn parameters(p: &Program, steps: &[Facts]) -> Checked {
    let kinds = |f: u64| p.params_of(f).iter().map(|a| a.kind);
    let mut order: Vec<u64> = (0..p.functions.len() as u64).collect();
    order.sort_by(|a, b| kinds(*a).cmp(kinds(*b)));

    // A start without a function has no parameters, which comes before every other list.
    let mut starts: Vec<(Option<u64>, u32)> = Vec::new();
    starts.extend(p.entries.iter().map(|e| (None, e.step)));
    starts.extend(p.listeners.iter().map(|l| (None, l.step)));
    starts.extend(p.watches.iter().map(|w| (None, w.step)));
    for f in order {
        let Some(function) = p.functions.get(f as usize) else { continue };
        starts.extend([function.start, function.full_start].map(|s| (Some(f), s)));
    }

    let first = reached_first(p, starts.iter());
    let last = reached_first(p, starts.iter().rev());
    for ((step, facts), (first, last)) in p.steps.iter().zip(steps).zip(first.iter().zip(&last)) {
        let (Some(first), Some(last)) = (first, last) else { continue };
        let holds = match (facts.uses, first, last) {
            (ParamUse::None, ..) => true,
            (ParamUse::UpTo { function, parameter }, Some(a), Some(b)) => {
                same_kinds(p, function, *a, parameter) && same_kinds(p, function, *b, parameter)
            }
            _ => false,
        };
        if !holds {
            return Err(Refused::new(22, "a parameter that a start of this step doesn't have").at(|| format!("step {:x}", step.id)));
        }
    }
    Ok(())
}

/// For each step the first of `starts` that leads to it.
fn reached_first<'a>(p: &Program, starts: impl Iterator<Item = &'a (Option<u64>, u32)>) -> Vec<Option<Option<u64>>> {
    let mut reached = vec![None; p.steps.len()];
    let mut next = VecDeque::new();
    for (from, step) in starts {
        next.push_back(*step);
        while let Some(at) = next.pop_front() {
            let (Some(seen), Some(step)) = (reached.get_mut(at as usize), p.steps.get(at as usize)) else { continue };
            if seen.is_some() {
                continue;
            }
            *seen = Some(*from);
            next.extend(step.exits.of(&p.exits).iter().map(|e| e.to));
            let spawned = step.code.of(&p.instructions).iter().filter(|i| i.op == op::SPAWN);
            next.extend(spawned.filter_map(|i| p.operands_of(*i).first()).map(|s| *s as u32));
        }
    }
    reached
}

/// Rule 29: the most a saved script can take, each thread inside the largest call. The numbers are those of the form the
/// generator writes (codegen_saveload.cpp), rounded up.
fn saved_bytes(p: &Program, steps: &[Facts]) -> u64 {
    const HEAD: u64 = 1024;
    const THREAD: u64 = 208;
    const THREAD_DATA: u64 = 48;
    const COUNTER: u64 = 12;
    const GROUPED_COUNTER: u64 = 24;
    let size = |kind: u8| KINDS.get(usize::from(kind)).map_or(0, |k| k.size as u64);
    let largest_call = p.functions.iter().map(|f| f.params.of(&p.params).iter().map(|a| 16 + size(a.kind)).sum()).max().unwrap_or(0);
    let counters: u64 = steps.iter().map(|s| s.thread_counters).sum();
    let kept: u64 = steps.iter().map(|s| COUNTER * u64::from(s.kept > 0) + s.kept).sum();
    HEAD + GROUPED_COUNTER * (p.saved.len() + p.functions.len()) as u64
        + p.variables.iter().map(|v| COUNTER + size(v.kind)).sum::<u64>()
        + kept
        + u64::from(p.threads) * (THREAD + largest_call)
        + u64::from(p.thread_data) * (THREAD_DATA + COUNTER * counters)
}

/// Rule 27: the checked lists and what the host takes for a running script, without the game's step buffers.
fn memory(p: &Program, steps: &[Facts]) -> u64 {
    const THREAD: u64 = 224 + 56;   // the game's record and the host's own part
    let list = |count: usize, size: usize| (count * size) as u64;
    let lists = list(p.instructions.len(), size_of::<Instruction>())
        + list(p.operands.len(), 8)
        + list(p.pool.len(), 1)
        + list(p.bytes.len(), size_of::<Bytes>())
        + list(p.steps.len(), size_of::<Step>())
        + list(p.exits.len(), size_of::<Exit>())
        + list(p.values.len(), size_of::<ValueBlock>())
        + list(p.ports.len(), size_of::<Port>())
        + list(p.guards.len(), size_of::<Guard>())
        + list(p.inputs.len(), size_of::<Input>())
        + list(p.listeners.len(), size_of::<Listener>())
        + list(p.curve_keys.len(), 4);
    let kind_size = |kind: u8| KINDS.get(usize::from(kind)).map_or(0, |k| k.size.next_multiple_of(8) as u64);
    let variables: u64 = p.variables.iter().map(|v| kind_size(v.kind)).sum();
    let calls: u64 = p
        .functions
        .iter()
        .map(|f| {
            let one = 16 + f.params.of(&p.params).iter().map(|a| kind_size(a.kind)).sum::<u64>();
            8 + one * u64::from(f.running + f.full_running)
        })
        .sum();
    let kept: u64 = steps.iter().map(|s| s.kept).sum();
    let counters: u64 = steps.iter().map(|s| s.thread_counters).sum();
    let widest = |all: &mut dyn Iterator<Item = u32>| u64::from(all.max().unwrap_or(0));
    let values = widest(&mut p.values.iter().map(|v| v.value_bytes)) + widest(&mut p.steps.iter().map(|s| s.value_bytes));
    // Each thread has room of its own for the parameters of the call it makes.
    let block = |f: &Function| f.params.of(&p.params).iter().map(|a| kind_size(a.kind)).sum();
    let own_call: u64 = p.functions.iter().map(block).max().unwrap_or(0);
    let threads = u64::from(p.threads) * (THREAD + own_call) + u64::from(p.thread_data) * (16 + 4 * counters);
    let types = 16 * (p.step_types.len() + p.expression_types.len()) as u64;
    let counted = 8 * (p.listeners.len() + p.waits.len() + p.watches.len()) as u64;
    lists + variables + types + counted + calls + kept + threads + values
}
