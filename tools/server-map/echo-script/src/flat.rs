//! What a step has to work out, as one row of simple instructions on numbered cells. Made once when a program is loaded.
//!
//! `Frame::work_out` walks the same values as a tree and says what they mean; this only gets there faster. Both ask the
//! host the same questions in the same order. The work counted here can be more: small parts that turn out not to matter are
//! worked out all the same, and count.

use std::collections::{BTreeMap, HashMap};

use crate::arrange::{Cell, Use, arrange};
use crate::ops::{Lazy, Own, Sum};
use crate::program::{Arg, Do, Kind, Node, Priced, Span, Step, Variable};
use crate::value::{Type, Value};

/// Rows longer than this many instructions for each value and step of the program aren't worth their memory.
const MOST_FOR_EACH: usize = 6;
/// A side of an "if" with at most so many quiet values is always worked out: cheaper than a wrong guess.
const MOST_IN_VAIN: usize = 24;

/// `to`, `a`, `b` and `c` are numbers of cells. Values without a fixed type have cells of their own, the "loose" ones.
#[derive(Clone, Copy)]
pub(crate) enum Ins {
    Sum {
        op: Sum,
        to: u16,
        a: u16,
        b: u16,
        c: u16,
    },
    /// `count` rows of `Flat::sums`.
    Sums {
        op: Sum,
        count: u16,
        from: u32,
    },
    /// Sets `count` cells to 0. Stands at the beginning of a row.
    Clear {
        from: u16,
        count: u16,
    },
    Copy {
        to: u16,
        a: u16,
    },
    CopyLoose {
        to: u16,
        a: u16,
    },
    /// a ? b : c, with `a` a number.
    PickLoose {
        to: u16,
        a: u16,
        b: u16,
        c: u16,
    },
    RealToFlag {
        to: u16,
        a: u16,
    },
    IntToSymbol {
        to: u16,
        a: u16,
    },
    /// From a loose cell to one of this type.
    Fix {
        to: u16,
        a: u16,
        of: Type,
    },
    /// The other way.
    Loosen {
        to: u16,
        a: u16,
        of: Type,
    },
    SameLoose {
        to: u16,
        a: u16,
        b: u16,
    },
    Lane {
        to: u16,
        a: u16,
        lane: u8,
    },
    Variable {
        to: u16,
        variable: u16,
        of: Type,
    },
    VariableLoose {
        to: u16,
        variable: u16,
    },
    Param {
        to: u16,
        k: u8,
    },
    Result {
        to: u16,
        call: u16,
        output: u8,
    },
    Sender {
        to: u16,
    },
    Own {
        own: Own,
        to: u16,
        a: u16,
        b: u16,
    },
    Letters {
        node: u16,
        a: u16,
        b: u16,
        c: u16,
    },
    /// Lays out an input of a question. Its set ones lie there from the beginning.
    Input {
        to: u16,
        a: u16,
        of: Type,
    },
    /// A question that has others among its inputs looks at the clock before they do.
    Clock,
    /// The inputs are `count` loose cells.
    Ask {
        node: u16,
        from: u16,
        count: u8,
        clock: bool,
    },
    /// The same, with the answer as a number of this type.
    AskAs {
        node: u16,
        from: u16,
        count: u8,
        clock: bool,
        to: u16,
        of: Type,
    },
    Elsewhere {
        node: u16,
        actor: u16,
        component: u16,
        hash: u16,
    },
    /// Work of the part that begins here.
    Work(u16),
    Skip(u16),
    SkipIf {
        a: u16,
        by: u16,
    },
    SkipUnless {
        a: u16,
        by: u16,
    },
}

/// The instructions for one step's inputs.
#[derive(Clone, Copy)]
pub(crate) struct Block {
    pub from: u32,
    pub to: u32,
    /// Work of what is always done, and of everything.
    pub work: u32,
    pub most: u32,
}

#[derive(Default)]
pub(crate) struct Flat {
    pub code: Box<[Ins]>,
    pub sums: Box<[[u16; 4]]>,
    /// The type and the cell of each value.
    pub homes: Box<[(Type, u16)]>,
    /// The cells before the first frame, with the set values in place. No instruction writes to those.
    pub cells: Box<[u64]>,
    pub loose: Box<[Value]>,
}

