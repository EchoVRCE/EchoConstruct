//! One code, a value block or a step, from its first instruction to its last: rules 6 to 21, 23 and 24.

use crate::program::*;
use crate::provenance::Origins;
use crate::refuse::{Checked, Refused, ensure};
use crate::step_list::{self, Limit, Row, StepList};

const NO_OBJECT: [u8; 14] = [0xff; 14];

/// The host's memory for the values of one code, and what one question's answer takes of it.
const FRAME_BYTES: u32 = 64 << 10;
const ANSWER_BYTES: u32 = 768;
const MOST_LOG_ARGUMENTS: usize = 8;

/// The highest parameter a code uses, and the function it names for it.
#[derive(Clone, Copy, PartialEq, Debug, Default)]
pub enum ParamUse {
    #[default]
    None,
    UpTo {
        function: u64,
        parameter: u64,
    },
    /// Uses that no single function can satisfy.
    Never,
}

impl ParamUse {
    pub fn join(self, other: ParamUse, p: &Program) -> ParamUse {
        match (self, other) {
            (ParamUse::None, one) | (one, ParamUse::None) => one,
            (ParamUse::UpTo { function: f, parameter: a }, ParamUse::UpTo { function: g, parameter: b }) => {
                if !same_kinds(p, f, g, a.min(b)) {
                    ParamUse::Never
                } else if a >= b {
                    self
                } else {
                    other
                }
            }
            _ => ParamUse::Never,
        }
    }
}

/// Rule 31: the game's scripts and a map's hold the same types for each other's parameters.
pub fn check_call(kinds: &[usize], function: u64, parameter: u64, ty: u8) -> Checked {
    let types: String = kinds.iter().filter_map(|k| KINDS.get(*k)).map(|k| char::from(k.ty)).collect();
    // a real may come as a whole number's bits, as everywhere
    if types.is_empty() || types.contains(char::from(ty)) || ty == b'i' && types.contains('f') {
        return Ok(());
    }
    Err(Refused::new(31, format!("parameter {parameter:x} of {function:x} is {} instead of {types}", char::from(ty))))
}

/// Whether two functions' parameters up to this one have the same kinds, and so lie at the same places.
pub fn same_kinds(p: &Program, f: u64, g: u64, last: u64) -> bool {
    let kinds = |function| p.params_of(function).get(..=last as usize);
    f == g
        || match (kinds(f), kinds(g)) {
            (Some(a), Some(b)) => a.iter().zip(b).all(|(a, b)| a.kind == b.kind),
            _ => false,
        }
}

/// What the rest of the program needs to know about a code.
#[derive(Default)]
pub struct Facts {
    pub uses: ParamUse,
    pub result: u8,
    pub waits: bool,
    pub values: u32,
    pub value_bytes: u32,
    /// Bytes this step keeps for itself, and counters it has for each thread.
    pub kept: u64,
    pub thread_counters: u64,
}

#[derive(Clone, Copy)]
pub struct Value {
    pub ty: u8,
    /// Its bits, when it is fixed; a text's number.
    pub fixed: Option<u64>,
    /// The same number means the same value.
    pub number: u32,
}

struct Ask {
    kind: usize,
    done: bool,
}

#[derive(Clone, Copy, PartialEq)]
enum Call {
    None,
    Open(u64),
    Done(u64),
    OpenOther(u64),
    DoneOther(u64),
}

pub struct Context<'a> {
    pub list: &'a StepList,
    /// Type of each value block and what it uses, as far as they are checked.
    pub blocks: &'a [(u8, ParamUse)],
    pub has_clip: &'a [bool],
}

/// Where the code stands: `None` for a value block, the step's place otherwise.
pub fn check(p: &mut Program, context: &Context, code: Range, step: Option<usize>) -> Checked<Facts> {
    let mut walk = Walk {
        context,
        step,
        facts: Facts::default(),
        values: Vec::new(),
        asks: Vec::new(),
        origins: Origins::default(),
        node: None,
        set: Vec::new(),
        ran: false,
        call: Call::None,
        call_from: None,
        lost: 0..0,
        busy: false,
        cases: false,
        spawns: 0,
        repeats: false,
        log: Vec::new(),
        ended: false,
    };
    for at in code.places() {
        let i = p.instructions.get(at).copied().ok_or_else(|| Refused::new(3, "an instruction outside the list"))?;
        ensure(!walk.ended, if step.is_some() { 8 } else { 7 }, "an instruction stands after the last one")?;
        let ty = walk.instruction(p, i)?;
        if let Some(i) = p.instructions.get_mut(at) {
            i.ty = ty;
        }
    }
    walk.finish()
}

