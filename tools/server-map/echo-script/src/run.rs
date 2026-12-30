//! One frame of one script. Nothing here looks through a list whose length the file decides without counting it as
//! work, and nothing goes on once the work is used up.

use crate::flat::{Block, Ins};
use crate::host::{ANYTHING, Act, Call, Event, Host, OTHER_SCRIPTS, Sources};
use crate::limits::{Limits, price};
use crate::ops::{self, Lazy, Letters, Own};
use crate::program::{
    Address, Arg, CALLS_OUT, Do, Keeper, Kind, NOWHERE, Node, On, PARAMS, Program, Span, Start,
    Step,
};
use crate::value::{Text, TextId, Type, Value, real_of, symbol_of};

pub(crate) const NOBODY: u16 = u16::MAX;
const NO_START: u16 = u16::MAX;
/// Most faults a script's memory of them can hold.
const MOST_FAULTS: usize = 16;
/// Lines for the log in a match: a map may have a thousand scripts.
const MOST_NEWS: usize = 64;
/// Most events scripts can send each other in one frame.
const MOST_SENT: usize = 4096;
/// What one name costs in the lists by which scripts find each other.
const INDEX_BYTES: usize = size_of::<((u64, u64, u64), Place)>() + size_of::<((u64, u64), Place)>();

/// What the event was about that began a thread, and from whom it came.
#[derive(Clone, Copy)]
pub(crate) struct Cause {
    object: u64,
    sender: u64,
}

impl Cause {
    pub const NONE: Cause = Cause {
        object: Event::NOBODY,
        sender: Event::NOBODY,
    };

    fn of(event: Event) -> Cause {
        Cause {
            object: event.object,
            sender: event.sender,
        }
    }
}

/// "At this step, since then."
#[derive(Clone, Copy)]
struct Thread {
    step: u32,
    arrived: i64,
    spawned: i64,
    /// The body this thread waits for: a round of a loop or a function.
    waits: u16,
    /// The body this thread is part of.
    body: u16,
    /// Rounds done, clips begun or events heard at this step.
    count: i32,
    /// Which round of a loop this thread belongs to.
    round: i32,
    cause: Cause,
    start: u16,
    /// Bodies inside each other.
    depth: u8,
    /// The thread that waits for its body runs it, not the frame.
    nested: bool,
    /// Begun by an `init` start. As in the game, no delay holds it up.
    init: bool,
    /// The script's turn it began in.
    turn: u32,
}

const IDLE: Thread = Thread {
    step: NOWHERE,
    arrived: 0,
    spawned: 0,
    waits: NOBODY,
    body: NOBODY,
    count: 0,
    round: 0,
    cause: Cause::NONE,
    start: NO_START,
    depth: 0,
    nested: false,
    init: false,
    turn: 0,
};

/// A round of a loop or a call of a function. It ends when its last thread has ended, forks too.
#[derive(Clone, Copy)]
struct Body {
    /// The body whose `params` its threads see: its own for a function, the one around it for a loop.
    scope: u16,
    alive: u16,
    first: u16,
    /// The thread that waits for it here, or who waits in another script.
    owner: u16,
    reply: Option<Reply>,
    /// The script's turn it began in.
    turn: u32,
}

const NO_BODY: Body = Body {
    scope: NOBODY,
    alive: 0,
    first: NOBODY,
    owner: NOBODY,
    reply: None,
    turn: 0,
};

/// What one turn of a script did. Most scripts only look, round after round, whether something has happened. After a turn
/// that left everything as it was, the next can only be like it, until something that was read is another.
#[derive(Default)]
struct Turn {
    /// Counts the script's turns.
    number: u32,
    /// Something will still be there or be different after the turn: a variable, a place of a thread, something sent.
    moved: bool,
    /// Threads that began in this turn and haven't ended.
    begun: i32,
    reads: Sources,
    /// When the next thread goes on by itself.
    timer: i64,
    /// What the last turn read, if it left everything as it was.
    last: Option<Rest>,
}

/// What a script waits for that only looks: until the versions of what it reads add up to something else. They only ever
/// grow, so the same sum means that none has changed.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub(crate) struct Rest {
    pub reads: Sources,
    pub versions: u64,
}

/// Who waits for a function of another script.
#[derive(Clone, Copy)]
pub(crate) struct Reply {
    pub script: u32,
    thread: u16,
}

/// A function another script called has ended. With the script and body that hold its outputs, unless it never ran.
pub(crate) struct Answer {
    pub to: Reply,
    pub from: Option<(u32, u16)>,
}

/// Inputs or outputs of a function on their way to another script, with the texts behind them.
pub(crate) type Parcel = ([Value; PARAMS], [Text; PARAMS]);

/// A call to another script, delivered when the frame ends.
pub(crate) struct CallOut {
    pub to: Place,
    pub args: [Value; PARAMS],
    pub reply: Option<Reply>,
}

/// Which places are taken. Finds the lowest free one, and the next taken one, 64 at a time.
struct Seats {
    taken: Box<[u64]>,
}

impl Seats {
    fn new(count: usize) -> Seats {
        Seats {
            taken: vec![0; count.div_ceil(64)].into(),
        }
    }

    /// The lowest free seat below `end`.
    fn take(&mut self, end: usize) -> Option<u16> {
        let (k, word) = self
            .taken
            .iter_mut()
            .enumerate()
            .find(|(_, w)| **w != u64::MAX)?;
        let seat = k * 64 + word.trailing_ones() as usize;
        if seat >= end {
            return None;
        }
        *word |= 1 << (seat % 64);
        Some(seat as u16)
    }

    fn give(&mut self, seat: u16) {
        if let Some(word) = self.taken.get_mut(usize::from(seat) / 64) {
            *word &= !(1 << (seat % 64));
        }
    }

    fn next(&self, from: u16) -> Option<u16> {
        let first = usize::from(from) / 64;
        let mut keep = u64::MAX << (from % 64);
        for (k, word) in self.taken.iter().enumerate().skip(first) {
            let word = word & keep;
            if word != 0 {
                return Some(k as u16 * 64 + word.trailing_zeros() as u16);
            }
            keep = u64::MAX;
        }
        None
    }
}

/// One running copy of a program.
pub(crate) struct Script {
    pub id: u32,
    pub actor: u64,
    pub module: u64,
    pub optional: bool,
    values: Box<[Value]>,
    /// Those of the program first, then one for every text input a function can have. This and the next lists grow up to
    /// what the program may use; few scripts ever come near.
    texts: Vec<Text>,
    threads: Vec<Thread>,
    busy: Seats,
    bodies: Vec<Body>,
    /// The inputs and outputs of all bodies, `Program::params` for each.
    params: Vec<Value>,
    rooms: Seats,
    /// Threads of each start, for its limit.
    of_start: Box<[u32]>,
    results: Box<[Value]>,
    counters: Box<[u32]>,
    from_players: Vec<Event>,
    from_server: Vec<Event>,
    pub calls_out: Vec<CallOut>,
    seed: u64,
    started: bool,
    /// The frame `work` belongs to.
    frame: u32,
    /// Nothing happens in here before this time unless somebody calls. 0: look again next frame.
    wake: i64,
    turn: Turn,
    /// Until `wake`, or until something of this changes.
    pub rest: Rest,
    /// Another script that rests has read a variable of this one.
    pub watched: bool,
    /// A variable got another value since this was last asked.
    pub assigned: bool,
    work: u32,
    cap: u32,
    /// Work others did for this script between its frames.
    owed: u32,
    faults: usize,
    fault_times: Vec<i64>,
    pub fault_text: String,
    pub stopped: bool,
    pub told_stopped: bool,
    told_dropped: bool,
    /// Since when the server drops steps of it, and when it last did.
    flood_since: i64,
    flood_last: i64,
    pub dropped: u32,
}

impl Script {
    pub fn bytes<H>(p: &Program<H>, limits: &Limits) -> usize {
        size_of::<Script>()
            + p.seats * (size_of::<Thread>() + size_of::<Body>() + 1)
            + p.values.len() * size_of::<Value>()
            + p.texts_running() * size_of::<Text>()
            + (p.seats + p.calls) * p.params * size_of::<Value>()
            + (p.starts.len() + p.counters) * size_of::<u32>()
            + p.calls_out * size_of::<CallOut>()
            + p.names() * INDEX_BYTES
            + if p.events().next().is_none() {
                0
            } else {
                2 * limits.events_waiting * size_of::<Event>()
            }
    }

    pub fn new<H>(p: &Program<H>, id: u32, seed: u64) -> Script {
        let events = p.starts.iter().filter(|s| matches!(s.on, On::Event(_)));
        let first_threads = p.starts.len() - events.count();
        Script {
            id,
            actor: 0,
            module: 0,
            optional: false,
            values: p.values.clone(),
            texts: p.texts.to_vec(),
            threads: Vec::with_capacity(first_threads.min(p.threads)),
            busy: Seats::new(p.seats),
            bodies: Vec::new(),
            params: Vec::new(),
            rooms: Seats::new(p.seats),
            of_start: vec![0; p.starts.len()].into(),
            results: vec![Value::None; p.calls * p.params].into(),
            counters: vec![0; p.counters].into(),
            from_players: Vec::new(),
            from_server: Vec::new(),
            calls_out: Vec::new(),
            seed: seed.max(1),
            started: false,
            frame: 0,
            wake: 0,
            turn: Turn::default(),
            rest: Rest::default(),
            watched: false,
            assigned: false,
            work: 0,
            cap: 0,
            owed: 0,
            faults: 0,
            fault_times: Vec::new(),
            fault_text: String::new(),
            stopped: false,
            told_stopped: false,
            told_dropped: false,
            flood_since: 0,
            flood_last: i64::MIN,
            dropped: 0,
        }
    }