impl Flat {
    /// The cell of a value.
    pub fn cell(&self, n: u16) -> u16 {
        self.homes.get(usize::from(n)).map_or(0, |home| home.1)
    }
}

/// It doesn't fit: too many cells, or the row gets too long.
struct Full;

type Fits<T> = Result<T, Full>;

#[derive(Clone, Copy, PartialEq)]
enum There {
    No,
    Yes,
    /// Only if a part was done that may have been skipped.
    Maybe,
}

/// A value as one of the types it was asked for.
type As = (u32, Type);

pub(crate) struct Source<'a, H> {
    pub nodes: &'a [Priced<H>],
    pub literals: &'a [Value],
    pub args: &'a [Arg],
    pub variables: &'a [Variable],
}

struct Compiler<'a, H> {
    source: Source<'a, H>,
    homes: Vec<(Type, u16)>,
    /// Whether working out a value asks the host something.
    asks: Vec<bool>,
    /// Whether nobody notices when a value is worked out: no question, no dice, no text.
    quiet: Vec<bool>,
    /// Where the inputs of each question lie.
    laid_out: HashMap<u32, u16>,
    cells: Vec<u64>,
    loose: Vec<Value>,
    /// The cells of set values, by their bits.
    set_cells: HashMap<u64, u16>,
    nothing: Option<u16>,
    /// Where a value lies turned into another type.
    turned: HashMap<As, u16>,
    code: Vec<Ins>,
    sums: Vec<[u16; 4]>,
    most_code: usize,
    there: HashMap<As, There>,
    /// What `there` said before, to go back at the end of a part that may be skipped.
    before: Vec<(As, There)>,
    /// Cells that say whether a value was worked out, where the row alone can't tell.
    marks: BTreeMap<u32, u16>,
    work: u32,
    most: u32,
}

/// Makes the rows of all steps. A step without one is worked out as a tree.
pub(crate) fn compile<H>(source: Source<H>, steps: &mut [Step<H>]) -> Flat {
    let most_code = MOST_FOR_EACH * (source.nodes.len() + steps.len()) + 256;
    let mut compiler = Compiler {
        homes: Vec::with_capacity(source.nodes.len()),
        asks: Vec::with_capacity(source.nodes.len()),
        quiet: Vec::with_capacity(source.nodes.len()),
        laid_out: HashMap::new(),
        source,
        cells: Vec::new(),
        loose: Vec::new(),
        set_cells: HashMap::new(),
        nothing: None,
        turned: HashMap::new(),
        code: Vec::new(),
        sums: Vec::new(),
        most_code,
        there: HashMap::new(),
        before: Vec::new(),
        marks: BTreeMap::new(),
        work: 0,
        most: 0,
    };
    if compiler.find_homes().is_err() {
        return Flat::default();
    }
    for step in steps {
        // The filters of a wait are looked at when an event comes, not when the step is.
        if matches!(step.what, Do::WaitEvent { .. }) {
            continue;
        }
        let inputs = inputs_of(&step.what, compiler.source.args);
        if inputs.iter().any(|arg| matches!(arg, Arg::Node(_))) {
            step.inputs = compiler.block(&inputs);
        }
    }
    Flat {
        code: compiler.code.into(),
        sums: compiler.sums.into(),
        homes: compiler.homes.into(),
        cells: compiler.cells.into(),
        loose: compiler.loose.into(),
    }
}