struct Walk<'a> {
    context: &'a Context<'a>,
    step: Option<usize>,
    facts: Facts,
    values: Vec<Value>,
    asks: Vec<Ask>,
    origins: Origins,
    /// The `new` of this step: its place among the step types, and which inputs are set.
    node: Option<(usize, &'a Row)>,
    set: Vec<bool>,
    ran: bool,
    call: Call,
    /// The host runs what stands from here to the call's run only when the call is made, so those values are lost after it.
    call_from: Option<usize>,
    lost: std::ops::Range<usize>,
    /// An instruction that uses the thread's buffer or its child has stood here.
    busy: bool,
    cases: bool,
    spawns: u32,
    repeats: bool,
    log: Vec<u8>,
    ended: bool,
}

fn size_of_type(ty: u8) -> u32 {
    KINDS.iter().find(|k| k.ty == ty).map_or(0, |k| k.size as u32)
}

/// The game's scripts read some values as another type of the same size: a real from a whole number's bits, a flag from a
/// number that is 0 or 1. Never a larger value: a step's input or a variable would get more bytes than it holds.
fn reads_as(value: &Value, ty: u8) -> bool {
    match (value.ty, ty) {
        (b'i', b'f') => true,
        (b'i', b'b') => value.fixed.is_some_and(|bits| bits <= 1),
        _ => false,
    }
}

fn reals(ty: u8) -> u64 {
    match ty {
        b'2' => 2,
        b'3' => 3,
        b'4' => 4,
        _ => 0,
    }
}

/// Type of part `part` of a value; `words`: the part counts in 4 bytes from the start.
fn part(ty: u8, part: u64, words: bool) -> Checked<u8> {
    let found = match ty {
        _ if part == WHOLE => ty,
        b'2' | b'3' | b'4' if part < reals(ty) => b'f',
        b'a' if part == 4 => b'q',
        b'e' if words && part < 8 && part.is_multiple_of(2) => b'q',
        b'e' if !words && (5..9).contains(&part) => b'q',
        _ => return Err(Refused::new(12, format!("part {part} of {} isn't there", char::from(ty)))),
    };
    Ok(found)
}

/// Type of the value an input or output of the game takes, by its type and size.
fn port_type(kind: u8, size: u8) -> Option<u8> {
    Some(match (kind, size) {
        (step_list::INT | step_list::SOUND_SYMBOL, 4) => b'i',
        (step_list::REAL, 4) => b'f',
        (step_list::REAL, 8) => b'2',
        (step_list::REAL, 12) => b'3',
        (step_list::REAL, 16) => b'4',
        (step_list::SYMBOL | step_list::SOUND_SYMBOL, 8) => b'q',
        (step_list::SYMBOL, 32) => b'e',
        (step_list::FLAG, 1) => b'b',
        (step_list::TEXT, 64) => b's',
        (step_list::OBJECT, 24) => b'a',
        _ => return None,
    })
}

/// Operand types of the instructions that only work on values.
fn takes(op: u8) -> &'static [u8] {
    use op::*;
    match op {
        F_ADD..=F_ROUND | F_POWI | F_MIN | F_MAX | F_GT..=F_EQ_UNORDERED | VEC2 => b"ff",
        F_LERP | VEC3 => b"fff",
        VEC4 => b"ffff",
        F_SIN..=F_ATAN | F_ABS | F_NEG | F_TO_I => b"f",
        NOT | B_TO_I => b"b",
        I_ADD..=I_LE => b"ii",
        I_TO_F | U_TO_F => b"i",
        Q_TO_F | Q_LOW | A_NAMED => b"q",
        Q_SUB..=Q_NE => b"qq",
        A_SPACE..=A_NAME => b"a",
        A_JOIN => b"qiiq",
        S_FIRST | S_LENGTH | S_UPPER => b"s",
        S_JOIN..=S_COMPARE_NOCASE => b"ss",
        S_PART => b"sii",
        ASSET => b"qqqq",
        _ => b"",
    }
}

/// Instructions that work with the thread's buffer or its child; two of them in a step would take each other's for their own.
fn is_busy(op: u8) -> bool {
    use op::*;
    matches!(op, RUN | RUN_CLIP | CALL | XCALL | WAIT_EVENT | WHILE | WHILE_IF | FOR | REPEAT_BEGIN | SPAWN_RUN)
}

