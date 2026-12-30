//! What the server brings: a method for each step it can do.

use crate::value::{Text, Value};

/// The server's side. It grows by one row and one method for each kind of step it learns.
///
/// Nothing in here may wait for a file or the network: it runs inside the match's frame.
pub trait Host: Sized + 'static {
    /// Every step this server has, each with the method that does it.
    fn steps() -> &'static [HostStep<Self>];

    /// Asked every 64 steps and questions, and sooner after dear ones. True: the scripts' time on the server's clock is
    /// used up, the rest waits for the next frame. The interpreter has no clock of its own.
    fn out_of_time(&mut self) -> bool {
        false
    }

    /// Units of work done since the last call that no price covers, because the map decides how much it is: walls near a
    /// line, objects that hang on a moved one. Asked after every step and question of the server; the script pays.
    fn extra_work(&mut self) -> u32 {
        0
    }

    /// A script sent this event. All scripts get it by themselves; this is for the server's own rules, which some scripts
    /// ask for things this way.
    fn sent(&mut self, event: &Event) {
        let _ = event;
    }

    /// How often what [`HostStep::reads`] calls `source` has changed. It may count too much, never too little: a script that
    /// only asks sleeps until the count is another one.
    fn version(&mut self, source: u8) -> u64 {
        let _ = source;
        0
    }
}

/// What a script's rounds depend on: a bit for each of the server's sources, and two of the interpreter's own.
pub(crate) type Sources = u32;
/// The clock, chance, or a step the server says nothing about: no round is sure to be like the last.
pub(crate) const ANYTHING: Sources = 1 << 31;
/// Variables of other scripts.
pub(crate) const OTHER_SCRIPTS: Sources = 1 << 30;
/// How many sources a server can have.
const MOST_SOURCES: u8 = 30;

/// Something that happened: a player joined, a zone was entered, a script says so.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Event {
    /// The name hash, see [`symbol`](crate::symbol).
    pub name: u64,
    /// The object it is about, or [`Event::NOBODY`]. A script can listen to one object's events only.
    pub object: u64,
    /// The script or part of that object it is about, or [`Event::NOBODY`]. A script can listen to one of these only.
    pub module: u64,
    /// The player it came from, or [`Event::NOBODY`].
    pub sender: u64,
}

impl Event {
    /// The game's word for "no actor" and "no component": all bits set.
    pub const NOBODY: u64 = u64::MAX;

    pub fn new(name: u64, sender: u64) -> Event {
        Event {
            name,
            object: Event::NOBODY,
            module: Event::NOBODY,
            sender,
        }
    }

    pub fn about(name: u64, object: u64) -> Event {
        Event {
            object,
            ..Event::new(name, Event::NOBODY)
        }
    }
}

/// How a step went.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Act {
    /// Go on by exit 0.
    Done,
    /// Go on by this exit.
    Exit(u8),
    /// Not finished: ask again next frame.
    Wait,
    /// One of the server's own limits is reached and the step was dropped. Goes on by exit 0. No fault: ordinary scripts
    /// repeat a step in every frame, and the limit already bounds what it costs. [`Map::news`](crate::Map::news) names it.
    /// Only a script that goes on so for [`Limits::flood_us`](crate::Limits::flood_us) is stopped.
    Dropped,
    /// As `Dropped`, for a message that had no room any more. The script may go on so for ever: it costs its units and no
    /// more, and an honest map with many different events in every frame does it too.
    NotSent,
}

pub(crate) type AskFn<H> = fn(&mut H, &Call) -> Value;
pub(crate) type AskTextFn<H> = fn(&mut H, &Call) -> Text;
pub(crate) type ActFn<H> = fn(&mut H, &Call) -> Act;

pub(crate) enum Does<H> {
    Ask(AskFn<H>),
    AskText(AskTextFn<H>),
    Act(ActFn<H>),
    /// Always this answer; nothing, for a step that acts.
    NotHere(Value),
}

// Derived, these would ask for the same of H.
impl<H> Clone for Does<H> {
    fn clone(&self) -> Self {
        *self
    }
}
impl<H> Copy for Does<H> {}

/// One step the server can do: its name in the game, its inputs in the order the method wants them, and the method.
pub struct HostStep<H> {
    pub name: &'static str,
    /// Which answer, for a step that gives several; empty for one that acts.
    pub output: &'static str,
    pub inputs: &'static [&'static str],
    pub price: u32,
    /// Which input names an event the step sends to the scripts.
    pub(crate) tells: Option<usize>,
    pub(crate) reads: Sources,
    pub(crate) does: Does<H>,
}

