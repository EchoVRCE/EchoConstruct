//! All scripts of one match.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;

use crate::host::{Event, Host};
use crate::limits::{Limits, price};
use crate::program::{Kind, PARAMS, Problem, ProblemKind, Program, plain};
use crate::run::{
    Answer, CallOut, Cause, Desk, Frame, Index, Listeners, NOBODY, Place, Places, Script, Shared,
};
use crate::value::{Text, Value};

/// A script on an object: one row of `scripts.run` in the map file.
pub struct Row<H> {
    program: Arc<Program<H>>,
    actor: u64,
    module: u64,
    optional: bool,
    values: Vec<(usize, Value, Text)>,
}

impl<H> Row<H> {
    /// `actor` is the object it sits on, `module` the script's own hash.
    pub fn new(program: Arc<Program<H>>, actor: u64, module: u64) -> Row<H> {
        Row {
            program,
            actor,
            module,
            optional: false,
            values: Vec::new(),
        }
    }

    /// The map can do without it: if it gets stopped, the match goes on.
    pub fn optional(mut self) -> Row<H> {
        self.optional = true;
        self
    }

    /// A start value for this object alone.
    pub fn set(&mut self, variable: &str, value: Value) -> Result<(), Problem> {
        let k = self.find(variable, |kind| kind.takes(value))?;
        self.values.push((k, value, Text::EMPTY));
        Ok(())
    }

    /// The same for a variable that holds a text.
    pub fn set_text(&mut self, variable: &str, text: &str) -> Result<(), Problem> {
        let k = self.find(variable, |kind| matches!(kind, Kind::Text(_)))?;
        self.values.push((k, Value::None, Text::new(text)));
        Ok(())
    }

    fn find(&self, variable: &str, fits: impl Fn(Kind) -> bool) -> Result<usize, Problem> {
        let mut variables = self.program.variables.iter();
        variables
            .position(|v| *v.name == *variable && fits(v.kind))
            .ok_or_else(|| Problem {
                kind: ProblemKind::BadScript,
                text: format!(
                    "script '{}' has no variable '{}' that takes this",
                    self.program.name(),
                    plain(variable)
                ),
            })
    }
}

/// The names by which events and other scripts find the scripts of a map.
#[derive(Default)]
struct Names {
    listeners: Vec<((u64, Option<u64>), u32)>,
    variables: Vec<((u64, u64, u64), Place)>,
    functions: Vec<((u64, u64, u64), Place)>,
    any_function: Vec<(u64, Place)>,
}

impl Names {
    fn add<H>(&mut self, script: &Script, program: &Program<H>) {
        let (id, actor, module) = (script.id, script.actor, script.module);
        for (event, listener) in program.events() {
            match &listener.senders {
                None => self.listeners.push(((event, None), id)),
                Some(senders) => {
                    let rows = senders.iter().map(|s| ((event, Some(*s)), id));
                    self.listeners.extend(rows);
                }
            }
        }
        for (variable, k) in program.variables.iter().zip(0u32..) {
            if variable.hash != 0 {
                let key = (actor, variable.hash, module);
                self.variables.push((key, (id, k)));
            }
        }
        for (function, k) in program.functions.iter().zip(0u32..) {
            for hash in function.hashes.into_iter().filter(|h| *h != 0) {
                self.functions.push(((actor, hash, module), (id, k)));
                self.any_function.push((hash, (id, k)));
            }
        }
    }
}

/// Why a match ends without a winner. The numbers count the rows given to [`Map::new`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum End {
    /// This script did too much again and again; [`Map::fault`] says where.
    Script(usize),
    /// The longest match is over.
    TooLong,
}

const SECOND_US: u64 = 1_000_000;

/// The script that did most in a frame.
#[derive(Default)]
struct Most {
    work: u32,
    script: usize,
}