fn leaves(op: u8) -> bool {
    use op::*;
    matches!(
        op,
        LEAVE | PICK | HOLD_UNTIL | WAIT_EVENT | SWITCH | RANDOM | TOGGLE | LIMIT | SHUFFLE | JOIN | WHILE | WHILE_IF | FOR | REPEAT
            | REPEAT_EVER | SPAWN_RUN | RUN | MISSING
    )
}

impl<'a> Walk<'a> {
    fn value(&self, number: u64) -> Checked<Value> {
        let value = self.values.get(number as usize).copied().ok_or_else(|| Refused::new(6, "a value is used before it is made"))?;
        ensure(value.fixed.is_some() || !self.lost.contains(&(number as usize)), 6, "a value of a call's arguments is used after the call")?;
        Ok(value)
    }

    fn typed(&self, number: u64, ty: u8) -> Checked<Value> {
        let value = self.value(number)?;
        if value.ty != ty && !reads_as(&value, ty) {
            return Err(Refused::new(6, format!("value {number} is {} instead of {}", char::from(value.ty), char::from(ty))));
        }
        Ok(value)
    }

    fn use_param(&mut self, p: &Program, function: u64, parameter: u64) -> Checked<u8> {
        ensure((function as usize) < p.functions.len(), 3, "no such function")?;
        let kind = p.params_of(function).get(parameter as usize).ok_or_else(|| Refused::new(3, "no such parameter"))?.kind;
        self.facts.uses = self.facts.uses.join(ParamUse::UpTo { function, parameter }, p);
        Ok(KINDS.get(usize::from(kind)).map_or(0, |k| k.ty))
    }

    fn variable(p: &Program, number: u64) -> Checked<u8> {
        p.kind_of_variable(number).map(|k| k.ty).ok_or_else(|| Refused::new(3, "no such variable"))
    }

    fn node(&self, rule: u8) -> Checked<(usize, &'a Row)> {
        self.node.ok_or_else(|| Refused::new(rule, "no step was made for this input"))
    }

    fn instruction(&mut self, p: &mut Program, i: Instruction) -> Checked<u8> {
        use op::*;
        let op = OPS.get(usize::from(i.op)).ok_or_else(|| Refused::new(3, "an unknown instruction"))?;
        let wrong_place = if self.step.is_some() { b'v' } else { b's' };
        if op.place == wrong_place {
            return Err(Refused::new(7, format!("{} can't stand here", op.name)));
        }
        let mut o = [0; 6];
        for (to, from) in o.iter_mut().zip(p.operands_of(i)) {
            *to = *from;
        }
        for (letter, operand) in op.operands.iter().zip(o) {
            let all = match letter {
                b'V' => p.variables.len(),
                b'F' => p.functions.len(),
                b'T' => p.step_types.len(),
                b'E' => p.expression_types.len(),
                b'L' => p.listeners.len(),
                b'W' => p.watches.len(),
                b'U' => p.curves.len(),
                b'S' => p.steps.len(),
                b't' => p.texts.len(),
                b'C' => p.values.len(),
                _ => continue,
            };
            ensure((operand as usize) < all, 3, "a number outside its list")?;
        }
        if is_busy(i.op) {
            ensure(!self.busy, 9, "two instructions of a step need the thread's own memory")?;
            self.busy = true;
        }
        let wanted = takes(i.op);
        for (number, ty) in o.iter().zip(wanted) {
            // Arithmetic reads 4 bytes, so the first of several reals will do.
            if *ty == b'f' && reals(self.value(*number)?.ty) > 0 {
                continue;
            }
            self.typed(*number, *ty).map_err(|mut why| {
                why.what = format!("{}: {}", op.name, why.what);
                why
            })?;
        }

        let [a, b, c, d, e, _] = o;
        let mut fixed = None;
        let ty = match i.op {
            CONST_F | CONST_I | CONST_Q => {
                fixed = Some(a);
                op.makes
            }
            CONST_B => {
                ensure(a <= 1, 30, "a flag is neither 0 nor 1")?;
                fixed = Some(a);
                op.makes
            }
            CONST_S => {
                ensure(p.text(a).len() < 64, 5, "a text of more than 63 bytes as a value")?;
                fixed = Some(a);
                op.makes
            }
            VAR => Self::variable(p, a)?,
            VAR_PART => part(Self::variable(p, a)?, b, false)?,
            PARAM => self.use_param(p, a, b)?,
            PARAM_PART => part(self.use_param(p, a, b)?, c, true)?,
            SELECT => {
                self.typed(a, b'b')?;
                let ty = self.value(b)?.ty;
                self.typed(c, ty)?;
                ty
            }
            LANE => {
                let whole = self.value(a)?.ty;
                ensure(b < reals(whole) || whole == b'e' && b != WHOLE, 12, "a real of a value that has none there")?;
                part(whole, b, false)?
            }
            ASK..=RET => self.question(p, i, o)?,
            TRACE_ARG => {
                let ty = self.value(a)?.ty;
                ensure(self.log.len() < MOST_LOG_ARGUMENTS, 2, "more than 8 arguments of a log line")?;
                self.log.push(ty);
                0
            }
            TRACE => {
                ensure(a <= 8, 20, "a log line of an unknown level")?;
                log_line(p.text(b), &self.log)?;
                self.log.clear();
                0
            }
            VALUE => {
                let (ty, uses) = self.context.blocks.get(a as usize).copied().ok_or_else(|| Refused::new(3, "no such value block"))?;
                self.facts.uses = self.facts.uses.join(uses, p);
                ty
            }
            CURVE => {
                self.in_clip()?;
                op.makes
            }
            NEW..=RUN_CLIP => {
                self.game_step(p, i, o)?;
                0
            }
            STORE | STORE_BYTES | STORE_NAME => {
                self.store(p, i.op, o)?;
                0
            }
            STORE_PARAM => {
                let ty = part(self.use_param(p, a, b)?, c, true)?;
                self.typed(d, ty)?;
                self.origins.changed();
                0
            }
            FLAG_BY_NAME => {
                self.typed(a, b'q')?;
                ensure(b <= 1, 3, "a flag is neither 0 nor 1")?;
                self.origins.changed();
                0
            }
            op::WATCH => {
                let kind = p.watches.get(a as usize).and_then(|w| p.kind_of_variable(u64::from(w.variable)));
                ensure(kind.is_some_and(|k| k.size == p.blob(b).len()), 13, "a watch's value has the wrong size")?;
                0
            }
            DELAY..=MISSING => self.flow(p, i, o, e)?,
            _ => op.makes,
        };
        if i.op == op::A_JOIN {
            self.origins.check_join([self.value(a)?, self.value(b)?, self.value(c)?])?;
        }
        if leaves(i.op) {
            self.ended = true;
        }
        let ty = if ty == b'-' { 0 } else { ty };
        if ty != 0 && op.makes != b'k' && op.makes != b'-' {
            self.make(op, i.op, ty, fixed, o);
        }
        Ok(if op.makes == b'k' { 0 } else { ty })
    }

