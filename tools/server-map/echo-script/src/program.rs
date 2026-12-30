//! Reads a program and checks all of it, so that the running half meets nothing it can't handle.

use std::collections::hash_map::Entry;
use std::collections::{BTreeMap, HashMap, HashSet};
use std::fmt;

use crate::flat::{self, Block, Flat};
use crate::host::{ANYTHING, ActFn, AskFn, AskTextFn, Does, Host, Sources};
use crate::json::{self, Broken, Json};
use crate::limits::{Limits, price};
use crate::ops::{self, Lazy, Letters, Op, Own, Sum};
use crate::value::{Text, TextId, Value};

/// Inputs and outputs a function can have.
pub(crate) const PARAMS: usize = 12;
/// Calls to other scripts one script can have under way at the end of a frame.
pub(crate) const CALLS_OUT: usize = 16;
/// "The thread ends", as a step to go to.
pub(crate) const NOWHERE: u32 = u32::MAX;

const MOST_INPUTS: usize = 64;
const MOST_EXITS: usize = 256;
const MOST_PROBLEMS: usize = 20;
const MOST_MISSING: usize = 1000;
const HOUR_MS: i64 = 3_600_000;
const LANES: [&str; 4] = ["x", "y", "z", "w"];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ProblemKind {
    /// Over one of the limits.
    TooBig,
    NotJson,
    /// It asks for steps this server doesn't have.
    NeedsStep,
    /// Broken inside: a jump to nowhere, an unknown operator, a wrong input.
    BadScript,
}

/// Why a program was refused.
#[derive(Clone, Debug, PartialEq)]
pub struct Problem {
    pub kind: ProblemKind,
    /// One sentence that names the script and the step.
    pub text: String,
}

impl fmt::Display for Problem {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let code = match self.kind {
            ProblemKind::TooBig => "too_big",
            ProblemKind::NotJson => "not_json",
            ProblemKind::NeedsStep => "needs_step",
            ProblemKind::BadScript => "bad_script",
        };
        write!(f, "{code}: {}", self.text)
    }
}

impl std::error::Error for Problem {}

/// An input of a step or an operator.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) enum Arg {
    None,
    Literal(u32),
    Node(u32),
}

/// A row of inputs in `Program::args`.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Span {
    from: u32,
    count: u32,
}

impl Span {
    pub fn of(self, args: &[Arg]) -> &[Arg] {
        let from = self.from as usize;
        args.get(from..from + self.count as usize).unwrap_or(&[])
    }
}

/// Something a script can work out.
pub(crate) enum Node<H> {
    Known(Value),
    Variable(u16),
    Param(u8),
    Result {
        call: u16,
        output: u8,
    },
    Lane(Arg, u8),
    Sum(Sum, [Arg; 3]),
    Lazy(Lazy, [Arg; 3]),
    Own(Own, [Arg; 3]),
    Letters(Letters, [Arg; 3], TextId),
    Sender,
    Ask(AskFn<H>, u16, Span),
    AskText(AskTextFn<H>, u16, Span, TextId),
    /// First all of the row, then this one, whose value it has. Keeps questions in the file's order.
    After(Span, Arg),
    /// A variable of another script.
    Elsewhere(Address, Option<u8>, TextId),
}

impl<H> Node<H> {
    /// Only fetches something that lies ready. Looking twice is as cheap as keeping it.
    pub fn only_reads(&self) -> bool {
        matches!(
            self,
            Node::Variable(_)
                | Node::Known(_)
                | Node::Sender
                | Node::Param(_)
                | Node::Result { .. }
        )
    }

    pub fn inputs(&self, args: &[Arg], mut each: impl FnMut(Arg)) {
        match self {
            Node::Sum(_, inputs)
            | Node::Lazy(_, inputs)
            | Node::Own(_, inputs)
            | Node::Letters(_, inputs, _) => inputs.iter().for_each(|arg| each(*arg)),
            Node::Ask(_, _, span) | Node::AskText(_, _, span, _) => {
                span.of(args).iter().for_each(|arg| each(*arg));
            }
            Node::Elsewhere(a, ..) => [a.actor, a.component, a.hash].into_iter().for_each(each),
            Node::Lane(arg, _) => each(*arg),
            Node::After(first, then) => {
                first.of(args).iter().for_each(|arg| each(*arg));
                each(*then);
            }
            Node::Known(_)
            | Node::Variable(_)
            | Node::Param(_)
            | Node::Result { .. }
            | Node::Sender => {}
        }
    }
}

impl<H> Do<H> {
    /// Whether the step waits until it has got a thread for what it begins.
    fn begins_threads(&self) -> bool {
        matches!(
            self,
            Do::While(_) | Do::Repeat(_) | Do::For(_) | Do::Call { .. } | Do::Timeline(..)
        )
    }

    /// The inputs of a step that has several and keeps them itself, in the order in which `Frame::look` asks for them.
    fn own_inputs(&mut self) -> Vec<&mut Arg> {
        match self {
            Do::RandomDelay(low, high) => vec![low, high],
            Do::SetLanes(_, lanes) => lanes.iter_mut().collect(),
            Do::SetElsewhere(to, value) => {
                vec![value, &mut to.actor, &mut to.component, &mut to.hash]
            }
            Do::SetLanesElsewhere(to, lanes) => {
                let to = [&mut to.actor, &mut to.component, &mut to.hash];
                lanes.iter_mut().chain(to).collect()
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
            } => vec![object, component, event],
            _ => Vec::new(),
        }
    }
}

/// Something of another script: on which object, in which of its scripts, by which hash.
#[derive(Clone, Copy)]
pub(crate) struct Address {
    pub actor: Arg,
    pub component: Arg,
    pub hash: Arg,
}

pub(crate) struct Priced<H> {
    pub node: Node<H>,
    pub price: u32,
    /// Changes only when the script itself changes something: nobody has to look again before that.
    pub steady: bool,
    /// Used in more than one place, so one look may need it twice.
    pub shared: bool,
    /// Of a question to the server.
    pub reads: Sources,
}

pub(crate) enum Do<H> {
    Branch(Arg),
    Set(u16, Arg),
    SetLanes(u16, [Arg; 4]),
    SetElsewhere(Address, Arg),
    SetLanesElsewhere(Address, [Arg; 4]),
    Delay(Arg),
    RandomDelay(Arg, Arg),
    NextFrame,
    Until(Arg),
    WaitEvent {
        event: u64,
        actor: Arg,
        component: Arg,
    },
    While(Arg),
    Repeat(Arg),
    For(Arg),
    Fork,
    Join(Arg, u16),
    Toggle(u16),
    Shuffle(u16),
    Chance,
    Switch(Arg, Box<[(u64, u32)]>),
    Call {
        function: u16,
        call: u16,
        args: Span,
    },
    CallElsewhere {
        call: u16,
        to: Address,
        wait: Arg,
        args: Span,
    },
    Give(u8, Arg),
    /// Start and step of each clip, by start, and the end of the last one. Microseconds.
    Timeline(Box<[(i64, u32)]>, i64),
    SendHere {
        event: Arg,
        object: Arg,
        component: Arg,
    },
    Send {
        event: Arg,
        object: Arg,
        component: Arg,
    },
    End,
    Act {
        act: ActFn<H>,
        row: u16,
        args: Span,
        price: u32,
        tells: Option<usize>,
        reads: Sources,
    },
    /// A step the server lacks, in a program loaded with `allow_missing_steps`.
    Skip,
}

pub(crate) struct Step<H> {
    pub what: Do<H>,
    /// How to work out its inputs in one go. None: value by value, or it has none that need work.
    pub inputs: Option<Block>,
    pub next: Box<[u32]>,
    pub id: Box<str>,
    pub name: Box<str>,
}

#[derive(Clone, Copy, PartialEq)]
pub(crate) enum On {
    Init,
    Start,
    Event(u64),
}