/// All scripts of one match while it runs.
pub struct Map<H> {
    /// The program of each script, and the number of its desk.
    programs: Vec<(Arc<Program<H>>, usize)>,
    scripts: Vec<Script>,
    desks: Vec<Desk>,
    shared: Shared,
    /// Scripts that called others in this frame.
    callers: Vec<usize>,
    /// Some script was stopped in this frame.
    stopped: bool,
    /// Scripts that have their start or events before them.
    to_hear: Vec<u32>,
    limits: Limits,
    began: Option<i64>,
    /// The script at which the host's time ran out. The next frame goes on there; events wait until all have had their
    /// turn, or a thread that would wait for one next could miss it.
    put_off: Option<usize>,
    work: u32,
    /// The most work of this frame.
    most_work: u32,
    /// Work for handing out what players sent. It counts apart.
    player_work: u32,
    /// Work the map may still do, in millionths of a unit. It grows with time, up to a second's worth.
    allowance: u64,
    /// Whom to blame when the map does too much: the script that did most in the last frame in which any did something.
    busiest: usize,
    /// Work charged since the last frame, and the script that caused it, if that mattered.
    charged: u32,
    charged_to: Option<usize>,
    /// Work for queueing events since the last frame: the server's own, and those players sent.
    told: u32,
    told_by_players: u32,
    /// Events that were dropped before they reached a script, once for each listener.
    dropped: u64,
    /// Nobody but the scripts ends the match, so the longest match counts.
    pub owns_the_end: bool,
}

impl<H: Host> Map<H> {
    /// Reserves everything the scripts need. They start in the first frame. Log the seed: with it and the same events
    /// everything happens again.
    pub fn new(rows: Vec<Row<H>>, seed: u64, limits: Limits) -> Result<Map<H>, Problem> {
        let most_values = rows
            .iter()
            .map(|r| r.program.nodes.len())
            .max()
            .unwrap_or(0);
        let mut seen = HashSet::new();
        let first_rows = rows.iter().filter(|r| seen.insert(Arc::as_ptr(&r.program)));
        let desks: usize = first_rows.map(|r| Desk::bytes(&r.program)).sum();
        let scripts = rows.iter().map(|r| r.program.running_bytes(&limits));
        let bytes = scripts.sum::<usize>() + desks + Shared::bytes(most_values);
        if rows.len() > limits.scripts || bytes > limits.map_bytes {
            let text = format!(
                "{} scripts that need {bytes} bytes while running",
                rows.len()
            );
            return Err(Problem {
                kind: ProblemKind::TooBig,
                text,
            });
        }
        let mut programs = Vec::with_capacity(rows.len());
        let mut scripts = Vec::with_capacity(rows.len());
        let mut names = Names::default();
        let mut desks: Vec<Desk> = Vec::new();
        let mut desk_of = HashMap::new();
        for (row, id) in rows.into_iter().zip(0u32..) {
            // Seeds in a row would make the first random numbers look alike.
            let own_seed = seed
                .wrapping_add(u64::from(id))
                .wrapping_mul(0x9E37_79B9_7F4A_7C15);
            let mut script = Script::new(&row.program, id, own_seed);
            (script.actor, script.module, script.optional) = (row.actor, row.module, row.optional);
            for (variable, value, text) in row.values {
                script.assign(variable, value, text);
            }
            script.know_itself();
            names.add(&script, &row.program);
            scripts.push(script);
            let desk = *desk_of.entry(Arc::as_ptr(&row.program)).or_insert_with(|| {
                desks.push(Desk::new(&row.program));
                desks.len() - 1
            });
            programs.push((row.program, desk));
        }
        let listeners = Listeners::new(names.listeners);
        let variables = Places::new(names.variables);
        let count = scripts.len() as u32;
        Ok(Map {
            shared: Shared::new(
                most_values,
                scripts.len(),
                listeners,
                variables,
                Places::new(names.functions),
                Index::first(names.any_function),
            ),
            programs,
            scripts,
            desks,
            callers: Vec::new(),
            stopped: false,
            to_hear: (0..count).collect(),
            limits,
            began: None,
            put_off: None,
            work: 0,
            most_work: 0,
            player_work: 0,
            allowance: u64::from(limits.second_work) * SECOND_US,
            busiest: 0,
            charged: 0,
            charged_to: None,
            told: 0,
            told_by_players: 0,
            dropped: 0,
            owns_the_end: true,
        })
    }

    /// Whether any script listens for this event from this sender.
    pub fn hears(&self, event: &Event) -> bool {
        self.shared.listeners.of(event).next().is_some()
    }

    /// Whether a frame at `now_us` would find nothing to do: no script has an event before it, and none is due.
    pub fn rests(&self, now_us: i64, host: &mut H) -> bool {
        self.to_hear.is_empty()
            && self.put_off.is_none()
            && self.shared.next_due(0, now_us, host).is_none()
    }

