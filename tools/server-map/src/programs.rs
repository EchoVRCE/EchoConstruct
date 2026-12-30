//! Loads the programs of a map with the steps a server has (F 10.5). Needs the feature `programs`.

use crate::map::{Flow, Mode};
use crate::scripts::{Link, Role};
use crate::{Code, KEPT_A_PROGRAM_BYTE, Loaded, Problem, SetValue, Warning, limits};
use echo_script::{Host, Limits, ProblemKind, Program, Row, Value};
use std::collections::{BTreeSet, HashSet};
use std::sync::Arc;

/// The programs of one map. All its sessions share them.
pub struct Programs<H> {
    /// As in `scripts.programs`. `None`: left out, since this server lacks a step.
    programs: Vec<Option<Arc<Program<H>>>>,
}

/// Loads every program. One that needs a step this server lacks is left out alone, with a warning. Only if it holds the
/// rules of a mode, or may hold them since no script is known to end a match, that mode runs its `instead` without
/// scripts, and without `instead` the map is refused. The programs' texts are gone afterwards.
pub fn load<H: Host>(loaded: &mut Loaded, limits: &Limits) -> Result<Programs<H>, Vec<Problem>> {
    let Loaded { map, warnings, bytes } = loaded;
    let mut problems = Vec::new();
    let mut lacks = Vec::new();
    let mut programs = Vec::new();
    let mut told = BTreeSet::new();
    for (i, program) in map.scripts.programs.iter_mut().enumerate() {
        let at = format!("/scripts/programs/{i}");
        let text = std::mem::take(&mut program.text);
        *bytes += text.len() * KEPT_A_PROGRAM_BYTE;
        let found = Program::load(&text, limits).map(Arc::new);
        let (missing, broken): (Vec<_>, Vec<_>) =
            found.as_ref().err().into_iter().flatten().partition(|p| p.kind == ProblemKind::NeedsStep);
        problems.extend(broken.into_iter().map(|p| {
            let code = if p.kind == ProblemKind::TooBig { Code::TooBig } else { Code::BadScript };
            Problem::new(code, &at, &p.text)
        }));
        lacks.push(missing.first().map(|p| Problem::new(Code::NeedsStep, &at, &p.text)));
        programs.push(found.ok());
    }

    let rules = holds_rules(&map.scripts.programs);
    for (i, run) in map.scripts.run.iter().enumerate() {
        let Some(lack) = &lacks[run.program] else { continue };
        let in_mode = |mode: &Mode, is: &dyn Fn(usize) -> bool| map.scripts.run.iter().any(|r| is(r.program) && r.gametype_in(mode).is_some());
        let nobody_left = |mode: &Mode| !in_mode(mode, &|p| lacks[p].is_none());
        let endless = |mode: &Mode| mode.flow == Flow::Scripts && !mode.is_lobby() && !in_mode(mode, &|p| rules[p]);
        let needed = |mode: &Mode| {
            (mode.flow == Flow::Scripts || !mode.takes.is_empty()) && (rules[run.program] || nobody_left(mode) || endless(mode))
        };
        let mut left_out = false;
        for (m, mode) in map.modes.iter_mut().enumerate().filter(|(_, m)| m.scripts && run.gametype_in(m).is_some()) {
            if run.optional || !needed(mode) {
                left_out = true;
                continue;
            }
            if let Some(instead) = mode.instead {
                mode.scripts = false;
                let text = format!("runs as {} without scripts: {}", instead.name(), lack.text);
                warnings.push(Warning { at: format!("/modes/{m}"), text });
            } else if !problems.iter().any(|p| p.at == lack.at && p.code == lack.code) {
                let mut problem = lack.clone();
                if endless(mode) {
                    problem.text += "; no other script of the map is known to end a match, so without this one a match could go on without end";
                }
                problems.push(problem);
            }
        }
        if left_out && told.insert(run.program) {
            let n = map.scripts.run.iter().filter(|r| r.program == run.program).count();
            let on = if n == 1 { "1 object".into() } else { format!("{n} objects") };
            warnings.push(Warning { at: format!("/scripts/run/{i}"), text: format!("left out on {on}, the rest of the map runs: {}", lack.text) });
        }
    }
    for (m, mode) in map.modes.iter().enumerate().filter(|(_, m)| m.scripts && m.flow == Flow::Scripts && !m.is_lobby()) {
        let runs = map.scripts.run.iter().filter(|r| lacks[r.program].is_none() && r.gametype_in(mode).is_some());
        let mut roles = runs.map(|r| &map.scripts.programs[r.program].role);
        if roles.clone().any(|r| r.calls_home) && !roles.clone().any(|r| r.goes_home) {
            let text = "a script calls the players to the lobby at the end, but none follows that in their games: they stay until the server closes";
            warnings.push(Warning { at: format!("/modes/{m}"), text: text.into() });
        }
        if !roles.any(|r| r.ends) {
            let minutes = limits.longest_match_us / 60_000_000;
            let text = format!("no script of the map ends a match, so this server ends it after {minutes} minutes");
            warnings.push(Warning { at: format!("/modes/{m}"), text });
        }
    }
    for program in &mut map.scripts.programs {
        program.role = Role::default();
    }

    let elsewhere: BTreeSet<_> = programs.iter().flatten().flat_map(|p| p.not_here()).copied().collect();
    if !elsewhere.is_empty() {
        let n = elsewhere.len();
        let names = elsewhere.into_iter().collect::<Vec<_>>().join(", ");
        warnings.push(Warning { at: "/scripts".into(), text: format!("these {n} steps do nothing on this server, players' games or its own rules do that part: {names}") });
    }
    let programs = Programs { programs };
    for i in 0..map.scripts.run.len() {
        if let Err(problem) = programs.row(loaded, i) {
            problems.push(problem);
        }
    }
    let map = &loaded.map;
    for (m, mode) in map.modes.iter().enumerate().filter(|(_, mode)| mode.scripts) {
        let most = mode.gametypes.iter().map(|g| programs.running_bytes(loaded, g, limits)).max().unwrap_or(0);
        if most > limits.map_bytes {
            let text = format!("its scripts need {most} bytes while running, {} are allowed", limits.map_bytes);
            problems.push(Problem::new(Code::TooBig, format!("/modes/{m}"), text));
        }
    }
    problems.truncate(limits::PROBLEMS);
    if problems.is_empty() { Ok(programs) } else { Err(problems) }
}