    pub fn player_event(&mut self, event: Event, limits: &Limits) {
        Self::queue(&mut self.from_players, &mut self.dropped, event, limits);
    }

    pub fn event(&mut self, event: Event, limits: &Limits) {
        Self::queue(&mut self.from_server, &mut self.dropped, event, limits);
    }

    fn queue(to: &mut Vec<Event>, dropped: &mut u32, event: Event, limits: &Limits) {
        if to.len() < limits.events_waiting {
            to.push(event);
        } else {
            *dropped = dropped.saturating_add(1);
        }
    }

    /// When the script has to be looked at again if nobody calls before.
    pub fn due(&self) -> (i64, Rest) {
        if self.stopped {
            (i64::MAX, Rest::default())
        } else if self.has_to_hear() {
            (0, Rest::default())
        } else {
            (self.wake, self.rest)
        }
    }

    /// Its first threads or some events still have to be handed out.
    pub fn has_to_hear(&self) -> bool {
        let events = !self.from_players.is_empty() || !self.from_server.is_empty();
        !self.stopped && (!self.started || events)
    }

    pub fn fault(&mut self, now: i64, limits: &Limits) {
        let most = limits.faults.clamp(1, MOST_FAULTS);
        self.fault_times.resize(MOST_FAULTS, i64::MIN);
        if let Some(time) = self.fault_times.get_mut(self.faults % most) {
            *time = now;
        }
        self.faults += 1;
        self.turn.moved = true;
        let oldest = self
            .fault_times
            .get(self.faults % most)
            .copied()
            .unwrap_or(i64::MIN);
        self.stopped = self.faults >= most && now.saturating_sub(oldest) <= limits.fault_memory_us;
    }

    /// The server dropped a step now. True: it has done so for too long.
    fn floods(&mut self, now: i64, limits: &Limits) -> bool {
        if now.saturating_sub(self.flood_last) > limits.flood_pause_us {
            self.flood_since = now;
        }
        self.flood_last = now;
        now - self.flood_since >= limits.flood_us
    }

    pub fn faulted_at(&self, now: i64) -> bool {
        self.fault_times.contains(&now)
    }

    pub fn value(&self, variable: usize) -> Value {
        self.values.get(variable).copied().unwrap_or_default()
    }

    pub fn text(&self, value: Value) -> Text {
        match value {
            Value::Text(id) => self
                .texts
                .get(id.0 as usize)
                .copied()
                .unwrap_or(Text::EMPTY),
            _ => Text::EMPTY,
        }
    }

    fn put_text(&mut self, id: TextId, text: Text) {
        // An operator that gives no text has no place for one.
        if id.0 != u32::MAX {
            put(&mut self.texts, id.0 as usize, text, Text::EMPTY);
        }
    }

    /// Writes a variable, turned into its type. `text` is the text behind `value`, if it is one.
    pub fn assign(&mut self, variable: usize, value: Value, text: Text) {
        let Some(place) = self.values.get_mut(variable) else {
            return;
        };
        let mut own_text = None;
        let before = *place;
        *place = match before {
            Value::None => Value::None,
            Value::Int(_) => Value::Int(value.int()),
            Value::Real(_) => Value::Real(value.real()),
            Value::Flag(_) => Value::Flag(value.flag()),
            Value::Symbol(_) => Value::Symbol(value.symbol()),
            Value::Vector(_) => Value::Vector(value.vector()),
            Value::Text(id) => {
                own_text = Some(id);
                Value::Text(id)
            }
        };
        let same = match own_text {
            Some(id) => {
                let same = self.text(Value::Text(id)) == text;
                self.put_text(id, text);
                same
            }
            None => place.same_bits(before),
        };
        if !same {
            self.assigned = true;
            self.turn.moved = true;
        }
        self.wake = 0;
    }

    /// Variables that begin as the game's word "Self" mean the object the script sits on. Filters compare them with
    /// the objects of events, so they need its name.
    pub fn know_itself(&mut self) {
        const SELF: u64 = symbol_of(b"Self");
        for value in &mut self.values {
            if *value == Value::Symbol(SELF) {
                *value = Value::Symbol(self.actor);
            }
        }
    }

    /// A parameter to keep: a text gets copied to the place that belongs to its keeper.
    fn keep<H>(
        &mut self,
        p: &Program<H>,
        keeper: Keeper,
        k: usize,
        value: Value,
        text: impl FnOnce(&Script) -> Text,
    ) -> Value {
        if !matches!(value, Value::Text(_)) {
            return value;
        }
        match p.text_place(keeper, k) {
            Some(place) => {
                let text = text(self);
                self.put_text(place, text);
                Value::Text(place)
            }
            None => Value::None,
        }
    }

    /// Seats a new thread below `end`.
    fn arm(&mut self, now: i64, thread: Thread, end: usize) -> Option<u16> {
        if thread.step == NOWHERE {
            return None;
        }
        self.work = self.work.saturating_add(price::THREAD);
        self.wake = 0;
        let t = self.busy.take(end)?;
        let thread = Thread {
            arrived: now,
            spawned: now,
            turn: self.turn.number,
            ..thread
        };
        self.turn.begun += 1;
        put(&mut self.threads, usize::from(t), thread, IDLE);
        if let Some(count) = self.of_start.get_mut(usize::from(thread.start)) {
            *count = count.saturating_add(1);
        }
        Some(t)
    }

    /// Sets up the body of a function. `text` is the text behind input `k`.
    fn begin_function<H>(
        &mut self,
        p: &Program<H>,
        b: u16,
        body: Body,
        inputs: &[Value],
        text: impl Fn(&Script, usize) -> Text,
    ) {
        put(&mut self.bodies, usize::from(b), body, NO_BODY);
        let end = (usize::from(b) + 1) * p.params;
        if self.params.len() < end {
            self.params.resize(end, Value::None);
        }
        for k in 0..p.params {
            let value = inputs.get(k).copied().unwrap_or_default();
            let value = self.keep(p, Keeper::Body(b), k, value, |s| text(s, k));
            if let Some(place) = self.param(p.params, b, k) {
                *place = value;
            }
        }
    }

    fn param(&mut self, width: usize, body: u16, k: usize) -> Option<&mut Value> {
        let place = usize::from(body) * width + k;
        self.params.get_mut(place).filter(|_| k < width)
    }

    fn thread(&self, t: u16) -> Option<&Thread> {
        self.threads.get(usize::from(t))
    }

    fn thread_mut(&mut self, t: u16) -> Option<&mut Thread> {
        self.threads.get_mut(usize::from(t))
    }

    fn body(&self, b: u16) -> Option<&Body> {
        self.bodies.get(usize::from(b))
    }

    fn body_mut(&mut self, b: u16) -> Option<&mut Body> {
        self.bodies.get_mut(usize::from(b))
    }

    /// Begins a function for another script. False if it can't: nobody shall wait for its end then.
    pub fn called<H>(
        &mut self,
        p: &Program<H>,
        now: i64,
        step: u32,
        reply: Option<Reply>,
        (inputs, texts): &Parcel,
    ) -> bool {
        if step == NOWHERE || self.stopped {
            return false;
        }
        let Some(b) = self.rooms.take(p.seats) else {
            return false;
        };
        let Some(first) = self.arm(
            now,
            Thread {
                step,
                body: b,
                ..IDLE
            },
            p.threads,
        ) else {
            self.rooms.give(b);
            return false;
        };
        self.owed = self
            .owed
            .saturating_add(price::THREAD + PARAMS as u32 / price::PARAMS_A_UNIT);
        let body = Body {
            scope: b,
            alive: 1,
            first,
            owner: NOBODY,
            reply,
            turn: self.turn.number,
        };
        self.begin_function(p, b, body, inputs, |_, k| {
            texts.get(k).copied().unwrap_or(Text::EMPTY)
        });
        true
    }

    /// What an ended function leaves for the script that called it. Its room is free after that.
    pub fn outputs<H>(&mut self, p: &Program<H>, body: u16) -> Parcel {
        let values = std::array::from_fn(|k| {
            let value = self.param(p.params, body, k).copied();
            value.unwrap_or_default()
        });
        self.rooms.give(body);
        (values, values.map(|value| self.text(value)))
    }

    /// The function this thread called in another script has ended.
    pub fn answered<H>(&mut self, p: &Program<H>, reply: Reply, outputs: Option<&Parcel>) {
        let Some(thread) = self.thread_mut(reply.thread) else {
            return;
        };
        thread.count = 2;
        let step = p.steps.get(thread.step as usize);
        if let (Some(Do::CallElsewhere { call, .. }), Some((values, texts))) =
            (step.map(|s| &s.what), outputs)
        {
            for (k, (value, text)) in values.iter().zip(texts).enumerate().take(p.params) {
                let value = self.keep(p, Keeper::Call(*call), k, *value, |_| *text);
                put_result(&mut self.results, p, *call, k, value);
            }
        }
        self.wake = 0;
    }

    /// This script got stopped: whoever waits for one of its functions goes on.
    pub fn let_go(&mut self, answers: &mut Vec<Answer>) {
        let bodies = std::mem::take(&mut self.bodies);
        let waiting = bodies.into_iter().filter_map(|b| b.reply);
        answers.extend(waiting.map(|to| Answer { to, from: None }));
    }

    /// A number from 0 to n - 1.
    fn draw(&mut self, n: u64) -> u64 {
        self.turn.moved = true;
        let mut x = self.seed;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.seed = x;
        x.wrapping_mul(0x2545_F491_4F6C_DD1D) % n.max(1)
    }
}