    fn make(&mut self, op: &Op, number: u8, ty: u8, fixed: Option<u64>, o: [u64; 6]) {
        let mut operands = [0; 4];
        for ((to, letter), from) in operands.iter_mut().zip(op.operands).zip(o) {
            *to = match letter {
                b'v' => self.values.get(from as usize).map_or(0, |v| u64::from(v.number)),
                _ => from,
            };
        }
        let made = self.values.len() as u64;
        let number = self.origins.number(number, operands, made);
        self.values.push(Value { ty, fixed, number });
        self.facts.values += 1;
        self.facts.value_bytes += size_of_type(ty).next_multiple_of(8);
    }

    fn question(&mut self, p: &mut Program, i: Instruction, o: [u64; 6]) -> Checked<u8> {
        use op::*;
        let [ask, name, part_number, ..] = o;
        if i.op == ASK {
            self.asks.push(Ask { kind: ask as usize, done: false });
            return Ok(b'k');
        }
        if i.op == RET {
            self.facts.result = self.value(ask)?.ty;
            self.ended = true;
            return Ok(0);
        }
        let question = self.asks.get_mut(ask as usize).ok_or_else(|| Refused::new(10, "no such question"))?;
        ensure(question.done == (i.op == OUT), 10, "a question's inputs, its run and its outputs stand in the wrong order")?;
        if i.op == ASK_RUN {
            question.done = true;
            return Ok(0);
        }
        let kind = question.kind;
        let ports = p.expression_types.get(kind).map_or(Range::default(), |e| e.ports);
        let row = self.row_of_expression(p, kind)?;
        let place = find_port(p, ports, name, i.op == OUT).ok_or_else(|| unknown_port(row, name))?;
        self.place_of_port(p, i, 1, place);
        let port = port_at(p, ports, place);
        if i.op == OUT {
            return port_type(port.kind, port.size).ok_or_else(|| Refused::new(17, "an output no value can hold"));
        }
        let filled = match i.op {
            IN => Filled::Value(self.value(o[3])?, part_number),
            IN_BYTES => Filled::Bytes(p.blob(o[3]), part_number),
            _ => Filled::Text(p.text(part_number)),
        };
        fill(p, row, port, place, &filled).map_err(|e| named(e, row))?;
        Ok(0)
    }

