//! A script program that uses a bit of everything, as lists that a test can spoil, and the step list it needs.
#![allow(dead_code)]

use script_check::program::{OPS, op};
use script_check::step_list::{StepList, name_hash};
use script_check::{Limits, Refused};

pub const STEP_LIST: &str = "\
0x0000000000000001\tShow\tstep\tchecked\tyes\tyes\tslot:0 place:1:12 speed:1 aim:1:12 label:2 on:4 caption:5 text:6 who:7 old:0@pc\t-\tslot=0..3 speed=finite aim=nonzero text=text:5 caption=text:8 old=unset step=frame:8\ttest
0x0000000000000002\tBuy\tstep\tgame\tyes\tyes\t-\t-\t\ttest
0x0000000000000003\tOdd\tstep\trefused\tyes\tyes\t-\t-\t\ttest
0x0000000000000004\tDesk\tstep\tfree\tyes\tno\t-\t-\t\ttest
0x0000000000000005\tNeeds\tstep\tfree\tyes\tyes\tn:0:must\t-\t\ttest
0x0000000000000011\tFind\texpression\tchecked\tyes\tyes\tn:0 name:2 who:7 hint:5 at:1:12\tcount:0 found:7 text:6 place:1:12\tn=0..9 step=count:search\ttest";

pub const FLAG: u8 = 0;
pub const INT: u8 = 1;
pub const REAL: u8 = 2;
pub const STRING: u8 = 5;
pub const OBJECT: u8 = 6;
pub const REAL3: u8 = 8;

pub fn hash(name: &str) -> u64 {
    name_hash(name)
}

pub type Code = Vec<(u8, Vec<u8>)>;

/// An instruction from its operands, `b` ones aside.
pub fn i(number: u8, operands: &[u64]) -> (u8, Vec<u8>) {
    with(number, operands, b"")
}

pub fn with(number: u8, operands: &[u64], bytes: &[u8]) -> (u8, Vec<u8>) {
    let mut out = Vec::new();
    let mut operands = operands.iter();
    for letter in OPS[usize::from(number)].operands {
        let size = match letter {
            b'b' => {
                out.push(bytes.len() as u8);
                out.extend(bytes);
                continue;
            }
            b'n' | b'h' | b'P' => 8,
            b'i' => 4,
            b'A' | b'p' | b'B' => 1,
            _ => 2,
        };
        out.extend(&operands.next().expect("an operand").to_le_bytes()[..size]);
    }
    assert!(operands.next().is_none(), "too many operands for {}", OPS[usize::from(number)].name);
    (number, out)
}

#[derive(Clone)]
pub struct Function {
    pub names: Vec<u64>,
    pub params: Vec<(u8, u64)>,
    pub running: u32,
    pub start: u16,
}

#[derive(Clone)]
pub struct Listener {
    pub event: u64,
    pub limit: u32,
    pub step: u16,
    pub direct: u8,
    pub tests: [(u8, u64); 3],
}

#[derive(Clone, Default)]
pub struct File {
    pub threads: u16,
    pub step_types: Vec<u64>,
    pub expression_types: Vec<(u64, Vec<(u64, u8, u8)>)>,
    pub texts: Vec<Vec<u8>>,
    pub name_lists: Vec<(u64, Vec<Vec<u8>>)>,
    pub variables: Vec<(u8, u64, Vec<u8>)>,
    pub functions: Vec<Function>,
    pub curves: Vec<([f32; 3], Vec<f32>)>,
    pub values: Vec<Code>,
    pub steps: Vec<(u64, Code)>,
    pub exits: Vec<(u16, u64, u16)>,
    pub clips: Vec<(u16, [i64; 3])>,
    pub entries: Vec<(u8, u16)>,
    pub listeners: Vec<Listener>,
    pub waits: Vec<(u64, u16, (u8, u64))>,
    pub watches: Vec<(u16, u16, u32)>,
    pub saved: Vec<(u8, u16)>,
}

struct Out(Vec<u8>);

impl Out {
    fn n(&mut self, value: u64, size: usize) {
        self.0.extend(&value.to_le_bytes()[..size]);
    }

