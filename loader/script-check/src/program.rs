//! The checked program as client_script.h lays it out, and the lists that own its memory.

use crate::refuse::Refused;

pub const WHOLE: u64 = 0xff;
pub const NO_STEP: u32 = 0xffff;

pub struct Op {
    pub name: &'static str,
    /// Type of the value it makes: '?' by its operands, 'k' a question, '-' none.
    pub makes: u8,
    pub operands: &'static [u8],
    /// 'v' value blocks, 's' steps, '*' both.
    pub place: u8,
}

include!(concat!(env!("OUT_DIR"), "/ops.rs"));

pub struct Kind {
    pub name: &'static str,
    pub size: usize,
    pub align: usize,
    pub ty: u8,
}

pub const STRING: u8 = 5;
pub const OBJECT: u8 = 6;

const fn kind(name: &'static str, size: usize, align: usize, ty: u8) -> Kind {
    Kind { name, size, align, ty }
}

pub static KINDS: [Kind; 12] = [
    kind("flag", 1, 1, b'b'),
    kind("int", 4, 4, b'i'),
    kind("real", 4, 4, b'f'),
    kind("symbol", 8, 8, b'q'),
    kind("sound symbol", 4, 4, b'i'),
    kind("string", 64, 1, b's'),
    kind("object", 24, 8, b'a'),
    kind("real2", 8, 4, b'2'),
    kind("real3", 12, 4, b'3'),
    kind("real4", 16, 4, b'4'),
    kind("rotation", 16, 4, b'4'),
    kind("asset element", 32, 8, b'e'),
];

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Bytes {
    pub at: *const u8,
    pub size: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct Range {
    pub first: u32,
    pub count: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct Instruction {
    pub op: u8,
    pub ty: u8,
    pub count: u16,
    pub first: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct StepType {
    pub hash: u64,
    pub ports: Range,
    pub flags: u32,
    pub per_frame: u32,
    pub per_script: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ExpressionType {
    pub hash: u64,
    pub inputs: Range,
    pub ports: Range,
    pub flags: u32,
    pub per_frame: u32,
    pub per_script: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Port {
    pub name: u64,
    pub guards: Range,
    pub text: u32,
    pub kind: u8,
    pub size: u8,
    pub output: u8,
    pub present: u8,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Input {
    pub name: u64,
    pub kind: u8,
    pub width: u8,
    pub unused: [u8; 6],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct NameList {
    pub kind: u64,
    pub names: Range,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Variable {
    pub name: u64,
    pub id: u64,
    pub kind: u8,
    pub has_id: u8,
    pub unused: u16,
    pub initial: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Param {
    pub name: u64,
    pub kind: u8,
    pub actor_name: u8,
    pub unused: u16,
    pub unused2: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Function {
    pub names: Range,
    pub params: Range,
    pub display: u32,
    pub running: u32,
    pub full_running: u32,
    pub start: u32,
    pub full_start: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Curve {
    pub fps: u32,
    pub start: u32,
    pub end: u32,
    pub keys: Range,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ValueBlock {
    pub code: Range,
    pub value_count: u32,
    pub value_bytes: u32,
    pub ty: u8,
    pub unused: [u8; 3],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Step {
    pub id: u64,
    pub code: Range,
    pub exits: Range,
    pub value_count: u32,
    pub value_bytes: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Exit {
    pub pin: u64,
    pub to: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Clip {
    pub start_us: i64,
    pub end_us: i64,
    pub length_us: i64,
    pub step: u32,
    pub unused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Entry {
    pub checkpoint: u64,
    pub step: u32,
    pub when: u8,
    pub unused: [u8; 3],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Condition {
    pub of: u64,
    pub kind: u8,
    pub unused: [u8; 7],
}

pub const ANY: u8 = 0;
pub const CONSTANT: u8 = 1;
pub const VARIABLE: u8 = 2;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Listener {
    pub event: u64,
    pub limit: u32,
    pub step: u32,
    pub direct: u8,
    pub once: u8,
    pub unused: [u8; 6],
    pub actor: Condition,
    pub component: Condition,
    pub gate: Condition,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Wait {
    pub event: u64,
    pub step: u32,
    pub unused: u32,
    pub actor: Condition,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Watch {
    pub variable: u32,
    pub step: u32,
    pub limit: u32,
    pub from_outside: u8,
    pub unused: [u8; 3],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Saved {
    pub group: u64,
    pub key: u64,
    pub index: u32,
    pub of: u8,
    pub within: u8,
    pub unused: [u8; 2],
}

pub const GUARD_WHOLE: u8 = 1;
pub const GUARD_FINITE: u8 = 2;
pub const GUARD_USER: u8 = 3;
pub const GUARD_LENGTH: u8 = 4;
pub const GUARD_REAL: u8 = 5;
pub const GUARD_EITHER: u8 = 6;
pub const GUARD_TEXT: u8 = 7;
pub const GUARD_BELOW_COUNT: u8 = 8;
pub const GUARD_LINK: u8 = 9;
pub const GUARD_PLACE: u8 = 10;

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct Guard {
    pub low: f64,
    pub high: f64,
    pub what: u8,
    pub unused: [u8; 7],
}

/// `client_script_program`.
#[repr(C)]
pub struct Header {
    pub interface_version: u32,
    pub threads: u32,
    pub thread_data: u32,
    pub counts: [u32; 26],
    pub step_types: *const StepType,
    pub expression_types: *const ExpressionType,
    pub inputs: *const Input,
    pub bytes: *const Bytes,
    pub texts: *const u32,
    pub name_lists: *const NameList,
    pub names: *const u32,
    pub variables: *const Variable,
    pub functions: *const Function,
    pub function_names: *const u64,
    pub params: *const Param,
    pub curves: *const Curve,
    pub curve_keys: *const u32,
    pub values: *const ValueBlock,
    pub steps: *const Step,
    pub exits: *const Exit,
    pub clips: *const Clip,
    pub entries: *const Entry,
    pub listeners: *const Listener,
    pub waits: *const Wait,
    pub watches: *const Watch,
    pub saved: *const Saved,
    pub instructions: *const Instruction,
    pub operands: *const u64,
    pub ports: *const Port,
    pub guards: *const Guard,
    pub memory: u64,
}

const _: () = {
    assert!(size_of::<Bytes>() == 16 && size_of::<Instruction>() == 8 && size_of::<Variable>() == 24);
    assert!(size_of::<Function>() == 40 && size_of::<Curve>() == 20 && size_of::<ValueBlock>() == 20);
    assert!(size_of::<Step>() == 32 && size_of::<Clip>() == 32 && size_of::<Listener>() == 72);
    assert!(size_of::<Wait>() == 32 && size_of::<Saved>() == 24 && size_of::<Guard>() == 24);
    assert!(size_of::<StepType>() == 32 && size_of::<ExpressionType>() == 40 && size_of::<Port>() == 24);
    assert!(size_of::<Header>() == 30 * 4 + 27 * 8);
};

#[derive(Default)]
pub struct Program {
    pub threads: u32,
    pub thread_data: u32,
    pub step_types: Vec<StepType>,
    pub expression_types: Vec<ExpressionType>,
    pub inputs: Vec<Input>,
    /// Every text and every run of fixed bytes, each with a zero after it.
    pub pool: Vec<u8>,
    /// Place in `pool` and length.
    pub bytes: Vec<Range>,
    pub texts: Vec<u32>,
    pub name_lists: Vec<NameList>,
    pub names: Vec<u32>,
    pub variables: Vec<Variable>,
    pub functions: Vec<Function>,
    pub function_names: Vec<u64>,
    pub params: Vec<Param>,
    pub curves: Vec<Curve>,
    pub curve_keys: Vec<u32>,
    pub values: Vec<ValueBlock>,
    pub steps: Vec<Step>,
    pub exits: Vec<Exit>,
    pub clips: Vec<Clip>,
    pub entries: Vec<Entry>,
    pub listeners: Vec<Listener>,
    pub waits: Vec<Wait>,
    pub watches: Vec<Watch>,
    pub saved: Vec<Saved>,
    pub instructions: Vec<Instruction>,
    pub operands: Vec<u64>,
    pub ports: Vec<Port>,
    pub guards: Vec<Guard>,
    pub memory: u64,
}

impl Range {
    pub fn of<T>(self, all: &[T]) -> &[T] {
        let first = self.first as usize;
        all.get(first..first + self.count as usize).unwrap_or_default()
    }

    pub fn places(self) -> std::ops::Range<usize> {
        self.first as usize..self.first as usize + self.count as usize
    }
}

impl Program {
    pub fn blob(&self, number: u64) -> &[u8] {
        self.bytes.get(number as usize).map_or(&[], |r| r.of(&self.pool))
    }

    pub fn text(&self, number: u64) -> &[u8] {
        self.texts.get(number as usize).map_or(&[], |t| self.blob(u64::from(*t)))
    }

    pub fn operands_of(&self, i: Instruction) -> &[u64] {
        Range { first: i.first, count: u32::from(i.count) }.of(&self.operands)
    }

    pub fn kind_of_variable(&self, number: u64) -> Option<&'static Kind> {
        self.variables.get(number as usize).and_then(|v| KINDS.get(usize::from(v.kind)))
    }

    pub fn params_of(&self, function: u64) -> &[Param] {
        self.functions.get(function as usize).map_or(&[], |f| f.params.of(&self.params))
    }
}

/// A program and the header the host reads it by, whose pointers lead into the program's own lists.
#[repr(C)]
pub struct Checked {
    pub header: Header,
    bytes: Vec<Bytes>,
    program: Program,
}

impl Checked {
    pub fn new(program: Program) -> Result<Checked, Refused> {
        let pool = program.pool.as_ptr();
        let bytes: Vec<Bytes> =
            program.bytes.iter().map(|r| Bytes { at: pool.wrapping_add(r.first as usize), size: r.count, unused: 0 }).collect();
        let p = &program;
        let lengths = [
            p.step_types.len(),
            p.expression_types.len(),
            p.inputs.len(),
            bytes.len(),
            p.texts.len(),
            p.name_lists.len(),
            p.names.len(),
            p.variables.len(),
            p.functions.len(),
            p.function_names.len(),
            p.params.len(),
            p.curves.len(),
            p.curve_keys.len(),
            p.values.len(),
            p.steps.len(),
            p.exits.len(),
            p.clips.len(),
            p.entries.len(),
            p.listeners.len(),
            p.waits.len(),
            p.watches.len(),
            p.saved.len(),
            p.instructions.len(),
            p.operands.len(),
            p.ports.len(),
            p.guards.len(),
        ];
        let mut counts = [0; 26];
        for (count, length) in counts.iter_mut().zip(lengths) {
            *count = u32::try_from(length).map_err(|_| Refused::new(2, "a list is too long"))?;
        }
        let header = Header {
            interface_version: 2,
            threads: p.threads,
            thread_data: p.thread_data,
            counts,
            step_types: p.step_types.as_ptr(),
            expression_types: p.expression_types.as_ptr(),
            inputs: p.inputs.as_ptr(),
            bytes: bytes.as_ptr(),
            texts: p.texts.as_ptr(),
            name_lists: p.name_lists.as_ptr(),
            names: p.names.as_ptr(),
            variables: p.variables.as_ptr(),
            functions: p.functions.as_ptr(),
            function_names: p.function_names.as_ptr(),
            params: p.params.as_ptr(),
            curves: p.curves.as_ptr(),
            curve_keys: p.curve_keys.as_ptr(),
            values: p.values.as_ptr(),
            steps: p.steps.as_ptr(),
            exits: p.exits.as_ptr(),
            clips: p.clips.as_ptr(),
            entries: p.entries.as_ptr(),
            listeners: p.listeners.as_ptr(),
            waits: p.waits.as_ptr(),
            watches: p.watches.as_ptr(),
            saved: p.saved.as_ptr(),
            instructions: p.instructions.as_ptr(),
            operands: p.operands.as_ptr(),
            ports: p.ports.as_ptr(),
            guards: p.guards.as_ptr(),
            memory: p.memory,
        };
        Ok(Checked { header, bytes, program })
    }

    pub fn program(&self) -> &Program {
        &self.program
    }

    pub fn byte_lists(&self) -> &[Bytes] {
        &self.bytes
    }
}