    fn row_of_expression(&self, p: &Program, kind: usize) -> Checked<&'a Row> {
        let hash = p.expression_types.get(kind).map_or(0, |e| e.hash);
        self.context.list.expression(hash).ok_or_else(|| Refused::new(16, "an unknown question"))
    }

    fn place_of_port(&self, p: &mut Program, i: Instruction, operand: u32, place: usize) {
        if let Some(name) = p.operands.get_mut((i.first + operand) as usize) {
            *name = place as u64;
        }
    }

    fn game_step(&mut self, p: &mut Program, i: Instruction, o: [u64; 6]) -> Checked {
        use op::*;
        match i.op {
            NEW => {
                ensure(self.node.is_none(), 9, "two game steps in one step")?;
                let hash = p.step_types.get(o[0] as usize).map_or(0, |s| s.hash);
                let row = self.context.list.step(hash).ok_or_else(|| Refused::new(16, "an unknown step"))?;
                self.node = Some((o[0] as usize, row));
                self.set = vec![false; row.inputs.len()];
            }
            RUN | RUN_CLIP => {
                let (_, row) = self.node(9)?;
                if i.op == RUN_CLIP {
                    self.in_clip()?;
                }
                self.ran = true;
                let missing = row.inputs.iter().zip(&self.set).find(|(port, set)| port.must && !**set);
                if let Some((port, _)) = missing {
                    return Err(Refused::new(19, format!("{} without {}", row.name, port.name)));
                }
            }
            _ => {
                let (kind, row) = self.node(9)?;
                ensure(!self.ran, 9, "an input is set after its step has run")?;
                let [name, part, value, ..] = o;
                let ports = p.step_types.get(kind).map_or(Range::default(), |s| s.ports);
                let place = find_port(p, ports, name, false).ok_or_else(|| unknown_port(row, name))?;
                self.place_of_port(p, i, 0, place);
                if let Some(set) = self.set.get_mut(place) {
                    *set = true;
                }
                let filled = match i.op {
                    SET => Filled::Value(self.value(value)?, part),
                    SET_BYTES => Filled::Bytes(p.blob(value), part),
                    SET_TEXT => Filled::Text(p.text(part)),
                    _ => {
                        self.facts.kept += 64;
                        Filled::TextValue(self.typed(part, b's')?)
                    }
                };
                fill(p, row, port_at(p, ports, place), place, &filled).map_err(|e| named(e, row))?;
            }
        }
        Ok(())
    }

    fn in_clip(&self) -> Checked {
        let clip = self.step.and_then(|s| self.context.has_clip.get(s)).copied().unwrap_or(false);
        ensure(clip, 9, "a clip's instruction in a step without a clip")
    }

    fn store(&mut self, p: &Program, op: u8, o: [u64; 6]) -> Checked {
        let [variable, b, c, ..] = o;
        let ty = Self::variable(p, variable)?;
        self.origins.changed();
        match op {
            op::STORE => {
                let ty = part(ty, b, false)?;
                self.typed(c, ty)?;
            }
            op::STORE_NAME => {
                ensure(ty == b'a', 12, "a name for something that isn't an object")?;
                self.typed(b, b'q')?;
            }
            _ => {
                let ty = part(ty, b, false)?;
                fixed_bytes(p.blob(c), ty)?;
            }
        }
        Ok(())
    }

    /// The instructions that lead on, start threads, send events and call functions.
    fn flow(&mut self, p: &Program, i: Instruction, o: [u64; 6], last: u64) -> Checked<u8> {
        use op::*;
        let [a, b, c, d, ..] = o;
        match i.op {
            DELAY | LEAVE | LEAVE_ENDING | FORK => {}
            LEAVE_PAST => self.call_from = Some(self.values.len()),
            WAIT_EVENT => self.facts.waits = true,
            PICK | HOLD_UNTIL | WHILE_IF => {
                self.typed(a, b'b')?;
            }
            CASE => self.cases = true,
            SWITCH => {
                self.typed(a, b'q')?;
                self.cases = false;
            }
            RANDOM => ensure(a >= 1, 15, "a choice of nothing")?,
            SHUFFLE => {
                ensure(a <= 1024, 15, "a shuffle of more than 1024")?;
                ensure(b <= 1, 3, "a flag is neither 0 nor 1")?;
                self.facts.kept += 4 * a + 8;
            }
            JOIN => ensure((1..=65535).contains(&a), 15, "a join of nothing")?,
            FOR | REPEAT => {
                self.typed(a, b'i')?;
            }
            REPEAT_BEGIN => self.repeats = true,
            SPAWN => {
                self.spawns += 1;
                ensure(c <= 1, 3, "a flag is neither 0 nor 1")?;
                ensure(self.spawns <= 64, 2, "more than 64 parts of a timeline")?;
            }
            SPAWN_RUN => {
                ensure(self.spawns > 0, 11, "a timeline without parts")?;
                self.spawns = 0;
            }
            SEND => self.event([a, b, c, d])?,
            SEND_ONE => self.event([b, c, d, last])?,
            CALL => {
                ensure(self.call == Call::None, 11, "two calls in one step")?;
                self.call = Call::Open(a);
                self.call_from = Some(self.values.len());
            }
            ARG => {
                let Call::Open(function) = self.call else { return Err(Refused::new(11, "an argument without a call")) };
                let kind = p.params_of(function).get(a as usize).ok_or_else(|| Refused::new(3, "no such parameter"))?.kind;
                let ty = part(KINDS.get(usize::from(kind)).map_or(0, |k| k.ty), b, true)?;
                self.typed(c, ty)?;
            }
            CALL_RUN => {
                let Call::Open(function) = self.call else { return Err(Refused::new(11, "a call is run that isn't open")) };
                self.call = Call::Done(function);
                self.lose_values();
            }
            RESULT => {
                ensure(self.call == Call::Done(a), 23, "a result of another function than the called one")?;
                let kind = p.params_of(a).get(b as usize).ok_or_else(|| Refused::new(3, "no such parameter"))?.kind;
                return part(KINDS.get(usize::from(kind)).map_or(0, |k| k.ty), c, true);
            }
            XCALL => {
                ensure(self.call == Call::None, 11, "two calls in one step")?;
                self.typed(b, b'q')?;
                self.typed(c, b'a')?;
                ensure(d <= 1 && last <= 1, 3, "a flag is neither 0 nor 1")?;
                self.call = Call::OpenOther(a);
                self.call_from.get_or_insert(self.values.len());
            }
            XARG => {
                let Call::OpenOther(function) = self.call else { return Err(Refused::new(11, "an argument without a call")) };
                let ty = self.value(b)?.ty;
                check_call(self.context.list.kinds_offered(function, a), function, a, ty)?;
            }
            XCALL_RUN => {
                let Call::OpenOther(function) = self.call else { return Err(Refused::new(11, "a call is run that isn't open")) };
                self.call = Call::DoneOther(function);
                self.lose_values();
            }
            XRESULT => {
                let Call::DoneOther(function) = self.call else { return Err(Refused::new(11, "a result before the call")) };
                check_call(self.context.list.kinds_offered(function, a), function, a, Self::variable(p, b)?)?;
                self.origins.changed();
            }
            MISSING => ensure(self.node.is_none(), 9, "a game step in a step that can't run")?,
            _ => {}
        }
        if matches!(i.op, REPEAT | REPEAT_EVER) {
            ensure(std::mem::take(&mut self.repeats), 11, "a repeat without its beginning")?;
        }
        self.facts.kept += if matches!(i.op, TOGGLE | LIMIT | WAIT_EVENT) { 8 } else { 0 };
        self.facts.thread_counters += u64::from(matches!(i.op, JOIN | WHILE | WHILE_IF | FOR | REPEAT_BEGIN));
        Ok(0)
    }

    fn lose_values(&mut self) {
        self.lost = self.call_from.unwrap_or(0)..self.values.len();
    }

    fn event(&self, [name, object, component, data]: [u64; 4]) -> Checked {
        self.typed(name, b'q')?;
        self.typed(object, b'a')?;
        self.typed(component, b'q')?;
        ensure(data == 0 || data == u64::MAX, 21, "an event with data of its own")
    }

    fn finish(self) -> Checked<Facts> {
        if self.step.is_none() {
            ensure(self.ended, 7, "a value block without a result")?;
        }
        ensure(self.ended, 8, "a step that doesn't leave")?;
        ensure(!self.cases, 11, "cases without a switch")?;
        ensure(self.spawns == 0, 11, "parts without their timeline")?;
        ensure(!self.repeats, 11, "a repeat that only begins")?;
        ensure(!matches!(self.call, Call::Open(_) | Call::OpenOther(_)), 11, "a call that is never run")?;
        ensure(self.asks.iter().all(|a| a.done), 10, "a question that is never asked")?;
        ensure(self.log.is_empty(), 20, "arguments without a log line")?;
        let frame = self.facts.value_bytes + ANSWER_BYTES * self.asks.len() as u32;
        ensure(frame <= FRAME_BYTES, 2, "more values than the host has room for")?;
        Ok(self.facts)
    }
}