/// A step's inputs in the order in which `Frame::look` asks for them.
pub(crate) fn inputs_of<H>(what: &Do<H>, args: &[Arg]) -> Vec<Arg> {
    let row = |span: &Span| span.of(args).to_vec();
    match what {
        Do::Branch(a)
        | Do::Set(_, a)
        | Do::Delay(a)
        | Do::Until(a)
        | Do::While(a)
        | Do::Repeat(a)
        | Do::For(a)
        | Do::Join(a, _)
        | Do::Switch(a, _)
        | Do::Give(_, a) => vec![*a],
        Do::RandomDelay(low, high) => vec![*low, *high],
        Do::SetLanes(_, lanes) => lanes.to_vec(),
        Do::SetElsewhere(to, value) => vec![*value, to.actor, to.component, to.hash],
        Do::SetLanesElsewhere(to, lanes) => {
            let mut inputs = lanes.to_vec();
            inputs.extend([to.actor, to.component, to.hash]);
            inputs
        }
        Do::Call { args, .. } | Do::Act { args, .. } => row(args),
        Do::CallElsewhere { to, wait, args, .. } => {
            let mut inputs = vec![to.actor, to.component, to.hash, *wait];
            inputs.extend(row(args));
            inputs
        }
        Do::SendHere {
            event,
            object,
            component,
        }
        | Do::Send {
            event,
            object,
            component,
        } => vec![*object, *component, *event],
        Do::WaitEvent {
            actor, component, ..
        } => vec![*actor, *component],
        Do::NextFrame
        | Do::Fork
        | Do::Toggle(_)
        | Do::Shuffle(_)
        | Do::Chance
        | Do::Timeline(..)
        | Do::End
        | Do::Skip => Vec::new(),
    }
}