    fn bytes(&mut self, bytes: &[u8], width: usize) {
        self.n(bytes.len() as u64, width);
        self.0.extend(bytes);
    }

    fn list<T>(&mut self, all: &[T], width: usize, mut one: impl FnMut(&mut Out, &T)) {
        self.n(all.len() as u64, width);
        for entry in all {
            one(self, entry);
        }
    }

    fn code(&mut self, code: &Code) {
        self.list(code, 2, |o, (number, operands)| {
            o.n(u64::from(*number), 1);
            o.0.extend(operands);
        });
    }

    fn test(&mut self, (kind, of): (u8, u64)) {
        self.n(u64::from(kind), 1);
        self.n(of, [0, 8, 2, 2, 0][usize::from(kind)]);
    }
}

impl File {
    pub fn write(&self) -> Vec<u8> {
        let mut o = Out(b"ECSP\x01\0\0\0".to_vec());
        o.n(u64::from(self.threads), 2);
        o.n(4, 2);
        o.list(&self.step_types, 2, |o, t| o.n(*t, 8));
        o.list(&self.expression_types, 2, |o, (hash, inputs)| {
            o.n(*hash, 8);
            o.list(inputs, 2, |o, (name, kind, width)| {
                o.n(*name, 8);
                o.n(u64::from(*kind), 1);
                o.n(u64::from(*width), 1);
            });
        });
        o.list(&self.texts, 2, |o, t| o.bytes(t, 2));
        o.list(&self.name_lists, 1, |o, (kind, names)| {
            o.n(*kind, 8);
            o.list(names, 2, |o, n| o.bytes(n, 1));
        });
        o.list(&self.variables, 2, |o, (kind, name, start)| {
            o.n(u64::from(*kind), 1);
            o.n(*name, 8);
            o.n(1, 1);
            o.n(name ^ 1, 8);
            o.bytes(start, 1);
        });
        o.list(&self.functions, 2, |o, f| {
            o.list(&f.names, 1, |o, n| o.n(*n, 8));
            o.bytes(b"a function", 1);
            o.list(&f.params, 1, |o, (kind, name)| {
                o.n(u64::from(*kind), 1);
                o.n(*name, 8);
                o.n(0, 1);
            });
            o.n(u64::from(f.running), 4);
            o.n(u64::from(f.start), 2);
            o.n(0, 4);
        });
        o.list(&self.curves, 2, |o, (head, keys)| {
            head.iter().for_each(|r| o.n(u64::from(r.to_bits()), 4));
            o.list(keys, 2, |o, k| o.n(u64::from(k.to_bits()), 4));
        });
        o.list(&self.values, 2, |o, c| o.code(c));
        o.list(&self.steps, 2, |o, (id, code)| {
            o.n(*id, 8);
            o.code(code);
        });
        o.list(&self.exits, 4, |o, (from, pin, to)| {
            o.n(u64::from(*from), 2);
            o.n(*pin, 8);
            o.n(u64::from(*to), 2);
        });
        o.list(&self.clips, 2, |o, (step, times)| {
            o.n(u64::from(*step), 2);
            times.iter().for_each(|t| o.n(*t as u64, 8));
        });
        o.list(&self.entries, 2, |o, (when, step)| {
            o.n(u64::from(*when), 1);
            if *when == 3 {
                o.n(7, 8);
            }
            o.n(u64::from(*step), 2);
        });
        o.list(&self.listeners, 2, |o, l| {
            o.n(l.event, 8);
            o.n(u64::from(l.limit), 4);
            o.n(u64::from(l.step), 2);
            o.n(u64::from(l.direct), 1);
            o.n(1, 1);
            l.tests.iter().for_each(|t| o.test(*t));
        });
        o.list(&self.waits, 2, |o, (event, step, test)| {
            o.n(*event, 8);
            o.n(u64::from(*step), 2);
            o.test(*test);
        });
        o.list(&self.watches, 2, |o, (variable, step, limit)| {
            o.n(u64::from(*variable), 2);
            o.n(u64::from(*step), 2);
            o.n(u64::from(*limit), 4);
            o.n(1, 1);
        });
        o.list(&self.saved, 2, |o, (of, index)| {
            o.n(u64::from(*of), 1);
            if *of != 0 {
                o.n(u64::from(*index), 2);
            }
            o.n(0, 1);
            o.n(77, 8);
        });
        o.0
    }