enum Filled<'a> {
    /// A value into a part.
    Value(Value, u64),
    Bytes(&'a [u8], u64),
    /// A pointer to a text of the program, or to one a value makes.
    Text(&'a [u8]),
    TextValue(Value),
}

fn unknown_port(row: &Row, name: u64) -> Refused {
    Refused::new(17, format!("{} has no input or output {name:x}", row.name))
}

fn named(mut why: Refused, row: &Row) -> Refused {
    why.what = format!("{}: {}", row.name, why.what);
    why
}

fn find_port(p: &Program, ports: Range, name: u64, output: bool) -> Option<usize> {
    ports.of(&p.ports).iter().position(|port| port.name == name && (port.output == 1) == output)
}

fn port_at(p: &Program, ports: Range, place: usize) -> Port {
    ports.of(&p.ports).get(place).copied().unwrap_or_default()
}

/// Fixed bytes hold a value of this type: its size, a text's end, and no place of an object.
/// A text may be shorter: the host keeps at least 64 bytes, zeros behind it.
fn fixed_bytes(bytes: &[u8], ty: u8) -> Checked {
    let size = size_of_type(ty) as usize;
    if ty == b's' && bytes.len() < size {
        return Ok(());
    }
    if bytes.len() != size {
        return Err(Refused::new(13, format!("{} fixed bytes, wrong size for {size}", bytes.len())));
    }
    match ty {
        b's' => ensure(bytes.contains(&0), 13, "a string without an end"),
        b'a' => ensure(bytes.starts_with(&NO_OBJECT), 13, "an object made of numbers"),
        b'b' => ensure(bytes.iter().all(|b| *b <= 1), 13, "a flag is neither 0 nor 1"),
        _ => Ok(()),
    }
}

/// Rules 17 to 19 for one filled input.
fn fill(p: &Program, row: &Row, port: Port, place: usize, filled: &Filled) -> Checked {
    let is_pointer = port.kind == step_list::TEXT_POINTER;
    let limits = row.inputs.get(place).map_or(&[][..], |i| &i.limits);
    let port_name = || row.inputs.get(place).map_or("", |i| i.name.as_str());
    let outside = |what: &str| Refused::new(19, format!("{} {what}", port_name()));
    if limits.contains(&Limit::Unset) {
        return Err(outside("isn't for maps"));
    }
    match filled {
        Filled::Text(_) | Filled::TextValue(_) if !is_pointer => return Err(Refused::new(18, format!("{} is no pointer to a text", port_name()))),
        Filled::Value(..) | Filled::Bytes(..) if is_pointer => return Err(Refused::new(18, format!("{} is a pointer to a text", port_name()))),
        _ => {}
    }
    let wanted = |part_number: u64| -> Checked<u8> {
        let whole = port_type(port.kind, port.size).ok_or_else(|| Refused::new(17, format!("{} is of an unknown size", port_name())))?;
        part(whole, part_number, true).map_err(|mut why| {
            why.rule = 17;
            why
        })
    };
    match filled {
        Filled::Value(value, part) => {
            let wanted = wanted(*part)?;
            // The script's own sound symbols are 4 bytes long, the game's inputs take 8.
            let is_sound = port.kind == step_list::SOUND_SYMBOL && matches!(value.ty, b'i' | b'q');
            let is_bits = (value.ty, wanted) == (b'i', b'f');
            // A symbol made of a number: the host fills its upper half with zeros.
            let is_number = (value.ty, wanted) == (b'i', b'q');
            // Part 0 may be the start of the whole.
            let is_whole = *part == 0 && port_type(port.kind, port.size) == Some(value.ty);
            // The host copies the first reals only, as many as the input holds.
            let is_wider = *part == WHOLE && matches!(wanted, b'2' | b'3') && reals(value.ty) > reals(wanted);
            if value.ty != wanted && !is_sound && !is_bits && !is_number && !is_whole && !is_wider {
                return Err(Refused::new(17, format!("{} is {} instead of {}", port_name(), char::from(value.ty), char::from(wanted))));
            }
            if value.ty == b's' {
                return value.fixed.map_or(Ok(()), |t| within_text(limits, p.text(t).as_ref())).map_err(outside);
            }
            let Some(bits) = value.fixed else { return Ok(()) };
            let bytes = bits.to_le_bytes();
            let bytes = bytes.get(..size_of_type(value.ty) as usize).unwrap_or(&bytes);
            within(limits, port.kind, bytes, *part == WHOLE).map_err(outside)
        }
        Filled::Bytes(bytes, part) => {
            let whole = wanted(*part)?;
            let ty = if port.kind == step_list::SOUND_SYMBOL && bytes.len() == 4 { b'i' } else { whole };
            fixed_bytes(bytes, ty).map_err(|mut why| {
                why.rule = if why.what.contains("size") { 17 } else { 13 };
                why.what = format!("{}: {}", port_name(), why.what);
                why
            })?;
            if ty == b's' {
                return within_text(limits, bytes.split(|b| *b == 0).next().unwrap_or_default()).map_err(outside);
            }
            within(limits, port.kind, bytes, *part == WHOLE).map_err(outside)
        }
        Filled::Text(text) => within_text(limits, text.as_ref()).map_err(outside),
        Filled::TextValue(value) => value.fixed.map_or(Ok(()), |t| within_text(limits, p.text(t).as_ref())).map_err(outside),
    }
}

fn within_text(limits: &[Limit], text: &[u8]) -> Result<(), &'static str> {
    for limit in limits {
        match limit {
            Limit::TextBytes(most) if text.len() > *most => return Err("is too long"),
            Limit::Link if !step_list::is_link(text) => return Err("is no https link"),
            _ => {}
        }
    }
    Ok(())
}