/// What all scripts of a map share while a frame runs.
pub(crate) struct Shared {
    pub now: i64,
    /// Counts frames.
    pub frame: u32,
    pub delta: i64,
    /// Values already worked out in the look with this number. Only one script looks at a time.
    known: Vec<(u32, Value)>,
    look: u32,
    /// The inputs of the engine steps being asked right now.
    inputs: Vec<Value>,
    /// Steps and questions since the clock was asked.
    looks: u32,
    /// The host's time is used up.
    pub late: bool,
    /// It was used up in the middle of handing out an event, which is finished first.
    pub late_after: bool,
    pub sent: Vec<Event>,
    pub answers: Vec<Answer>,
    /// For the log, and how many there were since the match began.
    pub news: Vec<String>,
    told: usize,
    /// When each script has to be looked at again, or at a change of what.
    pub due: Vec<(i64, Rest)>,
    /// Counts new values of variables that other scripts read.
    pub assigned: u64,
    /// Which scripts have a start or a wait for an event.
    pub listeners: Listeners,
    /// Which script on an object has a variable, by the variable's hash.
    pub variables: Places,
    /// Which script on an object has a function, by the function's hash.
    pub functions: Places,
    /// The first script with a function, for calls that name no object.
    pub any_function: Index<u64, Place>,
}

/// Lists by key, made once.
pub(crate) struct Index<K, V>(Box<[(K, V)]>);

impl<K: Ord + Copy, V> Index<K, V> {
    /// Rows with the same key stay in their order.
    pub fn new(mut rows: Vec<(K, V)>) -> Self {
        rows.sort_by_key(|row| row.0);
        Index(rows.into())
    }

    pub fn get(&self, key: K) -> &[(K, V)] {
        let from = self.0.partition_point(|row| row.0 < key);
        let rows = self.0.get(from..).unwrap_or(&[]);
        let count = rows.partition_point(|row| row.0 == key);
        rows.get(..count).unwrap_or(&[])
    }

    pub fn retain(&mut self, stays: impl Fn(&V) -> bool) {
        let mut rows = std::mem::take(&mut self.0).into_vec();
        rows.retain(|row| stays(&row.1));
        self.0 = rows.into();
    }

    /// Keeps the first row of each key only.
    pub fn first(mut rows: Vec<(K, V)>) -> Self {
        rows.sort_by_key(|row| row.0);
        rows.dedup_by_key(|row| row.0);
        Index(rows.into())
    }
}

/// Scripts by the event they listen for, and by the sender if they hear it from him alone. Events that come in every
/// frame, such as a clock's new value, mean nothing to most who listen for them, and it costs much to ask each.
pub(crate) struct Listeners(Index<(u64, Option<u64>), u32>);

impl Listeners {
    pub fn new(rows: Vec<((u64, Option<u64>), u32)>) -> Listeners {
        Listeners(Index::new(rows))
    }

    pub fn of(&self, event: &Event) -> impl Iterator<Item = u32> + Clone {
        let anybodys = self.0.get((event.name, None)).iter();
        let his = self.0.get((event.name, Some(event.sender))).iter();
        anybodys.chain(his).map(|row| row.1)
    }

    pub fn retain(&mut self, stays: impl Fn(&u32) -> bool) {
        self.0.retain(stays);
    }
}

/// A script, and the number of a variable or a function in it.
pub(crate) type Place = (u32, u32);

/// Which script on an object has a variable or a function, by its hash. Of several the one in the named script wins, else
/// the first.
pub(crate) struct Places {
    exact: Index<(u64, u64, u64), Place>,
    any: Index<(u64, u64), Place>,
}

impl Places {
    /// Rows of object, hash and script.
    pub fn new(rows: Vec<((u64, u64, u64), Place)>) -> Places {
        let any = rows
            .iter()
            .map(|((actor, hash, _), place)| ((*actor, *hash), *place));
        Places {
            any: Index::first(any.collect()),
            exact: Index::first(rows),
        }
    }

    fn find(&self, actor: u64, hash: u64, module: Option<u64>) -> Option<Place> {
        let exact = module.and_then(|m| self.exact.get((actor, hash, m)).first());
        let place = exact.map(|row| row.1);
        place.or_else(|| self.any.get((actor, hash)).first().map(|row| row.1))
    }
}

/// The cells one program's instructions work on. One script after the other uses them.
pub(crate) struct Desk {
    pub cells: Box<[u64]>,
    pub loose: Box<[Value]>,
}

impl Desk {
    pub fn new<H>(p: &Program<H>) -> Desk {
        Desk {
            cells: p.flat.cells.clone(),
            loose: p.flat.loose.clone(),
        }
    }

    pub fn bytes<H>(p: &Program<H>) -> usize {
        size_of_val(&*p.flat.cells) + size_of_val(&*p.flat.loose)
    }
}

impl Shared {
    pub fn tell(&mut self, news: String) {
        if self.told < MOST_NEWS {
            self.told += 1;
            self.news.push(news);
        }
    }

    pub fn new(
        most_values: usize,
        scripts: usize,
        listeners: Listeners,
        variables: Places,
        functions: Places,
        any_function: Index<u64, Place>,
    ) -> Shared {
        Shared {
            now: 0,
            frame: 0,
            delta: 0,
            known: vec![(0, Value::None); most_values],
            look: 0,
            inputs: Vec::with_capacity(64),
            looks: 0,
            late: false,
            late_after: false,
            sent: Vec::new(),
            answers: Vec::new(),
            news: Vec::new(),
            told: 0,
            due: vec![(0, Rest::default()); scripts],
            assigned: 0,
            listeners,
            variables,
            functions,
            any_function,
        }
    }

    /// Somebody did something to this script: it's looked at in the next frame, or in this one if its turn is still to come.
    pub fn wake(&mut self, script: usize) {
        if let Some(due) = self.due.get_mut(script) {
            due.0 = 0;
        }
    }

    /// The versions of these sources, added up.
    pub fn versions<H: Host>(&self, reads: Sources, host: &mut H) -> u64 {
        let mut sum = 0u64;
        let mut rest = reads & !(ANYTHING | OTHER_SCRIPTS);
        while rest != 0 {
            sum = sum.wrapping_add(host.version(rest.trailing_zeros() as u8));
            rest &= rest - 1;
        }
        if reads & OTHER_SCRIPTS != 0 {
            sum = sum.wrapping_add(self.assigned);
        }
        sum
    }

    /// The next script from `from` on whose turn it is.
    pub fn next_due<H: Host>(&self, from: usize, now: i64, host: &mut H) -> Option<usize> {
        let mut rest = self.due.iter().enumerate().skip(from);
        let next = rest.find(|(_, (due, rest))| {
            *due <= now
                || rest.reads != 0 && self.versions(rest.reads, host) != rest.versions
        });
        next.map(|(k, _)| k)
    }

    pub fn bytes(most_values: usize) -> usize {
        most_values * size_of::<(u32, Value)>() + 4096 * size_of::<Value>()
    }
}

/// What came of looking at a thread's step.
enum Look {
    Go(u32),
    Wait,
    /// First run this thread, which is part of the body it waits for.
    Run(u16),
}

pub(crate) struct Frame<'a, H> {
    pub script: &'a mut Script,
    /// The other scripts of the map.
    pub before: &'a mut [Script],
    pub after: &'a mut [Script],
    pub shared: &'a mut Shared,
    pub program: &'a Program<H>,
    pub host: &'a mut H,
    pub limits: &'a Limits,
    /// The thread that is looked at, NOBODY for the condition of a start.
    pub thread: u16,
    pub cause: Cause,
    pub delivering: bool,
    pub desk: &'a mut Desk,
    /// The inputs of the step that is looked at lie worked out on the desk.
    pub ready: bool,
}