    pub fn step(&mut self, number: usize) -> &mut Code {
        &mut self.steps[number].1
    }

    /// Puts instructions before the last one of a step.
    pub fn before_end(&mut self, number: usize, code: Code) {
        let step = self.step(number);
        let end = step.len() - 1;
        step.splice(end..end, code);
    }
}

pub fn list() -> StepList {
    // The game's scripts call function 210 with a symbol and take an object back; its real 302 no caller names.
    let calls = "0x00000000000000d2\t0x000000000000012c\t3\targ\t1\t?\n0x00000000000000d2\t0x000000000000012d\t6\tresult\t1\t?";
    let offers = "\n0x00000000000000d2\t0x000000000000012e\t2\toffer\t1\t?";
    StepList::parse(STEP_LIST).and_then(|list| list.with_calls(&[calls, offers].concat())).expect("the test's step list")
}

pub fn open(file: &[u8]) -> Result<script_check::Checked, Refused> {
    script_check::open_with(file, &Limits { platform: 1, memory: 4 << 20 }, &list())
}

// The steps of `good`, by place.
pub const SHOWS: usize = 0;
pub const PICKS: usize = 1;
pub const WAITS: usize = 2;
pub const CALLS: usize = 3;
pub const INSIDE: usize = 4;
pub const CLIPS: usize = 5;
pub const TIMELINE: usize = 6;
pub const SENDS: usize = 7;
pub const LOOPS: usize = 8;
pub const OTHERS: usize = 9;
pub const SWITCHES: usize = 10;