impl<H> Compiler<'_, H> {
    /// An answer that only one instruction needs, and as a number, goes to that number's cell at once.
    fn ask_for_numbers(&self, row: &mut [Ins], inputs: &[Arg]) {
        let mut readers: HashMap<u16, u32> = HashMap::new();
        let homes = inputs.iter().filter_map(|arg| match arg {
            Arg::Node(n) => Some(Cell::Loose(self.home(*n).1)),
            _ => None,
        });
        let reads = row.iter().flat_map(|ins| self.use_of(ins).reads);
        for cell in reads.flatten().chain(homes) {
            if let Cell::Loose(k) = cell {
                *readers.entry(k).or_default() += 1;
            }
        }
        for k in 1..row.len() {
            let Some([ask, fix]) = row.get_mut(k - 1..=k) else {
                continue;
            };
            if let (
                Ins::Ask {
                    node,
                    from,
                    count,
                    clock,
                },
                Ins::Fix { to, a, of },
            ) = (*ask, *fix)
            {
                if a == self.home(u32::from(node)).1 && readers.get(&a) == Some(&1) {
                    *ask = Ins::AskAs {
                        node,
                        from,
                        count,
                        clock,
                        to,
                        of,
                    };
                    *fix = Ins::Work(0);
                }
            }
        }
    }

    fn use_of(&self, ins: &Ins) -> Use {
        use Cell::{Loose, Number};
        let cell = |k, of| match of {
            Type::Loose => Loose(k),
            _ => Number(k),
        };
        let home = |node: u16| Loose(self.home(u32::from(node)).1);
        let (noticed, writes, reads) = match *ins {
            Ins::Sum { to, a, b, c, .. } => {
                (false, Some(Number(to)), [a, b, c].map(|k| Some(Number(k))))
            }
            Ins::Copy { to, a } | Ins::RealToFlag { to, a } | Ins::IntToSymbol { to, a } => {
                (false, Some(Number(to)), [Some(Number(a)), None, None])
            }
            Ins::CopyLoose { to, a } => (false, Some(Loose(to)), [Some(Loose(a)), None, None]),
            Ins::PickLoose { to, a, b, c } => (
                false,
                Some(Loose(to)),
                [Some(Number(a)), Some(Loose(b)), Some(Loose(c))],
            ),
            Ins::Fix { to, a, .. } | Ins::Lane { to, a, .. } => {
                (false, Some(Number(to)), [Some(Loose(a)), None, None])
            }
            Ins::Loosen { to, a, .. } => (false, Some(Loose(to)), [Some(Number(a)), None, None]),
            Ins::SameLoose { to, a, b } => (
                false,
                Some(Number(to)),
                [Some(Loose(a)), Some(Loose(b)), None],
            ),
            Ins::Variable { to, .. } | Ins::Sender { to } => (false, Some(Number(to)), [None; 3]),
            Ins::VariableLoose { to, .. } | Ins::Param { to, .. } | Ins::Result { to, .. } => {
                (false, Some(Loose(to)), [None; 3])
            }
            Ins::Own { own, to, a, b } => (
                own == Own::Random,
                Some(Number(to)),
                [Some(Number(a)), Some(Number(b)), None],
            ),
            Ins::Letters { node, a, b, c } => {
                (true, Some(home(node)), [a, b, c].map(|k| Some(Loose(k))))
            }
            // The question that reads it stays behind it: both are noticed.
            Ins::Input { to, a, of } => (true, Some(Loose(to)), [Some(cell(a, of)), None, None]),
            Ins::Ask { node, .. } => (true, Some(home(node)), [None; 3]),
            Ins::AskAs { to, .. } => (true, Some(Number(to)), [None; 3]),
            Ins::Elsewhere {
                node,
                actor,
                component,
                hash,
            } => (
                true,
                Some(home(node)),
                [actor, component, hash].map(|k| Some(Number(k))),
            ),
            Ins::Work(_) => (false, None, [None; 3]),
            Ins::Clock
            | Ins::Clear { .. }
            | Ins::Sums { .. }
            | Ins::Skip(_)
            | Ins::SkipIf { .. }
            | Ins::SkipUnless { .. } => (true, None, [None; 3]),
        };
        Use {
            reads,
            writes,
            noticed,
        }
    }

    fn literal(&self, k: u32) -> Value {
        let value = self.source.literals.get(k as usize);
        value.copied().unwrap_or_default()
    }

    fn type_of(&self, arg: Arg) -> Type {
        match arg {
            Arg::None => Type::Loose,
            Arg::Literal(k) => Type::of(self.literal(k)),
            Arg::Node(n) => self.home(n).0,
        }
    }

    fn home(&self, n: u32) -> (Type, u16) {
        let home = self.homes.get(n as usize);
        home.copied().unwrap_or((Type::Loose, 0))
    }

    fn asks(&self, arg: Arg) -> bool {
        matches!(arg, Arg::Node(n) if self.asks.get(n as usize) == Some(&true))
    }

    fn find_homes(&mut self) -> Fits<()> {
        let nodes = self.source.nodes;
        for priced in nodes {
            let kind = match &priced.node {
                Node::Known(value) => Type::of(*value),
                Node::Variable(v) => {
                    let variable = self.source.variables.get(usize::from(*v));
                    match variable.map(|v| v.kind) {
                        Some(Kind::Int) => Type::Int,
                        Some(Kind::Real) => Type::Real,
                        Some(Kind::Flag) => Type::Flag,
                        Some(Kind::Symbol) => Type::Symbol,
                        Some(Kind::Text(_) | Kind::Vector) | None => Type::Loose,
                    }
                }
                Node::Lane(..) => Type::Real,
                Node::After(_, then) => self.type_of(*then),
                Node::Sum(op, _) => op.gives(),
                Node::Lazy(Lazy::And | Lazy::Or, _) => Type::Flag,
                Node::Lazy(Lazy::Then, [_, b, _]) => self.type_of(*b),
                Node::Lazy(Lazy::Select, [_, b, c]) => match (self.type_of(*b), self.type_of(*c)) {
                    (b, c) if b == c => b,
                    _ => Type::Loose,
                },
                Node::Own(own, _) => own.gives(),
                Node::Sender => Type::Symbol,
                Node::Param(_)
                | Node::Result { .. }
                | Node::Letters(..)
                | Node::Ask(..)
                | Node::AskText(..)
                | Node::Elsewhere(..) => Type::Loose,
            };
            let mut asks = matches!(priced.node, Node::Ask(..) | Node::AskText(..));
            priced.node.inputs(self.source.args, |arg| {
                asks |= self.asks(arg);
            });
            let mut quiet = !matches!(
                priced.node,
                Node::Ask(..)
                    | Node::AskText(..)
                    | Node::Elsewhere(..)
                    | Node::Letters(..)
                    | Node::Own(Own::Random, _)
            );
            priced.node.inputs(self.source.args, |arg| {
                if let Arg::Node(n) = arg {
                    quiet &= self.quiet.get(n as usize) == Some(&true);
                }
            });
            self.quiet.push(quiet);
            let cell = match &priced.node {
                Node::Known(value) if kind == Type::Loose => new(&mut self.loose, *value)?,
                Node::Known(value) => self.set(value.cell(kind))?,
                _ => self.new_cell(kind)?,
            };
            self.asks.push(asks);
            self.homes.push((kind, cell));
        }
        Ok(())
    }

    fn new_cell(&mut self, kind: Type) -> Fits<u16> {
        match kind {
            Type::Loose => new(&mut self.loose, Value::None),
            _ => new(&mut self.cells, 0),
        }
    }

    fn set(&mut self, bits: u64) -> Fits<u16> {
        if let Some(cell) = self.set_cells.get(&bits) {
            return Ok(*cell);
        }
        let cell = new(&mut self.cells, bits)?;
        self.set_cells.insert(bits, cell);
        Ok(cell)
    }

    fn block(&mut self, inputs: &[Arg]) -> Option<Block> {
        let from = self.code.len();
        self.marks.clear();
        loop {
            self.code.truncate(from);
            self.there.clear();
            self.before.clear();
            (self.work, self.most) = (0, 0);
            let known = self.marks.len();
            if self.row(inputs).is_err() {
                self.code.truncate(from);
                return None;
            }
            // Some value turned out to need a mark, and the instructions before that don't set it yet: once more.
            if self.marks.len() == known {
                break;
            }
        }
        // The marks are cleared before anything else.
        let begin = from + usize::from(!self.marks.is_empty());
        let mut row = self.code.split_off(begin);
        self.ask_for_numbers(&mut row, inputs);
        let mut sums = std::mem::take(&mut self.sums);
        self.code
            .extend(arrange(&row, &mut sums, |ins| self.use_of(ins)));
        self.sums = sums;
        Some(Block {
            from: from as u32,
            to: self.code.len() as u32,
            work: self.work,
            most: self.most.saturating_add(self.work),
        })
    }

    fn row(&mut self, inputs: &[Arg]) -> Fits<()> {
        if !self.marks.is_empty() {
            let mut end = u16::try_from(self.cells.len()).map_err(|_| Full)?;
            let (from, count) = (end, self.marks.len() as u16);
            for mark in self.marks.values_mut() {
                *mark = end;
                end = end.checked_add(1).ok_or(Full)?;
            }
            self.cells.resize(usize::from(end), 0);
            self.work = self.work.saturating_add(u32::from(count) / 32);
            self.emit(Ins::Clear { from, count })?;
        }
        for input in inputs {
            if let Arg::Node(n) = input {
                self.need(*n)?;
            }
        }
        Ok(())
    }

    fn emit(&mut self, ins: Ins) -> Fits<()> {
        if self.code.len() >= self.most_code {
            return Err(Full);
        }
        self.code.push(ins);
        Ok(())
    }

    fn patch(&mut self, at: usize, ins: Ins) {
        if let Some(place) = self.code.get_mut(at) {
            *place = ins;
        }
    }

    fn state(&self, value: As) -> There {
        self.there.get(&value).copied().unwrap_or(There::No)
    }

    fn now_there(&mut self, value: As) {
        let before = self.there.insert(value, There::Yes).unwrap_or(There::No);
        self.before.push((value, before));
    }

    /// A part that may be skipped. Gives its length.
    fn part(&mut self, inside: impl FnOnce(&mut Self) -> Fits<()>) -> Fits<u16> {
        let (at, log) = (self.code.len(), self.before.len());
        let outer = std::mem::take(&mut self.work);
        self.emit(Ins::Work(0))?;
        inside(self)?;
        let work = std::mem::replace(&mut self.work, outer);
        self.most = self.most.saturating_add(work);
        self.patch(at, Ins::Work(u16::try_from(work).map_err(|_| Full)?));
        for k in (log..self.before.len()).rev() {
            if let Some((value, before)) = self.before.get(k).copied() {
                let itself = self.home(value.0).0 == value.1;
                let state = if itself { There::Maybe } else { before };
                self.there.insert(value, state);
            }
        }
        u16::try_from(self.code.len() - at).map_err(|_| Full)
    }

    /// Sees to it that a value lies in its cell from here on.
    fn need(&mut self, n: u32) -> Fits<()> {
        let nodes = self.source.nodes;
        let priced = nodes.get(n as usize).ok_or(Full)?;
        let itself = (n, self.home(n).0);
        if priced.node.only_reads() {
            // Counts each time, as in the tree.
            self.work = self.work.saturating_add(priced.price);
            if self.state(itself) != There::Yes {
                self.make(n, &priced.node)?;
                self.now_there(itself);
            }
            return Ok(());
        }
        match self.state(itself) {
            There::Yes => return Ok(()),
            There::No => self.make_marked(n, priced)?,
            There::Maybe if self.in_vain(Arg::Node(n)) => self.make_marked(n, priced)?,
            There::Maybe => {
                let a = match self.marks.get(&n) {
                    Some(mark) => *mark,
                    None => {
                        let mark = new(&mut self.cells, 0)?;
                        self.marks.insert(n, mark);
                        mark
                    }
                };
                let at = self.code.len();
                self.emit(Ins::Skip(0))?;
                let by = self.part(|c| c.make_marked(n, priced))?;
                self.patch(at, Ins::SkipIf { a, by });
            }
        }
        self.now_there(itself);
        Ok(())
    }

    fn make_marked(&mut self, n: u32, priced: &Priced<H>) -> Fits<()> {
        self.work = self.work.saturating_add(priced.price);
        self.make(n, &priced.node)?;
        if let Some(to) = self.marks.get(&n).copied() {
            let a = self.set(1)?;
            self.emit(Ins::Copy { to, a })?;
        }
        Ok(())
    }

    fn make(&mut self, n: u32, node: &Node<H>) -> Fits<()> {
        let (kind, to) = self.home(n);
        let number = u16::try_from(n).map_err(|_| Full)?;
        let ins = match node {
            Node::Known(_) => return Ok(()),
            Node::Variable(variable) if kind == Type::Loose => Ins::VariableLoose {
                to,
                variable: *variable,
            },
            Node::Variable(variable) => Ins::Variable {
                to,
                variable: *variable,
                of: kind,
            },
            Node::Param(k) => Ins::Param { to, k: *k },
            Node::Result { call, output } => Ins::Result {
                to,
                call: *call,
                output: *output,
            },
            Node::Sender => Ins::Sender { to },
            Node::After(first, then) => {
                for arg in first.of(self.source.args) {
                    if let Arg::Node(n) = arg {
                        self.need(*n)?;
                    }
                }
                let a = self.input(*then, kind)?;
                if kind == Type::Loose {
                    Ins::CopyLoose { to, a }
                } else {
                    Ins::Copy { to, a }
                }
            }
            Node::Lane(of, lane) => Ins::Lane {
                to,
                a: self.input(*of, Type::Loose)?,
                lane: *lane,
            },
            Node::Sum(op, args) => return self.sum(*op, to, args),
            Node::Lazy(lazy, args) => return self.lazy(*lazy, kind, to, args),
            Node::Own(own, [a, b, _]) => Ins::Own {
                own: *own,
                to,
                a: self.input(*a, Type::Int)?,
                b: self.input(*b, Type::Int)?,
            },
            Node::Letters(_, [a, b, c], _) => Ins::Letters {
                node: number,
                a: self.input(*a, Type::Loose)?,
                b: self.input(*b, Type::Loose)?,
                c: self.input(*c, Type::Loose)?,
            },
            Node::Ask(_, _, span) | Node::AskText(_, _, span, _) => {
                let args = span.of(self.source.args);
                let asks_inside = args.iter().any(|arg| self.asks(*arg));
                if asks_inside {
                    self.emit(Ins::Clock)?;
                }
                let from = self.lay_out(n, args)?;
                let mut inputs = Vec::with_capacity(args.len());
                for (arg, to) in args.iter().zip(from..) {
                    if self.set_value(*arg).is_none() {
                        let of = self.type_of(*arg);
                        let a = self.input(*arg, of)?;
                        inputs.push(Ins::Input { to, a, of });
                    }
                }
                for input in inputs {
                    self.emit(input)?;
                }
                Ins::Ask {
                    node: number,
                    from,
                    count: u8::try_from(args.len()).map_err(|_| Full)?,
                    clock: !asks_inside,
                }
            }
            Node::Elsewhere(address, ..) => Ins::Elsewhere {
                node: number,
                actor: self.input(address.actor, Type::Symbol)?,
                component: self.input(address.component, Type::Symbol)?,
                hash: self.input(address.hash, Type::Symbol)?,
            },
        };
        self.emit(ins)
    }

    /// What an input always is, if it is set.
    fn set_value(&self, arg: Arg) -> Option<Value> {
        match arg {
            Arg::None => Some(Value::None),
            Arg::Literal(k) => Some(self.literal(k)),
            Arg::Node(n) => match self.source.nodes.get(n as usize)?.node {
                Node::Known(value) => Some(value),
                _ => None,
            },
        }
    }

    /// Cells in a row for the inputs of a question.
    fn lay_out(&mut self, n: u32, args: &[Arg]) -> Fits<u16> {
        if let Some(from) = self.laid_out.get(&n) {
            return Ok(*from);
        }
        let from = u16::try_from(self.loose.len()).map_err(|_| Full)?;
        for arg in args {
            let value = self.set_value(*arg).unwrap_or_default();
            new(&mut self.loose, value)?;
        }
        self.laid_out.insert(n, from);
        Ok(from)
    }

    /// Whether an input can be worked out without knowing if it is needed.
    fn in_vain(&self, arg: Arg) -> bool {
        let mut left = MOST_IN_VAIN;
        self.is_small(arg, &mut left)
    }

    /// `left`: so many values may still have to be worked out for it. Calls itself at most that deep.
    fn is_small(&self, arg: Arg, left: &mut usize) -> bool {
        let Arg::Node(n) = arg else {
            return true;
        };
        if self.state((n, self.home(n).0)) == There::Yes {
            return true;
        }
        if *left == 0 || self.quiet.get(n as usize) != Some(&true) {
            return false;
        }
        *left -= 1;
        let mut small = true;
        if let Some(priced) = self.source.nodes.get(n as usize) {
            priced.node.inputs(self.source.args, |arg| {
                small = small && self.is_small(arg, left)
            });
        }
        small
    }

    fn sum(&mut self, mut op: Sum, to: u16, args: &[Arg; 3]) -> Fits<()> {
        let [x, y, _] = *args;
        if matches!(op, Sum::Same | Sum::Different) {
            let loose = |arg| arg != Arg::None && self.type_of(arg) == Type::Loose;
            let symbol = |arg| arg == Arg::None || self.type_of(arg) == Type::Symbol;
            if loose(x) || loose(y) {
                let (a, b) = (self.input(x, Type::Loose)?, self.input(y, Type::Loose)?);
                self.emit(Ins::SameLoose { to, a, b })?;
                if op == Sum::Same {
                    return Ok(());
                }
                let (op, a, b, c) = (Sum::Not, to, to, to);
                return self.emit(Ins::Sum { op, to, a, b, c });
            }
            if symbol(x) && symbol(y) {
                op = if op == Sum::Same {
                    Sum::SameSymbol
                } else {
                    Sum::DifferentSymbol
                };
            }
        }
        let mut cells = [0; 3];
        for ((cell, arg), kind) in cells.iter_mut().zip(args).zip(op.takes()) {
            *cell = self.input(*arg, kind)?;
        }
        let [a, b, c] = cells;
        self.emit(Ins::Sum { op, to, a, b, c })
    }

    fn lazy(&mut self, lazy: Lazy, kind: Type, to: u16, args: &[Arg; 3]) -> Fits<()> {
        let [first, second, third] = *args;
        let into = |arg: Arg| {
            move |c: &mut Self| {
                let a = c.input(arg, kind)?;
                c.emit(match kind {
                    Type::Loose => Ins::CopyLoose { to, a },
                    _ => Ins::Copy { to, a },
                })
            }
        };
        if lazy == Lazy::Then {
            self.input(first, Type::Loose)?;
            return into(second)(self);
        }
        let a = self.input(first, Type::Flag)?;
        if lazy == Lazy::Select {
            return self.select(kind, to, a, second, third);
        }
        let op = match lazy {
            Lazy::And => Sum::Both,
            _ => Sum::Either,
        };
        if self.in_vain(second) {
            let b = self.input(second, Type::Flag)?;
            return self.emit(Ins::Sum { op, to, a, b, c: a });
        }
        // A number can lie in a flag's cell; what comes out is 0 or 1.
        self.emit(Ins::Sum {
            op,
            to,
            a,
            b: a,
            c: a,
        })?;
        let at = self.code.len();
        self.emit(Ins::Skip(0))?;
        let by = self.part(|c| {
            let b = c.input(second, Type::Flag)?;
            c.emit(Ins::Sum { op, to, a, b, c: a })
        })?;
        self.patch(
            at,
            match lazy {
                Lazy::Or => Ins::SkipIf { a, by },
                _ => Ins::SkipUnless { a, by },
            },
        );
        Ok(())
    }

    /// Of two sides, the quiet and small ones are always worked out.
    fn select(&mut self, kind: Type, to: u16, a: u16, yes: Arg, no: Arg) -> Fits<()> {
        let copy = |a: u16| match kind {
            Type::Loose => Ins::CopyLoose { to, a },
            _ => Ins::Copy { to, a },
        };
        let into = |arg: Arg| {
            move |c: &mut Self| {
                let a = c.input(arg, kind)?;
                c.emit(copy(a))
            }
        };
        let (yes_first, no_first) = (self.in_vain(yes), self.in_vain(no));
        if yes_first && no_first {
            let (b, c) = (self.input(yes, kind)?, self.input(no, kind)?);
            let op = Sum::Pick;
            return self.emit(match kind {
                Type::Loose => Ins::PickLoose { to, a, b, c },
                _ => Ins::Sum { op, to, a, b, c },
            });
        }
        if yes_first || no_first {
            into(if yes_first { yes } else { no })(self)?;
            let at = self.code.len();
            self.emit(Ins::Skip(0))?;
            let by = self.part(into(if yes_first { no } else { yes }))?;
            self.patch(
                at,
                if yes_first {
                    Ins::SkipIf { a, by }
                } else {
                    Ins::SkipUnless { a, by }
                },
            );
            return Ok(());
        }
        let at = self.code.len();
        self.emit(Ins::Skip(0))?;
        let by = self.part(into(yes))?;
        let end = self.code.len();
        self.emit(Ins::Skip(0))?;
        let other = self.part(into(no))?;
        self.patch(end, Ins::Skip(other));
        let by = by.checked_add(1).ok_or(Full)?;
        self.patch(at, Ins::SkipUnless { a, by });
        Ok(())
    }

    /// The cell that holds an input as this type.
    fn input(&mut self, arg: Arg, want: Type) -> Fits<u16> {
        let n = match arg {
            Arg::Node(n) => n,
            Arg::None if want == Type::Loose => {
                if let Some(cell) = self.nothing {
                    return Ok(cell);
                }
                let cell = new(&mut self.loose, Value::None)?;
                self.nothing = Some(cell);
                return Ok(cell);
            }
            Arg::Literal(k) if want == Type::Loose => {
                let value = self.literal(k);
                return new(&mut self.loose, value);
            }
            Arg::None => return self.set(0),
            Arg::Literal(k) => return self.set(self.literal(k).cell(want)),
        };
        self.need(n)?;
        let (have, a) = self.home(n);
        let reads_alike = match want {
            Type::Int => matches!(have, Type::Flag | Type::Symbol),
            Type::Flag => matches!(have, Type::Int | Type::Symbol),
            _ => false,
        };
        if have == want || reads_alike {
            return Ok(a);
        }
        // As `Value` has it: these read as 0.
        if want == Type::Real && have == Type::Symbol
            || want == Type::Symbol && matches!(have, Type::Real | Type::Flag)
        {
            return self.set(0);
        }
        let to = match self.turned.get(&(n, want)) {
            Some(to) => *to,
            None => {
                let to = self.new_cell(want)?;
                self.turned.insert((n, want), to);
                to
            }
        };
        if self.state((n, want)) == There::Yes {
            return Ok(to);
        }
        let sum = |op| Ins::Sum {
            op,
            to,
            a,
            b: a,
            c: a,
        };
        self.emit(match (have, want) {
            (Type::Loose, _) => Ins::Fix { to, a, of: want },
            (_, Type::Loose) => Ins::Loosen { to, a, of: have },
            (_, Type::Real) => sum(Sum::IntToReal),
            (_, Type::Int) => sum(Sum::RealToInt),
            (_, Type::Flag) => Ins::RealToFlag { to, a },
            (_, Type::Symbol) => Ins::IntToSymbol { to, a },
        })?;
        self.now_there((n, want));
        Ok(to)
    }
}

fn new<T>(cells: &mut Vec<T>, value: T) -> Fits<u16> {
    let cell = u16::try_from(cells.len()).map_err(|_| Full)?;
    cells.push(value);
    Ok(cell)
}