impl<H> HostStep<H> {
    /// A step that answers a question.
    pub const fn ask(
        name: &'static str,
        output: &'static str,
        inputs: &'static [&'static str],
        method: fn(&mut H, &Call) -> Value,
    ) -> Self {
        HostStep {
            name,
            output,
            inputs,
            price: 0,
            tells: None,
            reads: ANYTHING,
            does: Does::Ask(method),
        }
    }

    /// A step that answers with a text.
    pub const fn ask_text(
        name: &'static str,
        output: &'static str,
        inputs: &'static [&'static str],
        method: fn(&mut H, &Call) -> Text,
    ) -> Self {
        HostStep {
            name,
            output,
            inputs,
            price: 0,
            tells: None,
            reads: ANYTHING,
            does: Does::AskText(method),
        }
    }

    /// A step that does something.
    pub const fn act(
        name: &'static str,
        inputs: &'static [&'static str],
        method: fn(&mut H, &Call) -> Act,
    ) -> Self {
        HostStep {
            name,
            output: "",
            inputs,
            price: 0,
            tells: None,
            reads: ANYTHING,
            does: Does::Act(method),
        }
    }

    /// A step that this server leaves to others, such as the players' games. It does nothing or always gives this answer,
    /// whatever its inputs are: they are never worked out, `inputs` is for people. [`Program::not_here`](crate::Program::not_here)
    /// names those a script has.
    pub const fn not_here(
        name: &'static str,
        output: &'static str,
        inputs: &'static [&'static str],
        answer: Value,
    ) -> Self {
        HostStep {
            name,
            output,
            inputs,
            price: 0,
            tells: None,
            reads: 0,
            does: Does::NotHere(answer),
        }
    }

    /// Whether a script may set inputs that `inputs` doesn't name.
    pub const fn takes_any_input(&self) -> bool {
        matches!(self.does, Does::NotHere(_))
    }

    /// The answer is the same as long as the inputs, the script, its event and these sources of the server
    /// ([`Host::version`], 0 to 29) are; with none, always. It must not look at the call's times. For a step that acts:
    /// doing it again changes nothing then. Scripts that ask such things in every frame cost nothing in between.
    pub const fn reads(mut self, sources: &[u8]) -> Self {
        self.reads = 0;
        let mut rest = sources;
        while let [source, more @ ..] = rest {
            self.reads |= if *source < MOST_SOURCES { 1 << *source } else { ANYTHING };
            rest = more;
        }
        self
    }

    /// Units of work besides the one every step costs: one for each started 16 players or objects it looks through.
    pub const fn price(mut self, units: u32) -> Self {
        self.price = units;
        self
    }

    /// The step sends the scripts the event named by its input `k`: every script that listens costs work.
    pub const fn tells(mut self, k: usize) -> Self {
        self.tells = Some(k);
        self
    }
}

/// A step as the server sees it: who asks, and with which inputs. An input the script leaves out is 0, false or empty.
pub struct Call<'a> {
    /// Which row of [`Host::steps`] this is.
    pub step: usize,
    /// Which row of the map's scripts asks.
    pub script: usize,
    /// The object the script sits on.
    pub actor: u64,
    /// The script's own hash.
    pub module: u64,
    /// The object the event was about that began this thread, or [`Event::NOBODY`].
    pub object: u64,
    /// The player that event came from, or [`Event::NOBODY`].
    pub sender: u64,
    pub now_us: i64,
    /// How long the thread has been at this step.
    pub in_step_us: i64,
    pub(crate) inputs: &'a [Value],
    pub(crate) texts: &'a [Text],
}

impl Call<'_> {
    pub fn input(&self, k: usize) -> Value {
        self.inputs.get(k).copied().unwrap_or_default()
    }

    pub fn int(&self, k: usize) -> i32 {
        self.input(k).int()
    }

    pub fn real(&self, k: usize) -> f32 {
        self.input(k).real()
    }

    pub fn flag(&self, k: usize) -> bool {
        self.input(k).flag()
    }

    pub fn symbol(&self, k: usize) -> u64 {
        self.input(k).symbol()
    }

    pub fn vector(&self, k: usize) -> [f32; 4] {
        self.input(k).vector()
    }

    pub fn text(&self, k: usize) -> &str {
        match self.input(k) {
            Value::Text(id) => self.texts.get(id.0 as usize).map_or("", Text::as_str),
            _ => "",
        }
    }
}