pub fn good() -> File {
    use op::*;
    let name = hash;
    File {
        threads: 8,
        step_types: vec![1],
        expression_types: vec![(
            0x11,
            vec![(name("n"), 0, 4), (name("name"), 2, 8), (name("who"), 7, 24), (name("hint"), 5, 8), (name("at"), 1, 12)],
        )],
        texts: vec![b"abc".to_vec(), b"%i and %s".to_vec(), b"a longer text".to_vec()],
        name_lists: vec![(5, vec![b"one".to_vec(), b"two".to_vec()])],
        variables: vec![
            (INT, 100, vec![]),
            (OBJECT, 101, 55u64.to_le_bytes().to_vec()),
            (STRING, 102, vec![0; 64]),
            (REAL3, 103, vec![]),
            (FLAG, 104, vec![1]),
        ],
        functions: vec![
            Function { names: vec![200, 201], params: vec![(REAL, 300), (OBJECT, 301)], running: 2, start: INSIDE as u16 },
            Function { names: vec![202], params: vec![(REAL, 302)], running: 1, start: INSIDE as u16 },
            Function { names: vec![203], params: vec![(INT, 303)], running: 1, start: 0xffff },
        ],
        curves: vec![([30.0, 0.0, 1.0], vec![0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 2.0, 0.0, 0.0, 0.0, 0.0])],
        values: vec![
            vec![
                i(ASK, &[0]),
                i(VAR, &[0]),
                i(IN, &[0, name("n"), 255, 0]),
                with(IN_BYTES, &[0, name("name"), 255], &[1; 8]),
                i(IN_TEXT, &[0, name("hint"), 0]),
                i(CONST_F, &[0]),
                i(IN, &[0, name("at"), 2, 1]),
                i(ASK_RUN, &[0]),
                i(OUT, &[0, name("count")]),
                i(RET, &[2]),
            ],
            vec![i(PARAM, &[0, 0]), i(CONST_F, &[1.5f32.to_bits().into()]), i(F_GT, &[0, 1]), i(RET, &[2])],
        ],
        steps: vec![
            (
                10,
                vec![
                    i(NEW, &[0]),
                    i(VALUE, &[0]),
                    i(SET, &[name("slot"), 255, 0]),
                    with(SET_BYTES, &[name("place"), 255], &[0; 12]),
                    i(SET_TEXT, &[name("caption"), 0]),
                    i(VAR, &[1]),
                    i(SET, &[name("who"), 255, 1]),
                    i(CONST_F, &[1.0f32.to_bits().into()]),
                    i(SET, &[name("speed"), 255, 2]),
                    i(RUN, &[]),
                ],
            ),
            (
                11,
                vec![
                    i(VAR, &[1]),
                    i(A_SPACE, &[0]),
                    i(A_INDEX, &[0]),
                    i(A_GENERATION, &[0]),
                    i(CONST_Q, &[9]),
                    i(A_JOIN, &[1, 2, 3, 4]),
                    i(STORE, &[1, 255, 5]),
                    i(VAR, &[4]),
                    i(PICK, &[6, 0, 1]),
                ],
            ),
            (12, vec![i(WAIT_EVENT, &[])]),
            (
                13,
                vec![
                    i(CONST_F, &[0]),
                    i(CALL, &[0]),
                    i(ARG, &[0, 255, 0]),
                    i(CALL_RUN, &[]),
                    i(RESULT, &[0, 1, 255]),
                    i(STORE, &[1, 255, 1]),
                    i(LEAVE, &[0]),
                ],
            ),
            (14, vec![i(VALUE, &[1]), i(PICK, &[0, 0, 1])]),
            (15, vec![i(CURVE, &[0]), i(NEW, &[0]), i(SET, &[name("speed"), 255, 0]), i(RUN_CLIP, &[]), i(LEAVE, &[0])]),
            (16, vec![i(SPAWN, &[CLIPS as u64, 0, 1]), i(SPAWN_RUN, &[])]),
            (
                17,
                vec![
                    i(CONST_Q, &[500]),
                    i(CONST_A, &[u64::MAX]),
                    i(CONST_Q, &[u64::MAX]),
                    i(SEND, &[0, 1, 2, u64::MAX]),
                    i(SEND_ONE, &[1, 0, 1, 2, 0]),
                    i(CONST_I, &[3]),
                    i(TRACE_ARG, &[3]),
                    i(CONST_S, &[0]),
                    i(TRACE_ARG, &[4]),
                    i(TRACE, &[2, 1]),
                    with(STORE_BYTES, &[0, 255], &[1, 0, 0, 0]),
                    with(WATCH, &[0], &[0; 4]),
                    i(LEAVE, &[0]),
                ],
            ),
            (18, vec![i(VAR, &[4]), i(WHILE_IF, &[0])]),
            (
                19,
                vec![
                    i(CONST_Q, &[1]),
                    i(CONST_A, &[2]),
                    i(XCALL, &[210, 0, 1, 1, 0]),
                    i(XARG, &[300, 0]),
                    i(XCALL_RUN, &[]),
                    i(XRESULT, &[301, 1]),
                    i(LEAVE, &[0]),
                ],
            ),
            (20, vec![i(CONST_Q, &[1]), i(CASE, &[1, 2]), i(SWITCH, &[0, 0, 1])]),
        ],
        exits: vec![(0, 0, 1), (1, 0, 2), (1, 1, 3), (3, 0, 6), (6, 0, 7), (8, 0, 9)],
        clips: vec![(CLIPS as u16, [0, 1_000_000, 500_000])],
        entries: vec![(0, 0), (3, LOOPS as u16)],
        listeners: vec![
            Listener { event: 500, limit: 4, step: SENDS as u16, direct: 0, tests: [(2, 1), (1, 9), (2, 4)] },
            Listener { event: 500, limit: 1, step: OTHERS as u16, direct: 1, tests: [(0, 0), (0, 0), (0, 0)] },
        ],
        waits: vec![(501, WAITS as u16, (1, 55))],
        watches: vec![(0, SWITCHES as u16, 1)],
        saved: vec![(1, 0), (2, 0), (0, 0)],
    }
}