/// The fixed bytes of an input, or of one part, against its limits.
fn within(limits: &[Limit], kind: u8, bytes: &[u8], whole: bool) -> Result<(), &'static str> {
    let words: Vec<u32> = bytes.chunks_exact(4).map(|w| w.iter().rev().fold(0, |n, b| n << 8 | u32::from(*b))).collect();
    let is_real = kind == step_list::REAL;
    let number = match (kind, words.first()) {
        (step_list::INT | step_list::SOUND_SYMBOL, Some(word)) => f64::from(*word as i32),
        (step_list::REAL, Some(word)) => f64::from(f32::from_bits(*word)),
        _ => bytes.first().map_or(0.0, |b| f64::from(*b)),
    };
    let mut reals = words.iter().map(|w| f32::from_bits(*w));
    for limit in limits {
        let (holds, why) = match limit {
            Limit::Range(low, high) if is_real => (reals.clone().all(|r| (*low..=*high).contains(&f64::from(r))), "is outside its limits"),
            Limit::Range(low, high) => ((*low..=*high).contains(&number), "is outside its limits"),
            Limit::OneOf(all) => (all.contains(&number), "is none of the allowed numbers"),
            Limit::Finite => (reals.clone().all(f32::is_finite), "isn't a finite number"),
            Limit::NonZero => (!whole || reals.any(|r| r.abs() > 1e-6), "has no length"),
            // Which players there are, and how many of something, is only known when it runs: the host's guard answers.
            Limit::User | Limit::Below(_) | Limit::Place | Limit::TextBytes(_) | Limit::Link | Limit::Unset => (true, ""),
        };
        if !holds {
            return Err(why);
        }
    }
    Ok(())
}

/// Rule 20: only plain places for as many arguments as there are, in their order.
fn log_line(text: &[u8], arguments: &[u8]) -> Checked {
    let wrong = || Refused::new(20, "a log line's places don't fit its arguments");
    let mut rest = text;
    let mut arguments = arguments.iter();
    while let Some(at) = rest.iter().position(|b| *b == b'%') {
        rest = rest.get(at + 1..).unwrap_or_default();
        let (length, fits): (usize, &[u8]) = match rest {
            [b'%', ..] => {
                rest = rest.get(1..).unwrap_or_default();
                continue;
            }
            [b'l', b'l', b'x', ..] => (3, b"q"),
            [b's', ..] => (1, b"s"),
            [b'f', ..] => (1, b"f"),
            [b'x' | b'i' | b'd' | b'u', ..] => (1, b"ib"),
            _ => return Err(wrong()),
        };
        rest = rest.get(length..).unwrap_or_default();
        ensure(arguments.next().is_some_and(|a| fits.contains(a)), 20, "a log line's places don't fit its arguments")?;
    }
    ensure(arguments.next().is_none(), 20, "a log line's places don't fit its arguments")
}