impl<H: Host> Frame<'_, H> {
    /// Lets the script use at most `left` units more. Returns what it used in this frame before.
    fn open(&mut self, left: u32) -> u32 {
        let mut before = self.script.work;
        if self.script.frame != self.shared.frame {
            self.script.frame = self.shared.frame;
            self.script.work = std::mem::take(&mut self.script.owed);
            before = 0;
        }
        self.script.cap = self.limits.script_work.min(before.saturating_add(left));
        before
    }

    /// Notes a fault if the script used up its own share. Returns the units used since `before`.
    fn close(&mut self, before: u32) -> u32 {
        // With less than its own share left, it was the map that did too much.
        if self.script.work > self.script.cap
            && self.script.cap == self.limits.script_work
            && !self.script.faulted_at(self.shared.now)
        {
            self.script.fault(self.shared.now, self.limits);
            // Late by the clock too, so no step was noted.
            if self.script.fault_text.is_empty() {
                self.script.fault_text = format!("script '{}': too much work in one frame", self.program.name());
            }
        }
        self.script.work.saturating_sub(before)
    }

    /// Hands out what players' games sent. That has units of its own: players can't cause a fault. What doesn't fit into
    /// them is dropped. Returns what it used.
    pub fn hear_players(&mut self, left: u32) -> u32 {
        if !self.script.started || self.script.from_players.is_empty() {
            return 0;
        }
        let own = std::mem::take(&mut self.script.work);
        self.script.cap = left;
        self.delivering = true;
        let mut events = std::mem::take(&mut self.script.from_players);
        self.hand_out(&mut events, left);
        self.script.from_players = events;
        std::mem::replace(&mut self.script.work, own)
    }

    /// Begins the script's first threads, then those for the server's events, with at most `left` units of work. Returns
    /// what it used.
    pub fn hear(&mut self, left: u32) -> u32 {
        let before = self.open(left);
        self.delivering = true;
        if !self.script.started {
            self.script.started = true;
            self.arm_starts(On::Init);
            // As in the game, those have run once and may have ended before the others begin.
            self.run_threads();
            self.arm_starts(On::Start);
        }
        if !self.script.from_server.is_empty() {
            let mut events = std::mem::take(&mut self.script.from_server);
            self.hand_out(&mut events, self.limits.script_work);
            self.script.from_server = events;
        }
        self.close(before)
    }

    /// Runs the script's threads with at most `left` units of work. Returns what it used.
    pub fn run(&mut self, left: u32) -> u32 {
        let before = self.open(left);
        self.script.wake = i64::MAX;
        self.script.rest = Rest::default();
        self.script.turn = Turn {
            number: self.script.turn.number.wrapping_add(1),
            timer: i64::MAX,
            last: self.script.turn.last,
            ..Turn::default()
        };
        self.run_threads();
        if self.over() {
            self.script.wake = 0;
            self.script.turn.moved = true;
        }
        if self.script.wake == 0 {
            self.rest();
        }
        self.close(before)
    }

    /// The script would look again in the next frame. If two turns in a row left everything as it was, and nothing they
    /// read has changed in between, it needn't before something does.
    fn rest(&mut self) {
        let turn = &self.script.turn;
        let idle = !turn.moved && turn.begun == 0 && turn.reads & ANYTHING == 0;
        let rest = idle.then(|| Rest {
            reads: turn.reads,
            versions: self.shared.versions(turn.reads, self.host),
        });
        if rest.is_some() && rest == turn.last {
            self.script.wake = turn.timer;
            self.script.rest = rest.unwrap_or_default();
        }
        self.script.turn.last = rest;
    }

    fn arm_starts(&mut self, on: On) {
        for (k, start) in self.program.starts.iter().enumerate() {
            if start.on == on {
                let thread = Thread {
                    step: start.step,
                    start: k as u16,
                    init: on == On::Init,
                    ..IDLE
                };
                self.script
                    .arm(self.shared.now, thread, self.program.threads);
            }
        }
    }

    fn run_threads(&mut self) {
        let mut from = 0;
        while let Some(t) = self.script.busy.next(from) {
            if self.over() {
                break;
            }
            if self.script.thread(t).is_some_and(|t| !t.nested) {
                self.run_thread(t);
            }
            from = t + 1;
        }
    }

    fn over(&self) -> bool {
        self.shared.late || self.script.work > self.script.cap
    }

    /// Hands out events until the work is used up. What is left over is dropped if the script used up its full share,
    /// else it waits for the next frame.
    fn hand_out(&mut self, events: &mut Vec<Event>, full_share: u32) {
        let mut done = 0;
        for event in events.iter() {
            if self.over() {
                break;
            }
            self.deliver(*event);
            done += 1;
        }
        if done < events.len() && !self.shared.late && self.script.cap == full_share {
            self.script.dropped = self
                .script
                .dropped
                .saturating_add((events.len() - done) as u32);
            events.clear();
        } else {
            events.drain(..done);
        }
    }

    /// Hands out one event. The host's clock can't stop this halfway: some starts would hear the event and some never.
    fn deliver(&mut self, event: Event) {
        self.script.turn.moved = true;
        let handing_over = std::mem::replace(&mut self.delivering, true);
        self.reach_listeners(event);
        self.delivering = handing_over;
        if !handing_over {
            self.shared.late |= std::mem::take(&mut self.shared.late_after);
        }
    }

    /// An event reaches the threads that wait for it, then the starts.
    fn reach_listeners(&mut self, event: Event) {
        self.script.work += price::EVENT;
        let p = self.program;
        let Some(listener) = p.listener(event.name) else {
            return;
        };
        if listener.waits {
            let mut from = 0;
            while let Some(t) = self.script.busy.next(from) {
                self.script.work += u32::from(t % 2 == 0);
                if self.over() {
                    return;
                }
                let thread = self.script.thread(t);
                let step = thread.and_then(|t| p.steps.get(t.step as usize));
                if let Some(Do::WaitEvent {
                    event: name,
                    actor,
                    component,
                }) = step.map(|s| &s.what)
                {
                    let cause = Cause::of(event);
                    if *name == event.name
                        && self.fits(*actor, event.object, t, cause)
                        && self.fits(*component, event.module, t, cause)
                    {
                        if let Some(thread) = self.script.thread_mut(t) {
                            thread.count = 1;
                            self.script.wake = 0;
                        }
                    }
                }
                from = t + 1;
            }
        }
        for k in &listener.starts {
            self.script.work += price::EVENT;
            if self.over() {
                return;
            }
            let Some(start) = p.starts.get(usize::from(*k)) else {
                continue;
            };
            if self.wants(start, *k, event) && !self.over() {
                self.script.arm(
                    self.shared.now,
                    Thread {
                        step: start.step,
                        cause: Cause::of(event),
                        start: *k,
                        ..IDLE
                    },
                    p.threads,
                );
            }
        }
    }

    fn wants(&mut self, start: &Start, k: u16, event: Event) -> bool {
        let began = self
            .script
            .of_start
            .get(usize::from(k))
            .copied()
            .unwrap_or(0);
        let cause = Cause::of(event);
        began < start.limit
            && self.fits(start.actor, event.object, NOBODY, cause)
            && self.fits(start.component, event.module, NOBODY, cause)
            && (start.gate == Arg::None || {
                self.look_from(NOBODY, cause);
                self.get(start.gate).flag()
            })
    }

    /// Whether a filter lets this one through. As in the game, a variable that holds "nobody" lets only events about
    /// nobody through, not all of them.
    fn fits(&mut self, filter: Arg, who: u64, thread: u16, cause: Cause) -> bool {
        filter == Arg::None || {
            self.look_from(thread, cause);
            self.get(filter).symbol() == who
        }
    }

    /// Runs a thread until it waits or ends. Loops and calls run their bodies in here too: a thread that waits for a
    /// body is climbed back to when the body's thread has stopped. No recursion, so nesting costs no stack.
    fn run_thread(&mut self, root: u16) {
        let mut t = root;
        loop {
            let mut body = self.script.thread(t).map_or(NOBODY, |t| t.body);
            match self.look(t) {
                None => return,
                Some(Look::Run(inner)) => {
                    t = inner;
                    continue;
                }
                Some(Look::Go(step)) if self.go(t, step) => continue,
                Some(Look::Go(_) | Look::Wait) => {}
            }
            loop {
                if t == root {
                    return;
                }
                let Some(around) = self.script.body(body) else {
                    return;
                };
                t = around.owner;
                if around.alive == 0 {
                    break;
                }
                body = self.script.thread(t).map_or(NOBODY, |t| t.body);
            }
        }
    }

    fn is_once(&self, start: u16) -> bool {
        self.program
            .starts
            .get(usize::from(start))
            .is_some_and(|s| s.once)
    }

    /// Moves a thread on. False: it has ended.
    fn go(&mut self, t: u16, step: u32) -> bool {
        let turn = self.script.turn.number;
        let Some(thread) = self.script.threads.get_mut(usize::from(t)) else {
            return false;
        };
        let begun_now = thread.turn == turn;
        self.script.turn.moved |= !begun_now;
        if step != NOWHERE {
            (thread.step, thread.arrived, thread.waits, thread.count) =
                (step, self.shared.now, NOBODY, 0);
            return true;
        }
        let ended = std::mem::replace(thread, IDLE);
        self.script.turn.begun -= i32::from(begun_now);
        self.script.busy.give(t);
        let once = self.is_once(ended.start);
        if let Some(count) = self
            .script
            .of_start
            .get_mut(usize::from(ended.start))
            .filter(|_| !once)
        {
            *count = count.saturating_sub(1);
        }
        if let Some(body) = self.script.bodies.get_mut(usize::from(ended.body)) {
            body.alive = body.alive.saturating_sub(1);
            if body.first == t {
                body.first = NOBODY;
            }
            if body.alive == 0 {
                self.script.wake = 0;
                if body.owner == NOBODY {
                    match body.reply.take() {
                        // It keeps its room until the outputs are fetched, after this script's turn.
                        Some(to) => self.shared.answers.push(Answer {
                            to,
                            from: Some((self.script.id, ended.body)),
                        }),
                        None => self.script.rooms.give(ended.body),
                    }
                }
            }
        }
        false
    }

    /// Looks at the step a thread is at. None: the work or the time is used up. Then nothing has happened, and the step
    /// is looked at again next frame; so everything here asks first and acts after.
    fn look(&mut self, t: u16) -> Option<Look> {
        let p = self.program;
        let thread = self.script.thread(t).copied()?;
        let step = p.steps.get(thread.step as usize)?;
        self.pay_for_step(step.id.as_ref(), step.name.as_ref())?;
        let exit = |k: usize| Look::Go(step.next.get(k).copied().unwrap_or(NOWHERE));
        let mut ended = None;
        if thread.waits != NOBODY {
            let body = self.script.body(thread.waits)?;
            if body.alive > 0 {
                return Some(if body.first == NOBODY {
                    Look::Wait
                } else {
                    Look::Run(body.first)
                });
            }
            ended = Some(thread.waits);
        }
        self.look_from(t, thread.cause);
        let since = self.shared.now - thread.arrived;
        let asks_for_inputs = match step.what {
            Do::RandomDelay(..) | Do::CallElsewhere { .. } => thread.count == 0,
            Do::While(_) | Do::Call { .. } => ended.is_none(),
            _ => true,
        };
        if asks_for_inputs {
            self.make_ready(step);
        }

        Some(match &step.what {
            Do::Branch(condition) => exit(usize::from(!self.value(*condition)?.flag())),
            Do::Set(variable, value) => {
                let value = self.value(*value)?;
                let text = self.script.text(value);
                self.script.assign(usize::from(*variable), value, text);
                exit(0)
            }
            Do::SetLanes(variable, lanes) => {
                let value = Value::Vector(self.vector(lanes)?);
                self.script
                    .assign(usize::from(*variable), value, Text::EMPTY);
                exit(0)
            }
            Do::SetElsewhere(address, value) => {
                let value = self.get(*value);
                self.assign_elsewhere(address, value)?;
                exit(0)
            }
            Do::SetLanesElsewhere(address, lanes) => {
                let value = Value::Vector(self.vector(lanes)?);
                self.assign_elsewhere(address, value)?;
                exit(0)
            }
            Do::Delay(_) | Do::RandomDelay(..) | Do::NextFrame if thread.init => exit(0),
            Do::Delay(time) => {
                let length = self.value(*time)?.real();
                if (since as f32 / 1_000_000.0) < length {
                    let end = thread
                        .arrived
                        .saturating_add((f64::from(length) * 1e6) as i64);
                    // Cut to whole microseconds that can lie a moment before the real end.
                    let known = self.steady(*time) && end > self.shared.now;
                    return Some(self.sleep(if known { end } else { 0 }));
                }
                exit(0)
            }
            Do::RandomDelay(low, high) => {
                let mut ms = thread.count - 1;
                if ms < 0 {
                    let low = f64::from(self.get(*low).real());
                    let high = f64::from(self.value(*high)?.real());
                    let part = self.script.draw(1001) as f64 / 1000.0;
                    ms = ((low + (high - low).max(0.0) * part) * 1000.0).clamp(0.0, 2e9) as i32;
                    self.count(t, ms + 1);
                }
                let length = i64::from(ms) * 1000;
                if since < length {
                    return Some(self.sleep(thread.arrived.saturating_add(length)));
                }
                exit(0)
            }
            Do::NextFrame if since == 0 => self.sleep(0),
            Do::Until(condition) if !self.value(*condition)?.flag() => {
                if self.steady(*condition) {
                    self.sleep(i64::MAX)
                } else {
                    self.look_again()
                }
            }
            Do::WaitEvent { .. } if thread.count == 0 => self.sleep(i64::MAX),
            Do::NextFrame | Do::Until(_) | Do::WaitEvent { .. } => exit(0),
            // The condition is read before each round, one round a frame at most.
            Do::While(_) if ended.is_some() => {
                self.leave_body(t, ended);
                self.look_again()
            }
            Do::While(condition) => {
                if *condition != Arg::None && !self.value(*condition)?.flag() {
                    exit(1)
                } else {
                    self.begin(t, &thread, step.next.first(), 0, None)
                }
            }
            Do::For(count) | Do::Repeat(count) => {
                let rounds = if *count == Arg::None {
                    i32::MAX
                } else {
                    self.value(*count)?.int()
                };
                let mut round = thread.count;
                let one_a_frame = matches!(step.what, Do::Repeat(_));
                let body = step.next.first().filter(|s| **s != NOWHERE);
                if ended.is_some() || body.is_none() && one_a_frame && round < rounds {
                    self.leave_body(t, ended);
                    round = round.saturating_add(1);
                    self.count(t, round);
                    if one_a_frame && body.is_none() {
                        return Some(self.sleep(0));
                    }
                }
                if round >= rounds || body.is_none() {
                    exit(1)
                } else {
                    let round = self.begin(t, &thread, body, round, None);
                    match round {
                        Look::Run(first) if one_a_frame => self.on_its_own(first),
                        round => round,
                    }
                }
            }
            Do::Fork => {
                self.beside(&thread, step.next.get(1), p.threads);
                exit(0)
            }
            Do::Join(count, counter) => {
                let count = self.value(*count)?.int();
                let arrived = self.counter(*counter);
                *arrived = arrived.saturating_add(1);
                if i64::from(*arrived) >= i64::from(count) {
                    *arrived = 0;
                    exit(0)
                } else {
                    exit(1)
                }
            }
            Do::Toggle(counter) => {
                let turn = self.counter(*counter);
                *turn ^= 1;
                exit(usize::from(*turn == 0))
            }
            Do::Shuffle(counter) => {
                let exits = step.next.len();
                let mut used = *self.counter(*counter);
                if used.count_ones() as usize >= exits {
                    used = 0;
                }
                let free = exits as u64 - u64::from(used.count_ones());
                let pick = self.script.draw(free) as usize;
                let k = (0..exits)
                    .filter(|k| used >> k & 1 == 0)
                    .nth(pick)
                    .unwrap_or(0);
                *self.counter(*counter) = used | 1 << k;
                exit(k)
            }
            Do::Chance => exit(self.script.draw(step.next.len() as u64) as usize),
            Do::Switch(value, cases) => {
                let symbol = self.value(*value)?.symbol();
                self.script.work += cases.len() as u32 / 4;
                let case = |wanted| cases.iter().find(|c| c.0 == wanted).map(|c| c.1);
                match case(symbol).or_else(|| case(u64::MAX)) {
                    Some(NOWHERE) => Look::Go(NOWHERE),
                    Some(k) => exit(k as usize),
                    None => exit(0),
                }
            }
            Do::Call {
                function,
                call,
                args,
            } => {
                if let Some(body) = ended {
                    self.keep_results(*call, body);
                    self.leave_body(t, ended);
                    return Some(exit(0));
                }
                let params = p.params as u32 / price::PARAMS_A_UNIT;
                self.script.work = self.script.work.saturating_add(params);
                let from = self.gather(*args);
                let look = match p.functions.get(usize::from(*function)) {
                    _ if self.over() => None,
                    Some(f) if f.step != NOWHERE => {
                        Some(self.begin(t, &thread, Some(&f.step), 0, Some(from)))
                    }
                    _ => Some(exit(0)),
                };
                self.shared.inputs.truncate(from);
                return look;
            }
            Do::Give(k, value) => {
                let value = self.value(*value)?;
                if let Some(scope) = self.scope() {
                    let turn = self.script.turn.number;
                    let stays = self.script.body(scope).is_none_or(|b| b.turn != turn);
                    self.script.turn.moved |= stays;
                    let value =
                        self.script
                            .keep(p, Keeper::Body(scope), usize::from(*k), value, |s| {
                                s.text(value)
                            });
                    if let Some(place) = self.script.param(p.params, scope, usize::from(*k)) {
                        *place = value;
                    }
                    self.script.wake = 0;
                }
                exit(0)
            }
            Do::CallElsewhere { to, wait, args, .. } => match thread.count {
                0 => self.call_elsewhere(t, to, *wait, *args, exit(0))?,
                1 => self.sleep(i64::MAX),
                _ => exit(0),
            },
            Do::Timeline(clips, end) => {
                for (start, clip) in clips.iter().skip(thread.count as usize) {
                    if *start > since {
                        return Some(self.sleep(thread.arrived.saturating_add(*start)));
                    }
                    self.pay_for_step(step.id.as_ref(), step.name.as_ref())?;
                    let end = self.seats_for(t);
                    if *clip != NOWHERE && !self.beside(&thread, Some(clip), end) {
                        return Some(self.sleep(0));
                    }
                    let begun = self.script.thread(t)?.count;
                    self.count(t, begun + 1);
                }
                if since < *end {
                    self.sleep(thread.arrived.saturating_add(*end))
                } else {
                    exit(0)
                }
            }
            Do::SendHere {
                event,
                object,
                component,
            } => {
                let or_nobody = |arg: Arg, value: Value| {
                    if arg == Arg::None {
                        Event::NOBODY
                    } else {
                        value.symbol()
                    }
                };
                let object = or_nobody(*object, self.get(*object));
                let module = or_nobody(*component, self.get(*component));
                let name = self.value(*event)?.symbol();
                self.deliver(Event {
                    name,
                    object,
                    module,
                    sender: Event::NOBODY,
                });
                exit(0)
            }
            Do::Send {
                event,
                object,
                component,
            } => {
                let own = self.script.actor;
                let object = self.get(*object).somebody().unwrap_or(own);
                let module = self.get(*component).somebody();
                let module = module.unwrap_or(if object == own {
                    self.script.module
                } else {
                    Event::NOBODY
                });
                let name = self.value(*event)?.symbol();
                self.send(Event {
                    name,
                    object,
                    module,
                    sender: Event::NOBODY,
                });
                exit(0)
            }
            Do::Act {
                act,
                row,
                args,
                price,
                tells,
                reads,
            } => {
                self.script.turn.reads |= reads;
                let from = self.gather(*args);
                let event = tells.and_then(|k| self.shared.inputs.get(from + k));
                let event = event.map(|name| Event::new(name.symbol(), Event::NOBODY));
                let listeners = event.map_or(0, |event| self.listeners(&event));
                self.script.work = self
                    .script
                    .work
                    .saturating_add(price.saturating_add(listeners));
                if self.over() {
                    self.shared.inputs.truncate(from);
                    return None;
                }
                let result = act(
                    self.host,
                    &call(
                        self.script,
                        self.shared.now,
                        *row,
                        self.shared.inputs.get(from..).unwrap_or(&[]),
                        since,
                        thread.cause,
                    ),
                );
                self.shared.inputs.truncate(from);
                self.pay_extra(*price);
                match result {
                    Act::Done => exit(0),
                    Act::Exit(k) => exit(usize::from(k)),
                    Act::Wait => self.sleep(0),
                    dropped @ (Act::Dropped | Act::NotSent) => {
                        if !std::mem::replace(&mut self.script.told_dropped, true) {
                            let news = format!(
                                "script '{}': one of the server's limits is reached and a step was dropped, at step {} ({})",
                                self.program.name(),
                                step.id,
                                step.name
                            );
                            self.shared.tell(news);
                        }
                        if dropped == Act::Dropped && self.script.floods(self.shared.now, self.limits) {
                            self.script.stopped = true;
                            self.script.fault_text = format!(
                                "script '{}': the server had to drop its steps for {} s without a pause, at step {} ({})",
                                self.program.name(),
                                self.limits.flood_us / 1_000_000,
                                step.id,
                                step.name
                            );
                        }
                        exit(0)
                    }
                }
            }
            Do::Skip => exit(0),
            Do::End => Look::Go(NOWHERE),
        })
    }

    /// One unit for a step, and now and then a look at the host's clock.
    fn pay_for_step(&mut self, id: &str, name: &str) -> Option<()> {
        self.script.work += price::STEP;
        self.look_at_clock();
        if self.over() {
            if !self.shared.late {
                self.note_fault("too much work in one frame", id, name);
            }
            return None;
        }
        Some(())
    }

    fn look_at_clock(&mut self) {
        self.shared.looks += 1;
        if self.shared.looks >= 64 {
            self.ask_clock();
        }
    }

    fn ask_clock(&mut self) {
        self.shared.looks = 0;
        if self.host.out_of_time() {
            let late = if self.delivering {
                &mut self.shared.late_after
            } else {
                &mut self.shared.late
            };
            *late = true;
        }
    }

    /// After a step or question of the server: what it did beyond its `price`.
    #[inline(always)]
    fn pay_extra(&mut self, price: u32) {
        let extra = self.host.extra_work();
        if extra | price >= price::CLOCK {
            self.pay_much(extra, price);
        } else {
            self.script.work = self.script.work.saturating_add(extra);
        }
    }

    #[cold]
    fn pay_much(&mut self, extra: u32, price: u32) {
        self.script.work = self.script.work.saturating_add(extra);
        let steps = extra.saturating_add(price) / price::CLOCK;
        self.shared.looks = self.shared.looks.saturating_add(steps);
        if self.shared.looks >= 64 {
            self.ask_clock();
        }
    }

    /// Keeps the first reason only: a script is stopped after several, and the first says most.
    fn note_fault(&mut self, what: &str, id: &str, name: &str) {
        if self.script.fault_text.is_empty() {
            self.script.fault_text = format!(
                "script '{}': {what}, at step {id} ({name})",
                self.program.name()
            );
        }
    }

    fn sleep(&mut self, until: i64) -> Look {
        self.script.wake = self.script.wake.min(until);
        self.script.turn.timer = self.script.turn.timer.min(until);
        Look::Wait
    }

    /// Next frame, or as soon as something that was read in this turn is another.
    fn look_again(&mut self) -> Look {
        self.script.wake = 0;
        Look::Wait
    }

    fn steady(&self, arg: Arg) -> bool {
        match arg {
            Arg::Node(n) => self.program.nodes.get(n as usize).is_some_and(|n| n.steady),
            _ => true,
        }
    }

    fn count(&mut self, t: u16, count: i32) {
        let turn = self.script.turn.number;
        if let Some(thread) = self.script.threads.get_mut(usize::from(t)) {
            thread.count = count;
            self.script.turn.moved |= thread.turn != turn;
        }
    }

    fn counter(&mut self, k: u16) -> &mut u32 {
        self.script.turn.moved = true;
        // Every step that counts got a counter when the program was loaded; the other branch is never taken.
        match self.script.counters.get_mut(usize::from(k)) {
            Some(counter) => counter,
            None => &mut self.script.dropped,
        }
    }

    /// Begins a body that `t` waits for. A function's inputs lie in `shared.inputs`, from `inputs` on. Without a free thread, or too deep, it tries again next frame.
    fn begin(
        &mut self,
        t: u16,
        from: &Thread,
        step: Option<&u32>,
        round: i32,
        inputs: Option<usize>,
    ) -> Look {
        let step = step.copied().unwrap_or(NOWHERE);
        if step == NOWHERE || from.depth >= self.limits.nesting {
            return self.sleep(0);
        }
        let Some(b) = self.script.rooms.take(self.program.seats) else {
            return self.sleep(0);
        };
        let thread = Thread {
            step,
            body: b,
            round,
            cause: from.cause,
            depth: from.depth + 1,
            nested: true,
            ..IDLE
        };
        let end = self.seats_for(t);
        let Some(first) = self.script.arm(self.shared.now, thread, end) else {
            self.script.rooms.give(b);
            return self.sleep(0);
        };
        let mut body = Body {
            scope: b,
            alive: 1,
            first,
            owner: t,
            reply: None,
            turn: self.script.turn.number,
        };
        if let Some(from) = inputs {
            let inputs = self.shared.inputs.get(from..).unwrap_or(&[]);
            self.script
                .begin_function(self.program, b, body, inputs, |s, k| {
                    s.text(inputs.get(k).copied().unwrap_or_default())
                });
        } else {
            body.scope = self.scope().unwrap_or(NOBODY);
            put(&mut self.script.bodies, usize::from(b), body, NO_BODY);
        }
        if let Some(thread) = self.script.thread_mut(t) {
            thread.waits = b;
        }
        Look::Run(first)
    }

    /// The end of the seats that what thread `t` begins may take. The spare ones are for one thread and those it waits
    /// for: they are enough for these, so they come free again.
    fn seats_for(&mut self, t: u16) -> usize {
        let p = self.program;
        let spare = p.threads as u16;
        if self.script.busy.next(spare).is_none() {
            return p.seats;
        }
        let mut t = t;
        while t < spare {
            self.script.work += 1;
            let body = self.script.thread(t).map_or(NOBODY, |t| t.body);
            match self.script.body(body) {
                Some(around) => t = around.owner,
                None => return p.threads,
            }
        }
        if t == NOBODY { p.threads } else { p.seats }
    }

    /// A round of Repeat: unlike other bodies its first thread waits for its turn in the frame, as in the game.
    fn on_its_own(&mut self, first: u16) -> Look {
        if let Some(thread) = self.script.thread_mut(first) {
            thread.nested = false;
            let body = thread.body;
            if let Some(body) = self.script.body_mut(body) {
                body.first = NOBODY;
            }
        }
        Look::Wait
    }

    /// The body a thread waited for has ended; its room is free again.
    fn leave_body(&mut self, t: u16, body: Option<u16>) {
        if let (Some(body), Some(thread)) = (body, self.script.thread_mut(t)) {
            thread.waits = NOBODY;
            self.script.rooms.give(body);
        }
    }

    /// Another thread beside this one, part of the same body, but not of a loop's round: as in the game, its loop number
    /// is 0. A start that counts for ever doesn't count it. False: no thread was free.
    fn beside(&mut self, from: &Thread, step: Option<&u32>, end: usize) -> bool {
        let step = step.copied().unwrap_or(NOWHERE);
        let start = if self.is_once(from.start) {
            NO_START
        } else {
            from.start
        };
        let thread = Thread {
            step,
            waits: NOBODY,
            count: 0,
            round: 0,
            start,
            nested: false,
            init: false,
            ..*from
        };
        if self.script.arm(self.shared.now, thread, end).is_none() {
            return false;
        }
        if let Some(body) = self.script.body_mut(from.body) {
            body.alive += 1;
        }
        true
    }

    /// The body that holds the inputs of the function the thread runs in.
    fn scope(&self) -> Option<u16> {
        let thread = self.script.thread(self.thread)?;
        let body = self.script.body(thread.body);
        body.map(|b| b.scope).filter(|b| *b != NOBODY)
    }

    fn keep_results(&mut self, call: u16, body: u16) {
        let p = self.program;
        for k in 0..p.params {
            let value = self.script.param(p.params, body, k).copied();
            let value = value.unwrap_or_default();
            let value = self
                .script
                .keep(p, Keeper::Call(call), k, value, |s| s.text(value));
            // A text keeps its place when its letters change.
            let same = value.same_bits(self.result(call, k as u8));
            self.script.turn.moved |= !same || matches!(value, Value::Text(_));
            put_result(&mut self.script.results, p, call, k, value);
        }
        self.script.wake = 0;
    }

    /// `next`: where it goes on in the same frame if there is nothing to wait for.
    fn call_elsewhere(
        &mut self,
        t: u16,
        to: &Address,
        wait: Arg,
        args: Span,
        next: Look,
    ) -> Option<Look> {
        let place = self.script.calls_out.len();
        if place >= CALLS_OUT {
            return Some(self.sleep(0));
        }
        let (actor, component) = (
            self.get(to.actor).somebody(),
            self.get(to.component).somebody(),
        );
        let function = self.get(to.hash).symbol();
        let wait = wait == Arg::None || self.get(wait).flag();
        let mut args = self.params(args)?;
        self.script.work = self.script.work.saturating_add(price::FIND);
        let functions = &self.shared.functions;
        let to = functions.find(actor.unwrap_or(self.script.actor), function, component);
        let to = to.or_else(|| {
            let anywhere = self.shared.any_function.get(function);
            anywhere.first().filter(|_| actor.is_none()).map(|f| f.1)
        });
        let Some(to) = to else {
            return Some(next);
        };
        // Twelve values are copied twice, each with the text it may be.
        self.script.work = self.script.work.saturating_add(PARAMS as u32);
        for (k, arg) in args.iter_mut().enumerate() {
            let value = *arg;
            *arg = self
                .script
                .keep(self.program, Keeper::CallOut(place), k, value, |s| {
                    s.text(value)
                });
        }
        let reply = wait.then_some(Reply {
            script: self.script.id,
            thread: t,
        });
        self.script.turn.moved = true;
        self.script.calls_out.push(CallOut { to, args, reply });
        if !wait {
            return Some(next);
        }
        self.count(t, 1);
        Some(self.sleep(i64::MAX))
    }

    /// Every script that listens costs the sender one unit.
    fn listeners(&self, event: &Event) -> u32 {
        self.shared.listeners.of(event).count() as u32
    }

    fn send(&mut self, event: Event) {
        self.script.turn.moved = true;
        let listeners = self.listeners(&event);
        self.script.work = self.script.work.saturating_add(listeners);
        if self.shared.sent.len() < MOST_SENT {
            self.shared.sent.push(event);
        } else {
            self.script.dropped = self.script.dropped.saturating_add(1);
        }
    }

    /// The script and variable an address means.
    fn find_elsewhere(&mut self, address: &Address) -> Option<Place> {
        let actor = self.get(address.actor);
        let component = self.get(address.component);
        let hash = self.get(address.hash);
        self.find_variable(actor, component, hash)
    }

    fn find_variable(&self, actor: Value, component: Value, hash: Value) -> Option<Place> {
        let actor = actor.somebody().unwrap_or(self.script.actor);
        let variables = &self.shared.variables;
        variables.find(actor, hash.symbol(), component.somebody())
    }

    fn script_number(&mut self, id: u32) -> Option<&mut Script> {
        let id = id as usize;
        match id.checked_sub(self.before.len()) {
            None => self.before.get_mut(id),
            Some(0) => Some(self.script),
            Some(k) => self.after.get_mut(k - 1),
        }
    }

    fn assign_elsewhere(&mut self, address: &Address, value: Value) -> Option<()> {
        self.script.work = self.script.work.saturating_add(price::FIND);
        let place = self.find_elsewhere(address);
        if self.over() {
            return None;
        }
        let Some((script, variable)) = place else {
            return Some(());
        };
        let text = self.script.text(value);
        // Writing the same again changes nothing, as long as nobody else writes there.
        self.script.turn.reads |= OTHER_SCRIPTS;
        let Some(other) = self.script_number(script) else {
            return Some(());
        };
        other.watched = true;
        let before = std::mem::take(&mut other.assigned);
        other.assign(variable as usize, value, text);
        if std::mem::replace(&mut other.assigned, before) {
            self.script.turn.moved = true;
            self.shared.assigned += 1;
            self.shared.wake(script as usize);
        }
        Some(())
    }

    /// Works out all inputs of the step at once, if it has instructions for that and enough work is left for certain.
    fn make_ready(&mut self, step: &Step<H>) {
        let Some(block) = &step.inputs else {
            return;
        };
        if self.script.work.saturating_add(block.most) <= self.script.cap {
            self.follow(block);
            self.ready = true;
        }
    }

    /// Follows a row of instructions. Does what `work_out` does for each input, but can't run out of work.
    #[inline(never)]
    fn follow(&mut self, block: &Block) {
        let p = self.program;
        let code = p.flat.code.get(block.from as usize..block.to as usize);
        let code = code.unwrap_or(&[]);
        let mut cells = std::mem::take(&mut self.desk.cells);
        let mut loose = std::mem::take(&mut self.desk.loose);
        let mut work = block.work;
        let mut at = 0;
        while let Some(ins) = code.get(at) {
            at += 1;
            match *ins {
                Ins::Sum { op, to, a, b, c } => {
                    let [a, b, c] = [a, b, c].map(|k| read(&cells, k));
                    write(&mut cells, to, ops::sum_cells(op, a, b, c));
                }
                Ins::Sums { op, count, from } => {
                    let from = from as usize;
                    let rows = p.flat.sums.get(from..from + usize::from(count));
                    ops::sums(op, rows.unwrap_or(&[]), &mut cells);
                }
                Ins::Clear { from, count } => {
                    let from = usize::from(from);
                    let marks = cells.get_mut(from..from + usize::from(count));
                    marks.unwrap_or(&mut []).fill(0);
                }
                Ins::Copy { to, a } => {
                    let value = read(&cells, a);
                    write(&mut cells, to, value);
                }
                Ins::CopyLoose { to, a } => {
                    let value = read(&loose, a);
                    write(&mut loose, to, value);
                }
                Ins::RealToFlag { to, a } => {
                    let flag = real_of(read(&cells, a)) != 0.0;
                    write(&mut cells, to, u64::from(flag));
                }
                Ins::IntToSymbol { to, a } => {
                    let int = read(&cells, a) as i32;
                    write(&mut cells, to, i64::from(int) as u64);
                }
                Ins::Fix { to, a, of } => write(&mut cells, to, read(&loose, a).cell(of)),
                Ins::Loosen { to, a, of } => write(&mut loose, to, of.value(read(&cells, a))),
                Ins::SameLoose { to, a, b } => {
                    let same = ops::same(read(&loose, a), read(&loose, b));
                    write(&mut cells, to, u64::from(same));
                }
                Ins::Lane { to, a, lane } => {
                    let real = Value::Real(read(&loose, a).lane(usize::from(lane)));
                    write(&mut cells, to, real.cell(Type::Real));
                }
                Ins::Variable { to, variable, of } => {
                    let value = self.script.value(usize::from(variable));
                    write(&mut cells, to, value.cell(of));
                }
                Ins::VariableLoose { to, variable } => {
                    let value = self.script.value(usize::from(variable));
                    write(&mut loose, to, value);
                }
                Ins::Param { to, k } => {
                    let value = self.param(usize::from(k));
                    write(&mut loose, to, value);
                }
                Ins::Result { to, call, output } => {
                    write(&mut loose, to, self.result(call, output));
                }
                Ins::Sender { to } => write(&mut cells, to, self.cause.sender),
                Ins::Own { own, to, a, b } => {
                    let [low, high] = [a, b].map(|k| Type::Int.value(read(&cells, k)));
                    let value = self.own(own, low, high);
                    write(&mut cells, to, value.cell(own.gives()));
                }
                Ins::Letters { node, a, b, c } => {
                    if let Some(Node::Letters(op, _, place)) = p.node(node) {
                        let inputs = [a, b, c].map(|k| read(&loose, k));
                        let value = self.letters(*op, inputs, *place);
                        write(&mut loose, p.flat.cell(node), value);
                    }
                }
                Ins::PickLoose { to, a, b, c } => {
                    let value = read(&loose, if read(&cells, a) != 0 { b } else { c });
                    write(&mut loose, to, value);
                }
                Ins::Input { to, a, of } => {
                    let value = match of {
                        Type::Loose => read(&loose, a),
                        _ => of.value(read(&cells, a)),
                    };
                    write(&mut loose, to, value);
                }
                Ins::Clock => self.look_at_clock(),
                Ins::Ask {
                    node,
                    from,
                    count,
                    clock,
                } => {
                    if clock {
                        self.look_at_clock();
                    }
                    let from = usize::from(from);
                    let inputs = loose.get(from..from + usize::from(count));
                    let value = self.ask(node, inputs.unwrap_or(&[]));
                    write(&mut loose, p.flat.cell(node), value);
                }
                Ins::AskAs {
                    node,
                    from,
                    count,
                    clock,
                    to,
                    of,
                } => {
                    if clock {
                        self.look_at_clock();
                    }
                    let from = usize::from(from);
                    let inputs = loose.get(from..from + usize::from(count));
                    let value = self.ask(node, inputs.unwrap_or(&[]));
                    write(&mut cells, to, value.cell(of));
                }
                Ins::Elsewhere {
                    node,
                    actor,
                    component,
                    hash,
                } => {
                    if let Some(Node::Elsewhere(_, lane, place)) = p.node(node) {
                        let [actor, component, hash] =
                            [actor, component, hash].map(|k| Value::Symbol(read(&cells, k)));
                        let found = self.find_variable(actor, component, hash);
                        let value = self.elsewhere(found, *lane, *place);
                        write(&mut loose, p.flat.cell(node), value);
                    }
                }
                Ins::Work(units) => work += u32::from(units),
                Ins::Skip(by) => at += usize::from(by),
                Ins::SkipIf { a, by } => {
                    if read(&cells, a) != 0 {
                        at += usize::from(by);
                    }
                }
                Ins::SkipUnless { a, by } => {
                    if read(&cells, a) == 0 {
                        at += usize::from(by);
                    }
                }
            }
        }
        (self.desk.cells, self.desk.loose) = (cells, loose);
        self.script.work = self.script.work.saturating_add(work);
    }

    /// Asks the host. Gets nothing once the time is used up.
    #[inline(always)]
    fn ask(&mut self, node: u16, inputs: &[Value]) -> Value {
        let in_time = !self.shared.late;
        let since = self.since();
        let now = self.shared.now;
        let priced = self.program.nodes.get(usize::from(node));
        self.script.turn.reads |= priced.map_or(0, |n| n.reads);
        let asked = |row: u16| call(self.script, now, row, inputs, since, self.cause);
        let value = match priced.map(|n| &n.node) {
            Some(Node::Ask(ask, row, _)) if in_time => match ask(self.host, &asked(*row)) {
                Value::Text(_) => Value::None,
                value => value,
            },
            Some(Node::AskText(ask, row, _, place)) => {
                if in_time {
                    let text = ask(self.host, &asked(*row));
                    self.script.put_text(*place, text);
                }
                Value::Text(*place)
            }
            _ => Value::None,
        };
        self.pay_extra(0);
        value
    }

    /// A value that `make_ready` has worked out.
    fn worked_out(&self, n: u32) -> Value {
        match self.program.flat.homes.get(n as usize) {
            Some((Type::Loose, k)) => read(&self.desk.loose, *k),
            Some((of, k)) => of.value(read(&self.desk.cells, *k)),
            None => Value::None,
        }
    }

    fn look_from(&mut self, thread: u16, cause: Cause) {
        (self.thread, self.cause) = (thread, cause);
        self.ready = false;
        self.shared.look = self.shared.look.wrapping_add(1);
        if self.shared.look == 0 {
            self.shared.known.fill((0, Value::None));
            self.shared.look = 1;
        }
    }

    /// An input of the step being looked at. None: the work was used up on the way.
    fn value(&mut self, arg: Arg) -> Option<Value> {
        let value = self.get(arg);
        (!self.over()).then_some(value)
    }

    fn vector(&mut self, lanes: &[Arg; 4]) -> Option<[f32; 4]> {
        let vector = lanes.map(|lane| self.get(lane).real());
        (!self.over()).then_some(vector)
    }

    fn params(&mut self, args: Span) -> Option<[Value; PARAMS]> {
        let mut params = [Value::None; PARAMS];
        for (param, arg) in params.iter_mut().zip(self.program.args(args)) {
            *param = self.get(*arg);
        }
        (!self.over()).then_some(params)
    }

    /// Works out inputs and leaves them at the end of `shared.inputs`. Returns where they begin.
    fn gather(&mut self, args: Span) -> usize {
        let from = self.shared.inputs.len();
        for arg in self.program.args(args) {
            let value = self.get(*arg);
            self.shared.inputs.push(value);
        }
        from
    }

    /// Once the work is used up this gives nothing at once; every caller looks at `over` before it acts on a value. It
    /// calls itself, at most `value_depth` deep, so it keeps nothing big on the stack.
    #[inline(always)]
    fn get(&mut self, arg: Arg) -> Value {
        match arg {
            Arg::None => Value::None,
            Arg::Literal(k) => self.program.literal(k),
            Arg::Node(n) if self.ready => self.worked_out(n),
            Arg::Node(n) => self.work_out(n as usize),
        }
    }

    fn work_out(&mut self, n: usize) -> Value {
        let p = self.program;
        let Some(priced) = p.nodes.get(n) else {
            return Value::None;
        };
        if priced.shared {
            if let Some((_, value)) = self
                .shared
                .known
                .get(n)
                .filter(|(look, _)| *look == self.shared.look)
            {
                return *value;
            }
        }
        if self.script.work > self.script.cap {
            return Value::None;
        }
        let price = priced.price.saturating_add(price::VALUE_ALONE);
        self.script.work = self.script.work.saturating_add(price);
        let value = match &priced.node {
            Node::Variable(v) => return self.script.value(usize::from(*v)),
            Node::Known(value) => return *value,
            Node::Sender => return Value::Symbol(self.cause.sender),
            Node::Param(k) => return self.param(usize::from(*k)),
            Node::Result { call, output } => {
                return self.result(*call, *output);
            }
            Node::After(first, then) => {
                for arg in p.args(*first) {
                    self.get(*arg);
                }
                self.get(*then)
            }
            Node::Lane(of, k) => Value::Real(self.get(*of).lane(usize::from(*k))),
            Node::Sum(op, [a, b, c]) => {
                let (a, b) = (self.get(*a), self.get(*b));
                let c = self.get(*c);
                ops::sum(*op, a, b, c)
            }
            Node::Lazy(lazy, [a, b, c]) => {
                let first = self.get(*a);
                match lazy {
                    Lazy::And => Value::Flag(first.flag() && self.get(*b).flag()),
                    Lazy::Or => Value::Flag(first.flag() || self.get(*b).flag()),
                    Lazy::Select => self.get(if first.flag() { *b } else { *c }),
                    Lazy::Then => self.get(*b),
                }
            }
            Node::Own(own, [a, b, _]) => {
                let (a, b) = (self.get(*a), self.get(*b));
                self.own(*own, a, b)
            }
            Node::Letters(op, [a, b, c], place) => {
                let (a, b) = (self.get(*a), self.get(*b));
                let c = self.get(*c);
                self.letters(*op, [a, b, c], *place)
            }
            Node::Ask(ask, row, args) => {
                self.script.turn.reads |= priced.reads;
                self.look_at_clock();
                let from = self.gather(*args);
                let value = if self.over() {
                    Value::None
                } else {
                    // A text of its own isn't something a host can have; it answers one with `ask_text`.
                    match ask(
                        self.host,
                        &call(
                            self.script,
                            self.shared.now,
                            *row,
                            self.shared.inputs.get(from..).unwrap_or(&[]),
                            self.since(),
                            self.cause,
                        ),
                    ) {
                        Value::Text(_) => Value::None,
                        value => value,
                    }
                };
                self.shared.inputs.truncate(from);
                self.pay_extra(0);
                value
            }
            Node::AskText(ask, row, args, place) => {
                self.script.turn.reads |= priced.reads;
                self.look_at_clock();
                let from = self.gather(*args);
                if !self.over() {
                    let text = ask(
                        self.host,
                        &call(
                            self.script,
                            self.shared.now,
                            *row,
                            self.shared.inputs.get(from..).unwrap_or(&[]),
                            self.since(),
                            self.cause,
                        ),
                    );
                    self.script.put_text(*place, text);
                }
                self.shared.inputs.truncate(from);
                self.pay_extra(0);
                Value::Text(*place)
            }
            Node::Elsewhere(address, lane, place) => {
                let found = self.find_elsewhere(address);
                self.elsewhere(found, *lane, *place)
            }
        };
        if priced.shared {
            if let Some(known) = self.shared.known.get_mut(n) {
                *known = (self.shared.look, value);
            }
        }
        value
    }

    fn since(&self) -> i64 {
        let thread = self.script.thread(self.thread);
        thread.map_or(0, |t| self.shared.now - t.arrived)
    }

    fn param(&mut self, k: usize) -> Value {
        let param = match self.scope() {
            Some(body) => self.script.param(self.program.params, body, k),
            None => None,
        };
        param.copied().unwrap_or_default()
    }

    fn result(&self, call: u16, output: u8) -> Value {
        let k = usize::from(call) * self.program.params + usize::from(output);
        self.script.results.get(k).copied().unwrap_or_default()
    }

    fn own(&mut self, own: Own, low: Value, high: Value) -> Value {
        let seconds = |us: i64| Value::Real(us as f32 / 1_000_000.0);
        let now = self.shared.now;
        let thread = self.script.thread(self.thread).copied();
        let thread = thread.unwrap_or(Thread {
            arrived: now,
            spawned: now,
            turn: self.script.turn.number,
            ..IDLE
        });
        let same_every_turn = match own {
            Own::SinceSpawn | Own::SinceArrival => thread.turn == self.script.turn.number,
            Own::GameTime | Own::FrameTime | Own::ArrivalLow => false,
            // A random number changes the seed, and that counts by itself.
            Own::Seed | Own::Round | Own::Random => true,
        };
        if !same_every_turn {
            self.script.turn.reads |= ANYTHING;
        }
        match own {
            Own::GameTime => seconds(now),
            Own::FrameTime => seconds(self.shared.delta),
            Own::SinceSpawn => seconds(now - thread.spawned),
            Own::SinceArrival => seconds(now - thread.arrived),
            Own::Seed => Value::Int(self.script.seed as i32),
            Own::ArrivalLow => Value::Int(thread.arrived as i32),
            Own::Round => Value::Int(thread.round),
            Own::Random => {
                let (low, high) = (i64::from(low.int()), i64::from(high.int()));
                let step = if high < low {
                    0
                } else {
                    self.script.draw((high - low) as u64 + 1)
                };
                Value::Int((low + step as i64) as i32)
            }
        }
    }

    #[inline(never)]
    fn letters(&mut self, op: Letters, inputs: [Value; 3], place: TextId) -> Value {
        let [a, b, _] = inputs;
        let mut out = Text::EMPTY;
        let answer = ops::letters(
            op,
            inputs,
            &self.script.text(a),
            &self.script.text(b),
            &mut out,
        );
        answer.unwrap_or_else(|| {
            self.script.put_text(place, out);
            Value::Text(place)
        })
    }

    #[inline(never)]
    fn elsewhere(&mut self, at: Option<Place>, lane: Option<u8>, place: TextId) -> Value {
        let Some((script, variable)) = at else {
            return Value::None;
        };
        self.script.turn.reads |= OTHER_SCRIPTS;
        let Some(other) = self.script_number(script) else {
            return Value::None;
        };
        other.watched = true;
        let value = other.value(variable as usize);
        match (value, lane) {
            (Value::Text(_), _) => {
                let text = other.text(value);
                self.script.put_text(place, text);
                if place.0 == u32::MAX {
                    Value::None
                } else {
                    Value::Text(place)
                }
            }
            (value, Some(k)) => Value::Real(value.lane(usize::from(k))),
            (value, None) => value,
        }
    }
}