pub(crate) struct Start {
    pub on: On,
    pub step: u32,
    pub actor: Arg,
    pub component: Arg,
    pub gate: Arg,
    /// So many of its threads at once.
    pub limit: u32,
    /// `limit` counts every thread this start ever began.
    pub once: bool,
}

/// How many values of a condition are looked at for the senders it lets through.
const SENDER_LOOKS: u32 = 64;

/// What a script does about one event.
#[derive(Default)]
pub(crate) struct Listener {
    pub starts: Vec<u16>,
    /// Only events from one of these can begin a start: their conditions compare the sender with them. None: any event.
    pub senders: Option<Vec<u64>>,
    /// A `WaitForEvent` waits for it.
    pub waits: bool,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) enum Kind {
    Int,
    Real,
    Flag,
    Symbol,
    Text(TextId),
    Vector,
}

pub(crate) struct Variable {
    pub name: Box<str>,
    pub hash: u64,
    pub kind: Kind,
}

pub(crate) struct Function {
    pub hashes: [u64; 2],
    pub step: u32,
}

/// A script, read and checked. Every object that carries it shares one; see [`Map`](crate::Map) for running it.
pub struct Program<H> {
    pub(crate) name: Box<str>,
    pub(crate) threads: usize,
    /// `threads`, and spare ones for what loops, calls and timelines begin when all are taken. Without them, a script
    /// whose threads all wait to begin something would never go on.
    pub(crate) seats: usize,
    pub(crate) variables: Box<[Variable]>,
    /// The variables' start values.
    pub(crate) values: Box<[Value]>,
    pub(crate) starts: Box<[Start]>,
    /// By event.
    listeners: Box<[(u64, Listener)]>,
    pub(crate) functions: Box<[Function]>,
    pub(crate) steps: Box<[Step<H>]>,
    pub(crate) nodes: Box<[Priced<H>]>,
    pub(crate) flat: Flat,
    literals: Box<[Value]>,
    args: Box<[Arg]>,
    pub(crate) counters: usize,
    pub(crate) calls: usize,
    pub(crate) calls_out: usize,
    /// The texts of literals and variables, with room for those of operators and answers.
    pub(crate) texts: Box<[Text]>,
    /// Which of a function's inputs and outputs can be a text, and which place among those it has.
    text_params: [Option<u8>; PARAMS],
    /// So many of a function's inputs and outputs does anybody read.
    pub(crate) params: usize,
    missing: Vec<String>,
    not_here: Vec<&'static str>,
}

/// Whose inputs or outputs a text is kept for.
#[derive(Clone, Copy)]
pub(crate) enum Keeper {
    Body(u16),
    Call(u16),
    CallOut(usize),
}

impl<H: Host> Program<H> {
    /// Reads a program, written as in FORMAT.md. On refusal, everything that is wrong with it: at most 20 problems, but all
    /// the steps this server lacks.
    pub fn load(text: &str, limits: &Limits) -> Result<Program<H>, Vec<Problem>> {
        let refuse = |kind, text: String| Err(vec![Problem { kind, text }]);
        if text.len() > limits.program_bytes {
            return refuse(
                ProblemKind::TooBig,
                format!("a program of {} bytes", text.len()),
            );
        }
        let json = match json::parse(text) {
            Ok(json) => json,
            Err(Broken::TooBig(what)) => {
                return refuse(
                    ProblemKind::TooBig,
                    format!("a program with too much {what}"),
                );
            }
            Err(Broken::At(at, why)) => {
                return refuse(ProblemKind::NotJson, format!("at byte {at}: {why}"));
            }
        };
        Loader::new(&json, limits).program()
    }
}

impl<H> Program<H> {
    pub fn name(&self) -> &str {
        &self.name
    }

    /// The steps and questions the server lacks and where they are, the first 1,000. Empty unless the program was loaded
    /// with `allow_missing_steps`.
    pub fn missing_steps(&self) -> &[String] {
        &self.missing
    }

    /// The steps and questions this server leaves to others (see
    /// [`HostStep::not_here`](crate::HostStep::not_here)).
    pub fn not_here(&self) -> &[&'static str] {
        &self.not_here
    }

    /// What the script does about this event.
    pub(crate) fn listener(&self, event: u64) -> Option<&Listener> {
        let k = self.listeners.binary_search_by_key(&event, |l| l.0).ok()?;
        self.listeners.get(k).map(|l| &l.1)
    }

    pub(crate) fn events(&self) -> impl Iterator<Item = (u64, &Listener)> {
        self.listeners.iter().map(|(event, listener)| (*event, listener))
    }

    pub(crate) fn node(&self, n: u16) -> Option<&Node<H>> {
        self.nodes.get(usize::from(n)).map(|n| &n.node)
    }

    /// Under how many names events and other scripts find a running copy.
    pub(crate) fn names(&self) -> usize {
        let functions = self
            .functions
            .iter()
            .flat_map(|f| f.hashes)
            .filter(|h| *h != 0)
            .count();
        // A function is listed twice: for its object, and for calls that name none.
        let senders = |l: &(u64, Listener)| l.1.senders.as_ref().map_or(1, Vec::len);
        self.listeners.iter().map(senders).sum::<usize>() + self.variables.iter().filter(|v| v.hash != 0).count() + 2 * functions
    }

    /// Everything one running copy holds.
    pub fn running_bytes(&self, limits: &Limits) -> usize {
        crate::run::Script::bytes(self, limits)
    }

    pub(crate) fn literal(&self, k: u32) -> Value {
        self.literals.get(k as usize).copied().unwrap_or_default()
    }

    pub(crate) fn args(&self, span: Span) -> &[Arg] {
        span.of(&self.args)
    }

    /// Where a text passed as parameter `k` is kept.
    pub(crate) fn text_place(&self, keeper: Keeper, k: usize) -> Option<TextId> {
        let lane = usize::from((*self.text_params.get(k)?)?);
        // Those of the bodies come last: a script keeps no more of them than it had bodies at once.
        let row = match keeper {
            Keeper::Call(c) => usize::from(c),
            Keeper::CallOut(n) => self.calls + n,
            Keeper::Body(b) => self.calls + self.calls_out + usize::from(b),
        };
        Some(TextId(
            (self.texts.len() + row * self.text_lanes() + lane) as u32,
        ))
    }

    fn text_lanes(&self) -> usize {
        self.text_params.iter().flatten().count()
    }

    pub(crate) fn texts_running(&self) -> usize {
        self.texts.len() + (self.seats + self.calls + self.calls_out) * self.text_lanes()
    }
}

struct Loader<'a, H> {
    json: &'a Json<'a>,
    limits: &'a Limits,
    name: String,
    host: HashMap<(&'static str, &'static str), usize>,
    /// How many there are. Looking the list up for each step would let a file with many keys take seconds.
    steps: usize,
    problems: Vec<Problem>,
    missing: Vec<String>,
    not_here: Vec<&'static str>,
    literals: Vec<Value>,
    texts: Vec<Text>,
    args: Vec<Arg>,
    nodes: Vec<Priced<H>>,
    /// For each value of the file the node that stands for it: the first of several equal ones.
    same: Vec<u32>,
    /// The nodes so far, by what they work out.
    known: HashMap<Vec<u64>, u32>,
    depths: Vec<u16>,
    /// Which of them ask the server or draw a number.
    loud: Vec<bool>,
    /// The call step with this id, by its number among the calls.
    call_ids: HashMap<&'a str, u16>,
    /// Those of them that call other scripts.
    outside: HashSet<u16>,
    counters: u16,
    calls: u16,
}

type Inputs<'a> = Option<&'a Json<'a>>;

/// Names from a file go into the host's log: short, and without control characters.
pub(crate) fn plain(name: &str) -> String {
    name.chars().filter(|c| !c.is_control()).take(64).collect()
}

fn text_or(json: &Json, key: &str, other: &str) -> String {
    json.get(key)
        .and_then(Json::text)
        .map_or(other.to_string(), plain)
}