    /// Something happened on the server. The scripts hear it in the next frame.
    pub fn event(&mut self, event: Event) {
        let work = self.hand_out(event, Script::event, self.limits.map_work - self.told);
        self.told += work;
    }

    /// The same for an event a player's game sent. These are handed out first, from work of their own, so that players
    /// can't use up a script's work by sending much.
    pub fn player_event(&mut self, event: Event) {
        let left = self.limits.player_work - self.told_by_players;
        self.told_by_players += self.hand_out(event, Script::player_event, left);
    }

    /// Queues an event for its listeners, if that takes at most `left` units of work; else nobody gets it. Their filters
    /// are asked in the next frame. Returns the work.
    fn hand_out(&mut self, event: Event, queue: fn(&mut Script, Event, &Limits), left: u32) -> u32 {
        let listeners = self.shared.listeners.of(&event);
        let count = listeners.clone().count() as u32;
        let work = price::EVENT.saturating_add(count);
        if work > left {
            self.dropped += u64::from(count);
            return 0;
        }
        for id in listeners {
            let Some(script) = self.scripts.get_mut(id as usize) else {
                continue;
            };
            if !script.has_to_hear() {
                self.to_hear.push(id);
            }
            queue(script, event, &self.limits);
        }
        work
    }

    /// Calls a function by its name, as the game's own program calls some. It begins in the next frame. False: no script
    /// has it, or its threads are all busy.
    pub fn call(&mut self, function: u64, args: &[Value]) -> bool {
        let work = price::EVENT.saturating_add(PARAMS as u32);
        let Some((id, k)) = self.shared.any_function.get(function).first().map(|f| f.1) else {
            return false;
        };
        if work > self.limits.player_work - self.told_by_players {
            return false;
        }
        self.told_by_players += work;
        let (Some(script), Some((program, _))) = (
            self.scripts.get_mut(id as usize),
            self.programs.get(id as usize),
        ) else {
            return false;
        };
        let mut inputs = ([Value::None; PARAMS], [Text::EMPTY; PARAMS]);
        for (to, arg) in inputs.0.iter_mut().zip(args) {
            *to = *arg;
        }
        self.shared.wake(id as usize);
        let step = program.functions.get(k as usize).map(|f| f.step);
        step.is_some_and(|step| script.called(program, self.shared.now, step, None, &inputs))
    }

    /// Runs all scripts once. `now_us` counts microseconds from the start of the session. Some: the match is over
    /// without a winner.
    pub fn frame(&mut self, now_us: i64, host: &mut H) -> Option<End> {
        let now = now_us.max(self.shared.now);
        self.shared.delta = now - self.shared.now;
        self.shared.now = now;
        self.shared.late = false;
        self.shared.frame = self.shared.frame.wrapping_add(1);
        (self.work, self.player_work) = (0, 0);
        let second = u64::from(self.limits.second_work);
        let grown = second.saturating_mul(self.shared.delta as u64);
        self.allowance = self.allowance.saturating_add(grown).min(second * SECOND_US);
        let charged = std::mem::take(&mut self.charged);
        self.spend(self.told.saturating_add(charged));
        (self.told, self.told_by_players) = (0, 0);
        let allowed = u32::try_from(self.allowance / SECOND_US).unwrap_or(u32::MAX);
        self.most_work = self.limits.map_work.min(allowed);
        let began = *self.began.get_or_insert(now);

        let charged_to = self.charged_to.take();
        let mut most = charged_to.map_or_else(Most::default, |script| Most {
            work: charged,
            script,
        });
        // Never more than one round in a frame: two could be more work than the limit allows, only because time ran out.
        let put_off = self.put_off.take();
        if put_off.is_none() {
            self.hand_over_events(host, &mut most);
        }
        self.run_scripts(put_off, host, &mut most);
        if most.work > 0 {
            self.busiest = most.script;
        }
        self.spend(self.work);
        if self.work >= self.most_work {
            if let Some(script) = self
                .scripts
                .get_mut(self.busiest)
                .filter(|s| !s.stopped && !s.faulted_at(now))
            {
                script.fault(now, &self.limits);
                self.stopped |= script.stopped;
                if script.fault_text.is_empty() {
                    let when = if self.most_work < self.limits.map_work {
                        "for too long"
                    } else {
                        "together"
                    };
                    let name = self
                        .programs
                        .get(self.busiest)
                        .map_or("", |(program, _)| program.name());
                    script.fault_text = format!(
                        "script '{name}': the scripts of the map did too much {when}, this one most"
                    );
                }
            }
        }
        self.deliver_calls();
        if self.stopped {
            for script in self.scripts.iter_mut().filter(|s| s.stopped) {
                if !std::mem::replace(&mut script.told_stopped, true) {
                    self.shared.tell(format!("a script is stopped: {}", script.fault_text));
                }
                script.let_go(&mut self.shared.answers);
            }
            let scripts = &self.scripts;
            let runs = |id: &u32| scripts.get(*id as usize).is_some_and(|s| !s.stopped);
            self.shared.listeners.retain(runs);
        }
        self.answer_callers();
        let mut all_sent = std::mem::take(&mut self.shared.sent);
        for sent in all_sent.drain(..) {
            host.sent(&sent);
            self.hand_out(sent, Script::event, u32::MAX);
        }
        self.shared.sent = all_sent;
        if self.stopped {
            if let Some(script) = self.scripts.iter().find(|s| s.stopped && !s.optional) {
                return Some(End::Script(script.id as usize));
            }
            self.stopped = false;
        }
        (self.owns_the_end && now - began >= self.limits.longest_match_us).then_some(End::TooLong)
    }