/// Which programs a match can't be played without: those that keep its rules, and those they get values from.
fn holds_rules(programs: &[crate::Program]) -> Vec<bool> {
    let mut holds: Vec<bool> = programs.iter().map(|p| p.role.rules).collect();
    let mut relied_on: HashSet<Link> = HashSet::new();
    let mut new: Vec<usize> = (0..programs.len()).filter(|i| holds[*i]).collect();
    while !new.is_empty() {
        relied_on.extend(new.drain(..).flat_map(|i| &programs[i].role.relies_on));
        for (i, program) in programs.iter().enumerate() {
            if !holds[i] && program.role.gives.iter().any(|link| relied_on.contains(link)) {
                holds[i] = true;
                new.push(i);
            }
        }
    }
    holds
}

/// The scripts of a session with this gametype, as places in `scripts.run`.
fn running(loaded: &Loaded, gametype: &str) -> impl Iterator<Item = usize> {
    let mode = loaded.map.modes.iter().find(|m| m.gametypes.iter().any(|g| g == gametype));
    let on = mode.is_some_and(|m| m.scripts);
    let rows = loaded.map.scripts.run.iter().enumerate();
    rows.filter(move |(_, run)| on && run.runs_in(gametype)).map(|(i, _)| i)
}

impl<H: Host> Programs<H> {
    /// The scripts of a session with this gametype, for `echo_script::Map::new`.
    pub fn rows(&self, loaded: &Loaded, gametype: &str) -> Result<Vec<Row<H>>, Problem> {
        running(loaded, gametype).filter_map(|i| self.row(loaded, i).transpose()).collect()
    }

    /// What stands in the file for each of [`Programs::rows`], in the same order.
    pub fn runs<'a>(&'a self, loaded: &'a Loaded, gametype: &'a str) -> impl Iterator<Item = &'a crate::Run> {
        running(loaded, gametype).map(|i| &loaded.map.scripts.run[i]).filter(|run| self.programs[run.program].is_some())
    }

    /// The steps the programs need and the server lacks, if they were loaded with `allow_missing_steps`.
    pub fn missing_steps(&self) -> impl Iterator<Item = (usize, &[String])> {
        self.programs.iter().enumerate().filter_map(|(i, p)| Some((i, p.as_ref()?.missing_steps())))
    }

    fn running_bytes(&self, loaded: &Loaded, gametype: &str, limits: &Limits) -> usize {
        let programs = running(loaded, gametype).map(|i| loaded.map.scripts.run[i].program);
        programs.filter_map(|p| Some(self.programs[p].as_ref()?.running_bytes(limits))).sum()
    }

    /// `None` if the script is left out.
    fn row(&self, loaded: &Loaded, i: usize) -> Result<Option<Row<H>>, Problem> {
        let run = &loaded.map.scripts.run[i];
        let Some(program) = &self.programs[run.program] else { return Ok(None) };
        let mut row = Row::new(program.clone(), run.object.actor, run.module);
        if run.optional {
            row = row.optional();
        }
        for (variable, value) in &run.set {
            let set = match value {
                SetValue::None => Ok(()),
                SetValue::Int(n) => row.set(variable, Value::Int(*n)),
                SetValue::Real(n) => row.set(variable, Value::Real(*n)),
                SetValue::Flag(b) => row.set(variable, Value::Flag(*b)),
                SetValue::Symbol(s) => row.set(variable, Value::Symbol(*s)),
                SetValue::Text(text) => row.set_text(variable, text),
                SetValue::Vector(lanes) => row.set(variable, Value::Vector(*lanes)),
            };
            set.map_err(|p| Problem::new(Code::BadScript, format!("/scripts/run/{i}/set"), p.text))?;
        }
        Ok(Some(row))
    }
}