#[inline(always)]
fn read<T: Copy + Default>(cells: &[T], k: u16) -> T {
    cells.get(usize::from(k)).copied().unwrap_or_default()
}

#[inline(always)]
fn write<T>(cells: &mut [T], k: u16, value: T) {
    if let Some(cell) = cells.get_mut(usize::from(k)) {
        *cell = value;
    }
}

fn put_result<H>(results: &mut [Value], p: &Program<H>, call: u16, k: usize, value: Value) {
    if let Some(place) = results.get_mut(usize::from(call) * p.params + k) {
        *place = value;
    }
}

/// Writes to place `k`. A list that doesn't reach that far grows.
fn put<T: Copy>(list: &mut Vec<T>, k: usize, value: T, filler: T) {
    if list.len() <= k {
        list.resize(k + 1, filler);
    }
    if let Some(place) = list.get_mut(k) {
        *place = value;
    }
}

fn call<'a>(
    script: &'a Script,
    now: i64,
    row: u16,
    inputs: &'a [Value],
    since: i64,
    cause: Cause,
) -> Call<'a> {
    Call {
        step: usize::from(row),
        script: script.id as usize,
        actor: script.actor,
        module: script.module,
        object: cause.object,
        sender: cause.sender,
        now_us: now,
        in_step_us: since,
        inputs,
        texts: &script.texts,
    }
}

impl Kind {
    /// Whether a start value has this kind of variable's type.
    pub fn takes(self, value: Value) -> bool {
        matches!(
            (self, value),
            (Kind::Int, Value::Int(_))
                | (Kind::Real, Value::Real(_) | Value::Int(_))
                | (Kind::Flag, Value::Flag(_))
                | (Kind::Symbol, Value::Symbol(_))
                | (Kind::Vector, Value::Vector(_))
        )
    }
}