    fn turn<'a>(&'a mut self, k: usize, host: &'a mut H) -> Option<Frame<'a, H>> {
        let (before, rest) = self.scripts.split_at_mut_checked(k)?;
        let (script, after) = rest.split_first_mut()?;
        let (program, desk) = self.programs.get(k)?;
        Some(Frame {
            script,
            before,
            after,
            shared: &mut self.shared,
            program,
            host,
            limits: &self.limits,
            thread: NOBODY,
            cause: Cause::NONE,
            delivering: false,
            desk: self.desks.get_mut(*desk)?,
            ready: false,
        })
    }

    /// The turn of script `k` is over.
    fn after_turn(&mut self, k: usize, work: u32, most: &mut Most) {
        self.work = self.work.saturating_add(work);
        if work > most.work {
            *most = Most { work, script: k };
        }
        if let (Some(script), Some(due)) = (self.scripts.get_mut(k), self.shared.due.get_mut(k)) {
            *due = script.due();
            self.stopped |= script.stopped;
            if std::mem::take(&mut script.assigned) && script.watched {
                self.shared.assigned += 1;
            }
        }
    }

    /// Every event reaches all its scripts before the first script goes on, as far as the map's work allows. The rest
    /// waits for the next frame.
    fn hand_over_events(&mut self, host: &mut H, most: &mut Most) {
        let mut to_hear = std::mem::take(&mut self.to_hear);
        to_hear.sort_unstable();
        for id in &to_hear {
            let left = self.most_work.saturating_sub(self.work);
            if left == 0 {
                break;
            }
            let k = *id as usize;
            let for_players = self.limits.player_work.saturating_sub(self.player_work);
            let Some(mut turn) = self.turn(k, host) else {
                break;
            };
            let for_players = turn.hear_players(for_players);
            let work = turn.hear(left);
            self.player_work = self.player_work.saturating_add(for_players);
            self.after_turn(k, work, most);
        }
        let scripts = &self.scripts;
        to_hear.retain(|id| scripts.get(*id as usize).is_some_and(Script::has_to_hear));
        self.to_hear = to_hear;
        self.shared.late |= std::mem::take(&mut self.shared.late_after);
    }

    /// Runs the scripts in their order until the map's work or the host's time is used up; the others wait for the next
    /// frame. `put_off`: the script to go on with.
    fn run_scripts(&mut self, put_off: Option<usize>, host: &mut H, most: &mut Most) {
        let mut next = put_off.unwrap_or(0);
        while self.work < self.most_work && !self.shared.late {
            let Some(k) = self.shared.next_due(next, self.shared.now, host) else {
                break;
            };
            next = k + 1;
            if self.scripts.get(k).is_none_or(|s| s.stopped) {
                continue;
            }
            let left = self.most_work - self.work;
            let Some(mut turn) = self.turn(k, host) else {
                break;
            };
            let work = turn.run(left);
            self.after_turn(k, work, most);
            if self.scripts.get(k).is_some_and(|s| !s.calls_out.is_empty()) {
                self.callers.push(k);
            }
            // As in the game, a caller whose turn is still to come goes on in this frame.
            if !self.shared.answers.is_empty() {
                self.answer_callers();
            }
            if self.shared.late {
                // A script that takes a whole frame's time twice lets the others go on.
                next = if put_off == Some(k) { k + 1 } else { k };
            }
        }
        if self.shared.late {
            self.put_off = Some(next);
        }
    }