fn index(json: Option<&Json>, below: usize) -> Option<usize> {
    json.and_then(Json::whole)
        .and_then(|n| usize::try_from(n).ok())
        .filter(|n| *n < below)
}

impl<'a, H: Host> Loader<'a, H> {
    fn new(json: &'a Json<'a>, limits: &'a Limits) -> Self {
        let host = H::steps()
            .iter()
            .enumerate()
            .map(|(k, s)| ((s.name, s.output), k))
            .collect();
        Loader {
            json,
            limits,
            name: text_or(json, "name", "?"),
            host,
            steps: json.get("steps").map_or(0, |s| s.list().len()),
            problems: Vec::new(),
            missing: Vec::new(),
            not_here: Vec::new(),
            literals: Vec::new(),
            texts: Vec::new(),
            args: Vec::new(),
            nodes: Vec::new(),
            same: Vec::new(),
            known: HashMap::new(),
            depths: Vec::new(),
            loud: Vec::new(),
            call_ids: HashMap::new(),
            outside: HashSet::new(),
            counters: 0,
            calls: 0,
        }
    }

    fn list(&self, key: &str) -> &'a [Json<'a>] {
        self.json.get(key).map_or(&[], Json::list)
    }

    fn problem(&mut self, kind: ProblemKind, what: impl fmt::Display) {
        if self.problems.len() < MOST_PROBLEMS {
            self.problems.push(Problem {
                kind,
                text: format!("script '{}': {what}", self.name),
            });
        }
    }

    fn bad(&mut self, what: impl fmt::Display) {
        self.problem(ProblemKind::BadScript, what);
    }

    /// A list or a row of inputs that is something else. Read as empty, it would leave out a part without a word.
    fn wrong_shape(&self) -> Option<String> {
        let wrong = |json: &Json, lists: &[&'static str], object: &'static str| {
            let no_list = lists
                .iter()
                .find(|k| !matches!(json.get(k), None | Some(Json::List(_))));
            let no_object = !matches!(json.get(object), None | Some(Json::Object(_)));
            no_list.copied().or(no_object.then_some(object))
        };
        if let Some(key) = wrong(
            self.json,
            &["vars", "starts", "functions", "steps", "values"],
            "",
        ) {
            return Some(format!("'{key}' isn't a list"));
        }
        for (what, lists) in [
            ("steps", &["next", "cases", "clips"][..]),
            ("functions", &["params"]),
            ("vars", &["starts"]),
        ] {
            for (k, row) in self.list(what).iter().enumerate() {
                if !matches!(row, Json::Object(_)) {
                    return Some(format!("row {k} of '{what}' isn't an object"));
                }
                if let Some(key) = wrong(row, lists, "in") {
                    return Some(format!("'{key}' in row {k} of '{what}' has the wrong type"));
                }
            }
        }
        let inputs = |v: &'a Json<'a>| {
            v.at(if v.at(0).and_then(Json::text) == Some("ask") {
                3
            } else {
                2
            })
        };
        let has_inputs = |v: &Json| matches!(v.at(0).and_then(Json::text), Some("ask" | "op"));
        let mut values = self.list("values").iter();
        let bad = values
            .position(|v| has_inputs(v) && !matches!(inputs(v), None | Some(Json::Object(_))))?;
        Some(format!("the inputs of value {bad} aren't an object"))
    }

    fn program(mut self) -> Result<Program<H>, Vec<Problem>> {
        if self.json.get("program").and_then(Json::whole) != Some(1) {
            self.bad("isn't a program of version 1");
            return Err(self.problems);
        }
        if let Some(what) = self.wrong_shape() {
            self.bad(what);
            return Err(self.problems);
        }
        let threads = match self.json.get("threads") {
            None => 8,
            Some(n) => index(Some(n), usize::MAX).unwrap_or(0),
        };
        let sizes = [
            ("steps", self.list("steps").len(), 0, self.limits.steps),
            ("values", self.list("values").len(), 0, self.limits.values),
            ("variables", self.list("vars").len(), 0, 4096),
            ("starts", self.list("starts").len(), 0, 1024),
            ("functions", self.list("functions").len(), 0, 1024),
            ("threads", threads, 1, self.limits.threads),
        ];
        for (what, n, least, most) in sizes {
            if n < least || n > most.min(usize::from(u16::MAX)) {
                self.problem(
                    ProblemKind::TooBig,
                    format_args!("{n} {what}, {least} to {most} are allowed"),
                );
            }
        }
        if !self.problems.is_empty() {
            return Err(self.problems);
        }

        let (variables, values) = self.variables();
        self.find_calls();
        for (k, json) in self.list("values").iter().enumerate() {
            self.node(k, json, &variables);
        }
        let functions = self.functions();
        let mut steps: Vec<Step<H>> = self
            .list("steps")
            .iter()
            .filter_map(|s| self.step(s, &variables, functions.len()))
            .collect();
        let starts = self.starts();
        if !self.missing.is_empty() && !self.limits.allow_missing_steps {
            let text = format!(
                "script '{}' needs what this server lacks: {}",
                self.name,
                self.missing.join("; ")
            );
            self.problems.insert(
                0,
                Problem {
                    kind: ProblemKind::NeedsStep,
                    text,
                },
            );
        }
        if !self.problems.is_empty() {
            return Err(self.problems);
        }
        self.find_shared(&steps, &starts);

        let mut listeners: BTreeMap<u64, Listener> = BTreeMap::new();
        for (k, start) in starts.iter().enumerate() {
            if let On::Event(event) = start.on {
                listeners.entry(event).or_default().starts.push(k as u16);
            }
        }
        for step in &steps {
            if let Do::WaitEvent { event, .. } = step.what {
                listeners.entry(event).or_default().waits = true;
            }
        }
        for listener in listeners.values_mut().filter(|l| !l.waits) {
            listener.senders = self.senders_of(&listener.starts, &starts);
        }
        let calls_out = steps
            .iter()
            .any(|s| matches!(s.what, Do::CallElsewhere { .. }));
        let params = self.nodes.iter().map(|n| match n.node {
            Node::Param(k) | Node::Result { output: k, .. } => usize::from(k) + 1,
            _ => 0,
        });
        // Another script may read what a function here gives.
        let given = steps.iter().map(|s| match s.what {
            Do::Give(k, _) => usize::from(k) + 1,
            _ => 0,
        });
        let params = params.chain(given).max().unwrap_or(0);
        let source = flat::Source {
            nodes: &self.nodes,
            literals: &self.literals,
            args: &self.args,
            variables: &variables,
        };
        let begin_more = steps.iter().filter(|s| s.what.begins_threads()).count();
        let flat = flat::compile(source, &mut steps);
        let program = Program {
            flat,
            params,
            text_params: self.text_params(&steps, &variables),
            name: self.name.as_str().into(),
            threads,
            seats: threads + begin_more.min(usize::from(self.limits.nesting)),
            variables: variables.into(),
            values: values.into(),
            starts: starts.into(),
            listeners: listeners.into_iter().collect(),
            functions: functions.into(),
            steps: steps.into(),
            nodes: self.nodes.into(),
            literals: self.literals.into(),
            args: self.args.into(),
            counters: usize::from(self.counters),
            calls: usize::from(self.calls),
            calls_out: if calls_out { CALLS_OUT } else { 0 },
            texts: self.texts.into(),
            missing: self.missing,
            not_here: self.not_here,
        };
        let bytes = program.running_bytes(self.limits);
        if bytes > self.limits.script_bytes {
            let text = format!(
                "script '{}' needs {bytes} bytes while running, {} are allowed",
                program.name, self.limits.script_bytes
            );
            return Err(vec![Problem {
                kind: ProblemKind::TooBig,
                text,
            }]);
        }
        Ok(program)
    }

    /// Marks the nodes that more than one other or step uses. What nobody uses any more doesn't count.
    fn find_shared(&mut self, steps: &[Step<H>], starts: &[Start]) {
        let mut uses = vec![0u8; self.nodes.len()];
        let mut add = |arg: Arg| {
            if let Arg::Node(n) = arg {
                if let Some(count) = uses.get_mut(n as usize) {
                    *count = count.saturating_add(1);
                }
            }
        };
        for step in steps {
            flat::inputs_of(&step.what, &self.args)
                .into_iter()
                .for_each(&mut add);
        }
        for start in starts {
            [start.actor, start.component, start.gate]
                .into_iter()
                .for_each(&mut add);
        }
        // A node uses only nodes before it.
        for n in (0..self.nodes.len()).rev() {
            let count = uses.get(n).copied().unwrap_or(0);
            if let Some(node) = self.nodes.get_mut(n).filter(|_| count > 0) {
                node.shared = count > 1;
                node.node.inputs(&self.args, |arg| {
                    if let Arg::Node(n) = arg {
                        if let Some(count) = uses.get_mut(n as usize) {
                            *count = count.saturating_add(1);
                        }
                    }
                });
            }
        }
    }

    fn new_text(&mut self, text: Text) -> TextId {
        self.texts.push(text);
        TextId(self.texts.len() as u32 - 1)
    }

    fn literal(&mut self, value: Value) -> Arg {
        self.literals.push(value);
        Arg::Literal(self.literals.len() as u32 - 1)
    }

    fn span(&mut self, args: impl IntoIterator<Item = Arg>) -> Span {
        let from = self.args.len();
        self.args.extend(args);
        Span {
            from: from as u32,
            count: (self.args.len() - from) as u32,
        }
    }

    fn variables(&mut self) -> (Vec<Variable>, Vec<Value>) {
        let mut variables = Vec::new();
        let mut values = Vec::new();
        for v in self.list("vars") {
            let name = text_or(v, "name", "?");
            let bits = |j: &Json| j.bits();
            let start = v.get("start");
            let (kind, value) = match v.get("type").and_then(Json::text).unwrap_or("") {
                "string" => {
                    let id = self.new_text(Text::new(start.and_then(Json::text).unwrap_or("")));
                    (Kind::Text(id), Some(Value::Text(id)))
                }
                "real2" | "real3" | "real4" | "rotation" => {
                    let mut lanes = [0.0; 4];
                    let words = v.get("starts").map_or(&[][..], Json::list);
                    // Each word holds two reals, the first in its low half.
                    for (pair, word) in lanes.chunks_mut(2).zip(words) {
                        let word = bits(word).unwrap_or(0);
                        for (lane, half) in pair.iter_mut().zip([word, word >> 32]) {
                            *lane = f32::from_bits(half as u32);
                        }
                    }
                    (
                        Kind::Vector,
                        words
                            .iter()
                            .all(|w| bits(w).is_some())
                            .then_some(Value::Vector(lanes)),
                    )
                }
                kind => {
                    let bits = start.map_or(Some(0), bits);
                    match kind {
                        "int" => (Kind::Int, bits.map(|b| Value::Int(b as i32))),
                        "real" => (
                            Kind::Real,
                            bits.map(|b| Value::Real(f32::from_bits(b as u32))),
                        ),
                        "flag" | "bool" => (Kind::Flag, bits.map(|b| Value::Flag(b != 0))),
                        "symbol" | "actor" => (Kind::Symbol, bits.map(Value::Symbol)),
                        _ => {
                            self.bad(format_args!("the variable '{name}' has an unknown type"));
                            (Kind::Int, Some(Value::Int(0)))
                        }
                    }
                }
            };
            if value.is_none() {
                self.bad(format_args!(
                    "the variable '{name}' doesn't start with 16 hex digits"
                ));
            }
            let hash = self.name_hash(v, "hash");
            variables.push(Variable {
                name: name.into(),
                hash,
                kind,
            });
            values.push(value.unwrap_or_default());
        }
        (variables, values)
    }

    /// The hash by which other scripts find a variable or function. 0: they can't. Older files write that as "0".
    fn name_hash(&mut self, named: &Json, key: &str) -> u64 {
        let Some(written) = named.get(key).filter(|j| j.text() != Some("0")) else {
            return 0;
        };
        written.hash().unwrap_or_else(|| {
            self.bad(format_args!(
                "the {key} of '{}' isn't 16 hex digits",
                text_or(named, "name", "?")
            ));
            0
        })
    }

    /// Steps are named by their ids in values and messages, so each must be there once.
    fn find_calls(&mut self) {
        let mut ids = HashSet::new();
        for step in self.list("steps") {
            let id = step.get("id").and_then(Json::text).unwrap_or("");
            if !ids.insert(id) {
                self.bad(format_args!("two steps have the id '{}'", plain(id)));
            }
            let what = step.get("do").and_then(Json::text);
            if let Some("CallFunction" | "CallExternalFunction") = what {
                let call = self.call_ids.len() as u16;
                self.call_ids.insert(id, call);
                if what == Some("CallExternalFunction") {
                    self.outside.insert(call);
                }
            }
        }
    }

    fn functions(&mut self) -> Vec<Function> {
        let steps = self.list("steps").len();
        let mut functions = Vec::new();
        for f in self.list("functions") {
            if f.get("params").is_some_and(|p| p.list().len() > PARAMS) {
                self.bad(format_args!(
                    "the function '{}' has more than {PARAMS} inputs",
                    text_or(f, "name", "?")
                ));
            }
            let step = f
                .get("step")
                .and_then(|s| target(s, steps))
                .unwrap_or_else(|| {
                    self.bad(format_args!(
                        "the function '{}' starts nowhere",
                        text_or(f, "name", "?")
                    ));
                    NOWHERE
                });
            functions.push(Function {
                hashes: [self.name_hash(f, "hash"), self.name_hash(f, "alias")],
                step,
            });
        }
        functions
    }

    fn starts(&mut self) -> Vec<Start> {
        let steps = self.list("steps").len();
        let mut starts = Vec::new();
        for (k, s) in self.list("starts").iter().enumerate() {
            match self.start(s, steps) {
                Ok(start) => starts.push(start),
                Err(why) => self.bad(format_args!("start {k}: {why}")),
            }
        }
        starts
    }

    fn start(&mut self, s: &Json, steps: usize) -> Result<Start, String> {
        let on = match s.get("on").and_then(Json::text) {
            Some("init") => On::Init,
            Some("start") => On::Start,
            Some("event") => On::Event(s.get("event").and_then(Json::hash).ok_or("no event")?),
            _ => return Err("'on' is init, start or event".into()),
        };
        let step = s
            .get("step")
            .and_then(|x| target(x, steps))
            .filter(|x| *x != NOWHERE)
            .ok_or("leads nowhere")?;
        let limit = match self.set_value(s.get("limit"))? {
            None => u32::MAX,
            Some(Value::Int(n)) => n.max(0) as u32,
            Some(_) => return Err("the limit is a whole number".into()),
        };
        let once = match self.set_value(s.get("once"))? {
            None => false,
            Some(Value::Flag(once)) => once,
            Some(_) => return Err("'once' is true or false".into()),
        };
        let nodes = self.same.len();
        Ok(Start {
            on,
            step,
            actor: self.filter(s.get("actor"))?,
            component: self.filter(s.get("component"))?,
            gate: self.arg(s.get("shouldexecute"), nodes)?,
            limit,
            once,
        })
    }

    /// An input that can't be worked out while the script runs.
    fn set_value(&mut self, json: Option<&Json>) -> Result<Option<Value>, String> {
        Ok(match self.arg(json, 0)? {
            Arg::Literal(k) => Some(self.literals.get(k as usize).copied().unwrap_or_default()),
            _ => None,
        })
    }

    /// An input for which a set value of all bits means "anybody".
    fn filter(&mut self, json: Option<&Json>) -> Result<Arg, String> {
        Ok(match self.arg(json, self.same.len())? {
            Arg::Literal(k)
                if self
                    .literals
                    .get(k as usize)
                    .is_none_or(|v| v.symbol() == u64::MAX) =>
            {
                Arg::None
            }
            arg => arg,
        })
    }

    /// One input. It may use only nodes before number `below`: no circles, and each one's depth is known by then.
    fn arg(&mut self, json: Option<&Json>, below: usize) -> Result<Arg, String> {
        let (kind, v) = match json {
            None | Some(Json::Null) => return Ok(Arg::None),
            Some(json) => match json.object() {
                [(kind, value)] => (kind.as_ref(), value),
                _ => return Err("an input has one kind and one value".into()),
            },
        };
        let real = |j: &Json| j.number().map(|n| n as f32).filter(|r| r.is_finite());
        let value = match kind {
            "x" => {
                let n = index(Some(v), below)
                    .ok_or("a value is used that isn't there, or before it exists")?;
                return Ok(self.node_of(n));
            }
            "i" => Value::Int(
                v.whole()
                    .and_then(|n| i32::try_from(n).ok())
                    .ok_or("a whole number was expected")?,
            ),
            "r" => Value::Real(real(v).ok_or("a number was expected")?),
            "b" => match v {
                Json::Flag(b) => Value::Flag(*b),
                _ => return Err("true or false was expected".into()),
            },
            "s" | "a" => Value::Symbol(v.hash().ok_or("16 hex digits were expected")?),
            "t" => {
                let text = v
                    .text()
                    .filter(|t| t.len() <= Text::MAX)
                    .ok_or("a text of at most 63 bytes was expected")?;
                Value::Text(self.new_text(Text::new(text)))
            }
            "v" => {
                let mut lanes = [0.0; 4];
                let numbers = v.list();
                if !(2..=4).contains(&numbers.len()) {
                    return Err("2 to 4 numbers were expected".into());
                }
                for (lane, n) in lanes.iter_mut().zip(numbers) {
                    *lane = real(n).ok_or("a number was expected")?;
                }
                Value::Vector(lanes)
            }
            other => return Err(format!("an unknown kind of input '{}'", plain(other))),
        };
        Ok(self.literal(value))
    }

    fn node_of(&self, value: usize) -> Arg {
        self.same.get(value).map_or(Arg::None, |n| Arg::Node(*n))
    }

    /// An input that is the same whenever somebody looks.
    fn fixed(&self, arg: Arg) -> Option<Value> {
        match arg {
            Arg::None => Some(Value::None),
            Arg::Literal(k) => self.literals.get(k as usize).copied(),
            Arg::Node(n) => match self.nodes.get(n as usize)?.node {
                Node::Known(value) => Some(value),
                _ => None,
            },
        }
    }

    /// Works out now what will always be the same, or finds the node that gives the same already.
    fn simplest(&mut self, node: Node<H>) -> Result<Node<H>, u32> {
        let chosen = match &node {
            Node::Sum(op, args) => {
                let [a, b, c] = args.map(|arg| self.fixed(arg));
                if let (Some(a), Some(b), Some(c)) = (a, b, c) {
                    return Ok(Node::Known(ops::sum(*op, a, b, c)));
                }
                None
            }
            Node::Lazy(lazy, [first, yes, no]) => match (lazy, self.fixed(*first)) {
                (Lazy::And, Some(first)) if !first.flag() => {
                    return Ok(Node::Known(Value::Flag(false)));
                }
                (Lazy::Or, Some(first)) if first.flag() => {
                    return Ok(Node::Known(Value::Flag(true)));
                }
                (Lazy::Select, Some(first)) => Some(if first.flag() { *yes } else { *no }),
                (Lazy::Then, Some(_)) => Some(*yes),
                _ => None,
            },
            _ => None,
        };
        if let Some(chosen) = chosen {
            return match (chosen, self.fixed(chosen)) {
                (_, Some(value)) => Ok(Node::Known(value)),
                (Arg::Node(n), None) => Err(n),
                _ => Ok(node),
            };
        }
        match self.key(&node) {
            Some(key) => match self.known.entry(key) {
                Entry::Occupied(there) => Err(*there.get()),
                Entry::Vacant(place) => {
                    place.insert(self.nodes.len() as u32);
                    Ok(node)
                }
            },
            None => Ok(node),
        }
    }

    /// What a node works out. Two with the same key give the same within one look. None: it may not.
    fn key(&self, node: &Node<H>) -> Option<Vec<u64>> {
        let (mut key, inputs) = match node {
            Node::Known(_) | Node::Own(Own::Random, _) | Node::After(..) => return None,
            Node::Variable(v) => (vec![1, u64::from(*v)], [Arg::None; 3]),
            Node::Param(k) => (vec![2, u64::from(*k)], [Arg::None; 3]),
            Node::Result { call, output } => (
                vec![3, u64::from(*call), u64::from(*output)],
                [Arg::None; 3],
            ),
            Node::Lane(of, lane) => (vec![4, u64::from(*lane)], [*of, Arg::None, Arg::None]),
            Node::Sum(op, args) => (vec![5, *op as u64], *args),
            Node::Lazy(op, args) => (vec![6, *op as u64], *args),
            Node::Own(op, args) => (vec![7, *op as u64], *args),
            Node::Letters(op, args, _) => (vec![8, *op as u64], *args),
            Node::Sender => (vec![9], [Arg::None; 3]),
            Node::Ask(_, row, _) => (vec![10, u64::from(*row)], [Arg::None; 3]),
            Node::AskText(_, row, ..) => (vec![11, u64::from(*row)], [Arg::None; 3]),
            Node::Elsewhere(a, lane, text) => (
                vec![12, lane.map_or(9, u64::from), u64::from(text.0 == u32::MAX)],
                [a.actor, a.component, a.hash],
            ),
        };
        let mut add = |arg| match arg {
            Arg::None => key.push(0),
            Arg::Node(n) => key.extend([1, u64::from(n)]),
            Arg::Literal(k) => match self.literals.get(k as usize).copied().unwrap_or_default() {
                Value::Text(id) => key.extend([2, u64::from(id.0)]),
                Value::Vector([x, y, z, w]) => {
                    let pair =
                        |a: f32, b: f32| u64::from(a.to_bits()) << 32 | u64::from(b.to_bits());
                    key.extend([3, pair(x, y), pair(z, w)]);
                }
                Value::None => key.push(4),
                Value::Int(i) => key.extend([5, u64::from(i as u32)]),
                Value::Real(r) => key.extend([6, u64::from(r.to_bits())]),
                Value::Flag(b) => key.extend([7, u64::from(b)]),
                Value::Symbol(s) => key.extend([8, s]),
            },
        };
        match node {
            Node::Ask(..) | Node::AskText(..) => node.inputs(&self.args, add),
            _ => inputs.into_iter().for_each(&mut add),
        }
        Some(key)
    }

    fn input(&mut self, inputs: Inputs, name: &str) -> Result<Arg, String> {
        self.arg(inputs.and_then(|i| i.get(name)), self.same.len())
            .map_err(|why| format!("input '{name}': {why}"))
    }

    fn lanes(&mut self, inputs: Inputs, name: &str) -> Result<Option<[Arg; 4]>, String> {
        let mut lanes = [Arg::None; 4];
        for (lane, letter) in lanes.iter_mut().zip(LANES) {
            *lane = self.input(inputs, &format!("{name}.{letter}"))?;
        }
        Ok(lanes.iter().any(|l| *l != Arg::None).then_some(lanes))
    }

    /// Notes inputs with a meaning that nobody here understands. One left at "nothing" is no loss.
    fn note_unknown(&mut self, name: &str, inputs: Inputs, known: &[&str], at: &str) {
        for (input, value) in inputs.map_or(&[][..], Json::object) {
            let idle = matches!(value, Json::Null)
                || matches!(value.get("b"), Some(Json::Flag(false)))
                || ["s", "a"]
                    .iter()
                    .any(|k| value.get(k).and_then(Json::hash) == Some(u64::MAX));
            if !known.contains(&input.as_ref()) && !idle {
                self.lacks(format!(
                    "{} with its input '{}' set ({at})",
                    plain(name),
                    plain(input)
                ));
            }
        }
    }

    /// The fixed answer of a step this server leaves to others.
    fn not_here(&mut self, name: &str, output: &str) -> Option<Value> {
        let step = H::steps().get(*self.host.get(&(name, output))?)?;
        let Does::NotHere(answer) = step.does else {
            return None;
        };
        if !self.not_here.contains(&step.name) {
            self.not_here.push(step.name);
        }
        Some(answer)
    }

    /// The host's step and its inputs in the host's order.
    fn host_step(
        &mut self,
        name: &str,
        output: &str,
        inputs: Inputs,
        at: &str,
    ) -> Result<Option<(usize, Span)>, String> {
        let Some(&row) = self.host.get(&(name, output)) else {
            let dot = if output.is_empty() { "" } else { "." };
            self.lacks(format!("{}{dot}{} ({at})", plain(name), plain(output)));
            return Ok(None);
        };
        let known = H::steps().get(row).map_or(&[][..], |s| s.inputs);
        if known.len() > MOST_INPUTS {
            return Err(format!(
                "the server's step has more than {MOST_INPUTS} inputs"
            ));
        }
        self.note_unknown(name, inputs, known, at);
        let mut args = Vec::with_capacity(known.len());
        for input in known {
            args.push(self.input(inputs, input)?);
        }
        self.in_the_files_order(inputs, args.iter_mut());
        Ok(Some((row, self.span_of_set(args))))
    }

    fn is_loud(&self, arg: Arg) -> bool {
        matches!(arg, Arg::Node(n) if self.loud.get(n as usize) == Some(&true))
    }

    /// Sees to it that inputs which ask the server or draw a number do so in the order in which the file has them, as in
    /// the game: the first of `args` that does waits for all of them.
    fn in_the_files_order<'b>(
        &mut self,
        inputs: Inputs,
        args: impl IntoIterator<Item = &'b mut Arg>,
    ) {
        let mut args = args.into_iter().filter(|arg| self.is_loud(**arg));
        let Some(place) = args.next() else {
            return;
        };
        let mut asked = vec![*place];
        for arg in args {
            if !asked.contains(arg) {
                asked.push(*arg);
            }
        }
        if asked.len() < 2 {
            return;
        }
        let mut written = Vec::with_capacity(asked.len());
        for (_, value) in inputs.iter().flat_map(|i| i.object()) {
            let Some(k) = index(value.get("x"), self.same.len()) else {
                continue;
            };
            let arg = self.node_of(k);
            if asked.contains(&arg) && !written.contains(&arg) {
                written.push(arg);
            }
        }
        if written != asked {
            let node = Node::After(self.span(written), *place);
            *place = Arg::Node(self.nodes.len() as u32);
            self.add(node, price::VALUE);
        }
    }

    /// Notes something the server lacks. The list goes into a log, so even a huge program can't make it endless.
    fn lacks(&mut self, what: String) {
        match self.missing.len() {
            MOST_MISSING => self.missing.push("and more".into()),
            n if n < MOST_MISSING => self.missing.push(what),
            _ => {}
        }
    }

    /// Leaves out what isn't set at the end: a missing input reads as nothing anyway, and rows of them fill the memory.
    fn span_of_set(&mut self, mut args: Vec<Arg>) -> Span {
        while args.last() == Some(&Arg::None) {
            args.pop();
        }
        self.span(args)
    }

    fn node(&mut self, k: usize, json: &Json, variables: &[Variable]) {
        let (node, price) = self.read_node(json, k, variables).unwrap_or_else(|why| {
            self.bad(format_args!("value {k}: {why}"));
            (Node::Known(Value::None), 0)
        });
        let node = match self.simplest(node) {
            Ok(node) => node,
            Err(other) => {
                self.same.push(other);
                return;
            }
        };
        self.same.push(self.nodes.len() as u32);
        if self.add(node, price.saturating_add(price::VALUE)) > self.limits.value_depth {
            self.bad(format_args!(
                "value {k} is nested deeper than {}",
                self.limits.value_depth
            ));
        }
    }

    /// The senders whose events can begin one of these starts, if their conditions say so.
    fn senders_of(&self, wanted: &[u16], starts: &[Start]) -> Option<Vec<u64>> {
        let mut senders = Vec::new();
        for start in wanted.iter().map(|k| starts.get(usize::from(*k))) {
            let gate = start?.gate;
            if gate == Arg::None || self.is_loud(gate) {
                return None;
            }
            let mut looks = SENDER_LOOKS;
            senders.extend(self.senders_for(gate, &mut looks)?);
        }
        senders.sort_unstable();
        senders.dedup();
        Some(senders)
    }

    /// The senders with which this condition can hold. None: it may hold with any. `looks` bounds the search, because
    /// one value can be an input of many.
    fn senders_for(&self, condition: Arg, looks: &mut u32) -> Option<Vec<u64>> {
        *looks = looks.checked_sub(1)?;
        let either = |a: Option<Vec<u64>>, b: Option<Vec<u64>>| Some([a?, b?].concat());
        let node = match condition {
            Arg::None => return Some(Vec::new()),
            Arg::Literal(k) => {
                let holds = self.literals.get(k as usize)?.flag();
                return (!holds).then(Vec::new);
            }
            Arg::Node(n) => &self.nodes.get(n as usize)?.node,
        };
        match node {
            Node::Sum(Sum::Same, [a, b, _]) => {
                let is_sender = |arg: &Arg| matches!(arg, Arg::Node(n) if matches!(self.nodes.get(*n as usize), Some(Priced { node: Node::Sender, .. })));
                let other = if is_sender(a) { b } else { Some(a).filter(|_| is_sender(b))? };
                match other {
                    Arg::Literal(k) => match self.literals.get(*k as usize)? {
                        Value::Symbol(sender) => Some(vec![*sender]),
                        _ => None,
                    },
                    _ => None,
                }
            }
            Node::Lazy(Lazy::And, [a, b, _]) => self.senders_for(*a, looks).or_else(|| self.senders_for(*b, looks)),
            Node::Lazy(Lazy::Or, [a, b, _]) => either(self.senders_for(*a, looks), self.senders_for(*b, looks)),
            Node::Lazy(Lazy::Select, [condition, then, other]) => {
                let first = self.senders_for(*condition, looks).or_else(|| self.senders_for(*then, looks));
                either(first, self.senders_for(*other, looks))
            }
            _ => None,
        }
    }

    /// Returns how many values lie behind each other in it.
    fn add(&mut self, node: Node<H>, price: u32) -> u16 {
        let mut depth = 0;
        let mut loud = matches!(
            node,
            Node::Ask(..) | Node::AskText(..) | Node::Own(Own::Random, _)
        );
        let mut steady = match &node {
            Node::Ask(..) | Node::AskText(..) | Node::Elsewhere(..) | Node::After(..) => false,
            Node::Own(own, _) => *own == Own::Round,
            _ => true,
        };
        let look = |arg: Arg| {
            if let Arg::Node(n) = arg {
                depth = depth.max(self.depths.get(n as usize).copied().unwrap_or(0));
                steady &= self.nodes.get(n as usize).is_some_and(|n| n.steady);
                loud |= self.loud.get(n as usize) == Some(&true);
            }
        };
        node.inputs(&self.args, look);
        depth += 1;
        self.depths.push(depth);
        self.loud.push(loud);
        let row = match &node {
            Node::Ask(_, row, _) | Node::AskText(_, row, ..) => H::steps().get(usize::from(*row)),
            _ => None,
        };
        self.nodes.push(Priced {
            node,
            price,
            steady,
            shared: false,
            reads: row.map_or(ANYTHING, |step| step.reads),
        });
        depth
    }

    fn read_node(
        &mut self,
        json: &Json,
        k: usize,
        variables: &[Variable],
    ) -> Result<(Node<H>, u32), String> {
        let name = json.at(1).and_then(Json::text).unwrap_or("");
        let node = match json.at(0).and_then(Json::text).unwrap_or("") {
            "var" => Node::Variable(
                index(json.at(1), variables.len()).ok_or("a variable that doesn't exist")? as u16,
            ),
            "param" => {
                Node::Param(index(json.at(1), PARAMS).ok_or("an input past the 12th")? as u8)
            }
            "out" => {
                let call = *self
                    .call_ids
                    .get(name)
                    .ok_or("the result of a call that doesn't exist")?;
                Node::Result {
                    call,
                    output: index(json.at(2), PARAMS).ok_or("an output past the 12th")? as u8,
                }
            }
            "lane" => {
                let of = index(json.at(1), k).ok_or("a value is used before it exists")?;
                Node::Lane(
                    self.node_of(of),
                    index(json.at(2), 4).ok_or("a vector has at most 4 numbers")? as u8,
                )
            }
            "op" => {
                // A question behind the operator goes before it, on a server that knows the answer.
                if let Some(ask) = json.at(3)
                    && ask.at(0).and_then(Json::text) == Some("ask")
                    && let (Some(step), Some(output)) =
                        (ask.at(1).and_then(Json::text), ask.at(2).and_then(Json::text))
                    && H::steps().iter().any(|s| s.name == step && s.output == output)
                {
                    return self.ask(step, output, ask.at(3), k);
                }
                let (op, ports) = ops::find(name)
                    .ok_or_else(|| format!("the operator '{}' isn't known", plain(name)))?;
                let inputs = json.at(2);
                if let Some((p, _)) = inputs
                    .iter()
                    .flat_map(|i| i.object())
                    .find(|(p, _)| !ports.contains(&p.as_ref()))
                {
                    return Err(format!("the operator '{name}' has no input '{}'", plain(p)));
                }
                let mut args = [Arg::None; 3];
                for (arg, port) in args.iter_mut().zip(ports) {
                    *arg = self.input(inputs, port)?;
                }
                if !matches!(op, Op::Lazy(_)) {
                    self.in_the_files_order(inputs, args.iter_mut());
                }
                let node = match op {
                    Op::Sum(sum) => Node::Sum(sum, args),
                    Op::Lazy(lazy) => Node::Lazy(lazy, args),
                    Op::Own(own) => Node::Own(own, args),
                    Op::Letters(l) => {
                        let id = if op.gives_text() {
                            self.new_text(Text::EMPTY)
                        } else {
                            TextId(u32::MAX)
                        };
                        Node::Letters(l, args, id)
                    }
                };
                return Ok((node, op.price()));
            }
            "ask" => {
                return self.ask(
                    name,
                    json.at(2).and_then(Json::text).unwrap_or(""),
                    json.at(3),
                    k,
                );
            }
            _ => return Err("an unknown kind of value".into()),
        };
        Ok((node, 0))
    }

    fn ask(
        &mut self,
        name: &str,
        output: &str,
        inputs: Inputs,
        k: usize,
    ) -> Result<(Node<H>, u32), String> {
        if name.starts_with("ExternalScript") && name.ends_with("Expression") {
            let lane = LANES
                .iter()
                .position(|l| output.strip_prefix("output.") == Some(*l))
                .map(|k| k as u8);
            let id = if name.contains("String") {
                self.new_text(Text::EMPTY)
            } else {
                TextId(u32::MAX)
            };
            return Ok((
                Node::Elsewhere(self.address(inputs, &["variablename", "name"])?, lane, id),
                price::FIND,
            ));
        }
        // What the interpreter knows by itself.
        match (name, output) {
            (_, "isserver" | "isdedicatedserver") => {
                return Ok((Node::Known(Value::Flag(true)), 0));
            }
            // The game puts a changed variable's name where the sender of other events stands.
            ("EventActivatingActorNodeIDExpression", _) | ("R15NetVarNameExpression", "varname") => return Ok((Node::Sender, 0)),
            _ => {}
        }
        if let Some(answer) = self.not_here(name, output) {
            return Ok((Node::Known(answer), 0));
        }
        let nothing = Ok((Node::Known(Value::None), 0));
        let Some((row, args)) = self.host_step(name, output, inputs, &format!("value {k}"))? else {
            return nothing;
        };
        let Some(step) = H::steps().get(row) else {
            return nothing;
        };
        let node = match step.does {
            Does::Ask(ask) => Node::Ask(ask, row as u16, args),
            Does::AskText(ask) => Node::AskText(ask, row as u16, args, self.new_text(Text::EMPTY)),
            Does::NotHere(answer) => Node::Known(answer),
            Does::Act(_) => return Err(format!("'{name}' does something, it doesn't answer")),
        };
        Ok((node, host_price(step.price).saturating_add(price::ASK)))
    }

    fn address(&mut self, inputs: Inputs, hash: &[&str]) -> Result<Address, String> {
        let there = |name: &&&str| inputs.is_some_and(|i| i.get(name).is_some());
        let hash = hash.iter().find(there).copied().unwrap_or("name");
        Ok(Address {
            actor: self.input(inputs, "actor")?,
            component: self.input(inputs, "component")?,
            hash: self.input(inputs, hash)?,
        })
    }

    fn step(
        &mut self,
        s: &'a Json<'a>,
        variables: &[Variable],
        functions: usize,
    ) -> Option<Step<H>> {
        let steps = self.steps;
        let id = text_or(s, "id", "?");
        let name = text_or(s, "do", "?");
        let exits = s.get("next").map_or(&[][..], Json::list);
        let next: Option<Box<[u32]>> = exits.iter().map(|x| target(x, steps)).collect();
        let what = match next {
            None => Err("leads to a step that doesn't exist".to_string()),
            Some(n) if n.len() > MOST_EXITS => Err(format!("has more than {MOST_EXITS} exits")),
            Some(next) => self
                .what(s, &name, &id, next.len(), variables, functions)
                .map(|what| (what, next)),
        };
        match what {
            Ok((mut what, next)) => {
                self.in_the_files_order(s.get("in"), what.own_inputs());
                Some(Step {
                    what,
                    inputs: None,
                    next,
                    id: id.into(),
                    name: name.into(),
                })
            }
            Err(why) => {
                self.bad(format_args!("step {id} ({name}): {why}"));
                None
            }
        }
    }

    fn what(
        &mut self,
        s: &'a Json<'a>,
        name: &str,
        id: &str,
        exits: usize,
        variables: &[Variable],
        functions: usize,
    ) -> Result<Do<H>, String> {
        let inputs = s.get("in");
        Ok(match name {
            "Branch" => Do::Branch(self.input(inputs, "condition")?),
            "SetVariable" => {
                let variable = index(s.get("var"), variables.len())
                    .ok_or("a variable that doesn't exist")? as u16;
                match self.lanes(inputs, "value")? {
                    Some(lanes) => Do::SetLanes(variable, lanes),
                    None => Do::Set(variable, self.input(inputs, "value")?),
                }
            }
            "DelayNode" => Do::Delay(self.input(inputs, "time")?),
            "RandomDelayNode" => {
                Do::RandomDelay(self.input(inputs, "time.l")?, self.input(inputs, "time.h")?)
            }
            "WaitAFrameNode" => Do::NextFrame,
            "WaitUntil" => Do::Until(self.input(inputs, "condition")?),
            "WaitForEvent" => {
                let event = match self.input(inputs, "event")? {
                    Arg::Literal(k) => self.literals.get(k as usize).map(|v| v.symbol()),
                    _ => None,
                };
                Do::WaitEvent {
                    event: event.ok_or("the name of an event was expected")?,
                    actor: self.filter(inputs.and_then(|i| i.get("actor")))?,
                    component: self.filter(inputs.and_then(|i| i.get("component")))?,
                }
            }
            "While" => Do::While(self.input(inputs, "condition")?),
            "Repeat" => Do::Repeat(self.input(inputs, "value")?),
            "ForLoop" => Do::For(self.input(inputs, "count")?),
            "Fork" => Do::Fork,
            "Join" => Do::Join(self.input(inputs, "count")?, self.counter()),
            "Toggle" => Do::Toggle(self.counter()),
            "Random" => Do::Chance,
            "Shuffle" if exits > 30 => return Err("has more than 30 exits".into()),
            "Shuffle" => Do::Shuffle(self.counter()),
            "Switch" => {
                let mut cases = Vec::new();
                for case in s.get("cases").map_or(&[][..], Json::list) {
                    let symbol = case
                        .at(0)
                        .and_then(Json::hash)
                        .ok_or("a case without its symbol")?;
                    let exit = case
                        .at(1)
                        .and_then(|e| target(e, MOST_EXITS))
                        .ok_or("a case without its exit")?;
                    cases.push((symbol, exit));
                }
                Do::Switch(self.input(inputs, "value")?, cases.into())
            }
            "CallFunction" => {
                let function =
                    index(s.get("fn"), functions).ok_or("a function that doesn't exist")? as u16;
                Do::Call {
                    function,
                    call: self.call(),
                    args: self.params(inputs)?,
                }
            }
            "CallExternalFunction" => Do::CallElsewhere {
                call: self.call(),
                to: self.address(inputs, &["function"])?,
                wait: self.input(inputs, "wait")?,
                args: self.params(inputs)?,
            },
            _ if name.starts_with("SetFunctionOutput") => {
                let output = index(s.get("param"), PARAMS).ok_or("an output past the 12th")? as u8;
                Do::Give(output, self.input(inputs, "value")?)
            }
            "PlayTimeline" => self.timeline(s)?,
            "SendEvent" => Do::SendHere {
                event: self.input(inputs, "event")?,
                object: self.input(inputs, "actor")?,
                component: self.input(inputs, "component")?,
            },
            "SendEventNode" | "SendEventGlobalNode" => {
                self.note_unknown(
                    name,
                    inputs,
                    &["name", "actor", "component"],
                    &format!("step {id}"),
                );
                let (event, actor) = (self.input(inputs, "name")?, self.input(inputs, "actor")?);
                let component = self.input(inputs, "component")?;
                Do::Send {
                    event,
                    object: actor,
                    component,
                }
            }
            _ if name.starts_with("SetExternalScript") => {
                let to = self.address(inputs, &["name", "variablename"])?;
                match self.lanes(inputs, "value")? {
                    Some(lanes) => Do::SetLanesElsewhere(to, lanes),
                    None => Do::SetElsewhere(to, self.input(inputs, "value")?),
                }
            }
            "End" => Do::End,
            _ if self.not_here(name, "").is_some() => Do::Skip,
            _ => {
                let Some((row, args)) = self.host_step(name, "", inputs, &format!("step {id}"))?
                else {
                    return Ok(Do::Skip);
                };
                match H::steps().get(row).map(|step| (step.does, step)) {
                    Some((Does::Act(act), step)) => Do::Act {
                        act,
                        row: row as u16,
                        args,
                        price: host_price(step.price),
                        tells: step.tells,
                        reads: step.reads,
                    },
                    _ => return Err("only answers, it doesn't do anything".into()),
                }
            }
        })
    }

    /// The number `find_calls` gave this step: both go through the steps in their order.
    fn call(&mut self) -> u16 {
        self.calls += 1;
        self.calls - 1
    }

    fn counter(&mut self) -> u16 {
        self.counters += 1;
        self.counters - 1
    }

    fn params(&mut self, inputs: Inputs) -> Result<Span, String> {
        let mut args = Vec::with_capacity(PARAMS);
        for k in 0..PARAMS {
            args.push(self.input(inputs, &format!("p{k}"))?);
        }
        self.in_the_files_order(inputs, args.iter_mut());
        Ok(self.span_of_set(args))
    }

    fn timeline(&mut self, s: &Json) -> Result<Do<H>, String> {
        let steps = self.steps;
        let mut clips = Vec::new();
        let mut last = 0;
        for clip in s.get("clips").map_or(&[][..], Json::list) {
            let ms = |k| {
                clip.at(k)
                    .and_then(Json::whole)
                    .filter(|ms| (0..=HOUR_MS).contains(ms))
            };
            let (Some(from), Some(to)) = (ms(0), ms(1)) else {
                return Err("a clip lies within an hour".into());
            };
            let step = clip
                .at(2)
                .and_then(|x| target(x, steps))
                .ok_or("a clip that leads nowhere")?;
            clips.push((from * 1000, step));
            last = last.max(to * 1000);
        }
        clips.sort_by_key(|c| c.0);
        Ok(Do::Timeline(clips.into(), last))
    }

    /// Finds the inputs and outputs that can be a text: declared so, or given one somewhere in this script.
    fn text_params(&self, steps: &[Step<H>], variables: &[Variable]) -> [Option<u8>; PARAMS] {
        let mut text = [false; PARAMS];
        for f in self.list("functions") {
            for (is_text, kind) in text
                .iter_mut()
                .zip(f.get("params").map_or(&[][..], Json::list))
            {
                *is_text |= kind.text() == Some("string");
            }
        }
        // What another script gives may be a text; nothing here says so.
        for priced in &self.nodes {
            if let Node::Result { call, output } = priced.node {
                if let Some(t) = text.get_mut(usize::from(output)) {
                    *t |= self.outside.contains(&call);
                }
            }
        }
        loop {
            let before = text;
            let mut nodes: Vec<bool> = Vec::with_capacity(self.nodes.len());
            let given = |nodes: &[bool], arg: &Arg| match arg {
                Arg::None => false,
                Arg::Literal(k) => matches!(self.literals.get(*k as usize), Some(Value::Text(_))),
                Arg::Node(n) => nodes.get(*n as usize).copied().unwrap_or(false),
            };
            for priced in &self.nodes {
                nodes.push(match &priced.node {
                    Node::Variable(v) => matches!(
                        variables.get(usize::from(*v)).map(|v| v.kind),
                        Some(Kind::Text(_))
                    ),
                    Node::Param(k) | Node::Result { output: k, .. } => {
                        text.get(usize::from(*k)).copied().unwrap_or(false)
                    }
                    Node::Known(value) => matches!(value, Value::Text(_)),
                    Node::Lazy(Lazy::Select | Lazy::Then, [_, b, c]) => {
                        given(&nodes, b) || given(&nodes, c)
                    }
                    Node::Letters(_, _, id) | Node::AskText(.., id) | Node::Elsewhere(.., id) => {
                        id.0 != u32::MAX
                    }
                    _ => false,
                });
            }
            for step in steps {
                match &step.what {
                    Do::Call { args, .. } | Do::CallElsewhere { args, .. } => {
                        let args = self
                            .args
                            .iter()
                            .skip(args.from as usize)
                            .take(args.count as usize);
                        text.iter_mut()
                            .zip(args)
                            .for_each(|(t, arg)| *t |= given(&nodes, arg));
                    }
                    Do::Give(k, arg) => {
                        if let Some(t) = text.get_mut(usize::from(*k)) {
                            *t |= given(&nodes, arg);
                        }
                    }
                    _ => {}
                }
            }
            if text == before {
                break;
            }
        }
        let mut lanes = 0;
        text.map(|t| {
            lanes += u8::from(t);
            t.then(|| lanes - 1)
        })
    }
}

/// A step to go to: -1 for "the thread ends", else one that is there.
fn target(json: &Json, steps: usize) -> Option<u32> {
    match json.whole()? {
        -1 => Some(NOWHERE),
        n => u32::try_from(n).ok().filter(|n| (*n as usize) < steps),
    }
}

fn host_price(units: u32) -> u32 {
    units.saturating_mul(price::LOOK_THROUGH)
}