    fn answer_callers(&mut self) {
        while let Some(answer) = self.shared.answers.pop() {
            let outputs = answer.from.and_then(|(script, body)| {
                let (program, _) = self.programs.get(script as usize)?;
                let script = self.scripts.get_mut(script as usize)?;
                Some(script.outputs(program, body))
            });
            let id = answer.to.script as usize;
            if let (Some(script), Some((program, _))) =
                (self.scripts.get_mut(id), self.programs.get(id))
            {
                script.answered(program, answer.to, outputs.as_ref());
                self.shared.wake(id);
            }
        }
    }

    fn deliver_calls(&mut self) {
        let mut callers = std::mem::take(&mut self.callers);
        for from in callers.drain(..) {
            let Some(caller) = self.scripts.get_mut(from) else {
                continue;
            };
            let mut calls = std::mem::take(&mut caller.calls_out);
            for call in calls.drain(..) {
                if !self.deliver_call(from, &call) {
                    // No thread was free for it: the caller goes on.
                    let answer = |to| Answer { to, from: None };
                    self.shared.answers.extend(call.reply.map(answer));
                }
            }
            if let Some(caller) = self.scripts.get_mut(from) {
                caller.calls_out = calls;
            }
        }
        self.callers = callers;
    }

    fn deliver_call(&mut self, from: usize, call: &CallOut) -> bool {
        let Some(caller) = self.scripts.get(from) else {
            return false;
        };
        let inputs = (call.args, call.args.map(|arg| caller.text(arg)));
        let (id, function) = call.to;
        self.shared.wake(id as usize);
        let (Some(script), Some((program, _))) = (
            self.scripts.get_mut(id as usize),
            self.programs.get(id as usize),
        ) else {
            return false;
        };
        let step = program.functions.get(function as usize).map(|f| f.step);
        step.is_some_and(|step| script.called(program, self.shared.now, step, call.reply, &inputs))
    }

    fn spend(&mut self, work: u32) {
        let work = u64::from(work) * SECOND_US;
        self.allowance = self.allowance.saturating_sub(work);
    }

    /// Work the server did for the scripts outside of a frame, as following the objects they hung on others. It counts for
    /// the second. `whose`: the script that caused it, asked only when the second's work runs short.
    pub fn charge(&mut self, work: u32, whose: impl FnOnce() -> Option<usize>) {
        self.charged = self.charged.saturating_add(work);
        let needed = u64::from(self.charged) + u64::from(self.limits.map_work);
        if self.allowance < needed * SECOND_US {
            self.charged_to = whose();
        }
    }

    /// Work all scripts did in the last frame.
    pub fn work(&self) -> u32 {
        self.work.saturating_add(self.player_work)
    }

    /// The first time a script did too much: which step it was at.
    pub fn fault(&self, script: usize) -> Option<&str> {
        self.scripts
            .get(script)
            .map(|s| s.fault_text.as_str())
            .filter(|t| !t.is_empty())
    }

    /// What the log should say since the last call: scripts that were stopped, and why, and steps the server dropped.
    pub fn news(&mut self) -> Vec<String> {
        std::mem::take(&mut self.shared.news)
    }

    /// Events nobody got because too many came at once.
    pub fn dropped_events(&self) -> u64 {
        self.scripts
            .iter()
            .map(|s| u64::from(s.dropped))
            .sum::<u64>()
            + self.dropped
    }

    /// A script's variable as it is now, for a log or a test. A text comes with [`Map::text`].
    pub fn variable(&self, script: usize, name: &str) -> Value {
        self.find_variable(script, name)
            .map_or(Value::None, |(s, k)| s.value(k))
    }

    pub fn text(&self, script: usize, name: &str) -> Text {
        self.find_variable(script, name)
            .map_or(Text::EMPTY, |(s, k)| s.text(s.value(k)))
    }

    fn find_variable(&self, script: usize, name: &str) -> Option<(&Script, usize)> {
        let k = self
            .programs
            .get(script)?
            .0
            .variables
            .iter()
            .position(|v| *v.name == *name)?;
        Some((self.scripts.get(script)?, k))
    }
}
