//! Puts equal sums of a row next to each other. A processor guesses the next instruction well if it is the one before.

use std::collections::{BTreeMap, BTreeSet, HashMap};

use crate::flat::Ins;

/// A cell for a value without a fixed type, or one for a number.
#[derive(Clone, Copy, PartialEq, Eq, Hash)]
pub(crate) enum Cell {
    Loose(u16),
    Number(u16),
}

/// What an instruction does to the cells.
pub(crate) struct Use {
    pub reads: [Option<Cell>; 3],
    pub writes: Option<Cell>,
    /// The host or the script notices when it is done: these stay in their order.
    pub noticed: bool,
}

/// The same work in a better order. `use_of` says what an instruction does; it isn't asked about skips.
pub(crate) fn arrange(
    old: &[Ins],
    sums: &mut Vec<[u16; 4]>,
    use_of: impl Fn(&Ins) -> Use,
) -> Vec<Ins> {
    let target = |k: usize, by: u16| k + 1 + usize::from(by);
    let skips = old.iter().enumerate().filter_map(|(k, ins)| match ins {
        Ins::Skip(by) | Ins::SkipIf { by, .. } | Ins::SkipUnless { by, .. } => {
            Some((k, target(k, *by)))
        }
        _ => None,
    });
    let skips: BTreeMap<usize, usize> = skips.collect();
    let targets: BTreeSet<usize> = skips.values().copied().collect();

    let mut new = Vec::with_capacity(old.len());
    // Where the skips and their targets are now.
    let mut moved = HashMap::new();
    let mut from = 0;
    for k in 0..=old.len() {
        let skip = skips.contains_key(&k);
        if !(skip || targets.contains(&k) || k == old.len()) {
            continue;
        }
        straight(old.get(from..k).unwrap_or(&[]), &mut new, sums, &use_of);
        moved.insert(k, new.len());
        from = k;
        if skip {
            new.extend(old.get(k).copied());
            from = k + 1;
        }
    }
    for (skip, target) in skips {
        let (Some(at), Some(to)) = (moved.get(&skip), moved.get(&target)) else {
            continue;
        };
        if let Some(Ins::Skip(by) | Ins::SkipIf { by, .. } | Ins::SkipUnless { by, .. }) =
            new.get_mut(*at)
        {
            *by = (to - at - 1) as u16;
        }
    }
    new
}

/// A part without skips.
struct Part<'a> {
    old: &'a [Ins],
    /// For each instruction, who needs it to be done, and how many it needs itself.
    followers: Vec<Vec<usize>>,
    waits_for: Vec<usize>,
    /// Those that can be done now: the sums by kind, and the others.
    sums: BTreeMap<u8, Vec<usize>>,
    others: Vec<usize>,
}

impl Part<'_> {
    fn offer(&mut self, k: usize) {
        match self.old.get(k) {
            Some(Ins::Sum { op, .. }) => self.sums.entry(*op as u8).or_default().push(k),
            _ => self.others.push(k),
        }
    }

    fn done(&mut self, k: usize) {
        for follower in self
            .followers
            .get_mut(k)
            .map(std::mem::take)
            .unwrap_or_default()
        {
            if let Some(count) = self.waits_for.get_mut(follower) {
                *count -= 1;
                if *count == 0 {
                    self.offer(follower);
                }
            }
        }
    }

    fn take(&mut self, kind: u8) -> Option<usize> {
        let list = self.sums.get_mut(&kind)?;
        let k = list.pop();
        if list.is_empty() {
            self.sums.remove(&kind);
        }
        k
    }
}

fn straight(
    old: &[Ins],
    new: &mut Vec<Ins>,
    sums: &mut Vec<[u16; 4]>,
    use_of: impl Fn(&Ins) -> Use,
) {
    let mut part = Part {
        old,
        followers: vec![Vec::new(); old.len()],
        waits_for: vec![0; old.len()],
        sums: BTreeMap::new(),
        others: Vec::new(),
    };
    let mut writer: HashMap<Cell, usize> = HashMap::new();
    let mut readers: HashMap<Cell, Vec<usize>> = HashMap::new();
    let mut last_noticed = None;
    for (k, ins) in old.iter().enumerate() {
        let uses = use_of(ins);
        let mut before = BTreeSet::new();
        for cell in uses.reads.into_iter().flatten() {
            before.extend(writer.get(&cell));
        }
        if let Some(cell) = uses.writes {
            before.extend(writer.insert(cell, k));
            before.extend(readers.remove(&cell).unwrap_or_default());
        }
        for cell in uses.reads.into_iter().flatten() {
            readers.entry(cell).or_default().push(k);
        }
        if uses.noticed {
            before.extend(last_noticed.replace(k));
        }
        for needed in &before {
            if let Some(list) = part.followers.get_mut(*needed) {
                list.push(k);
            }
        }
        if let Some(count) = part.waits_for.get_mut(k) {
            *count = before.len();
        }
    }
    let first = part.waits_for.iter().enumerate().filter(|(_, n)| **n == 0);
    let mut work = 0u32;
    for k in first.map(|(k, _)| k).collect::<Vec<_>>() {
        part.offer(k);
    }
    loop {
        if let Some(k) = part.others.pop() {
            match old.get(k) {
                Some(Ins::Work(units)) => work += u32::from(*units),
                ins => new.extend(ins.copied()),
            }
            part.done(k);
            continue;
        }
        let most = part.sums.iter().max_by_key(|(_, list)| list.len());
        let Some(kind) = most.map(|(kind, _)| *kind) else {
            break;
        };
        let from = sums.len();
        let mut last = None;
        while let Some(k) = part.take(kind) {
            last = old.get(k).copied();
            if let Some(Ins::Sum { to, a, b, c, .. }) = last {
                sums.push([to, a, b, c]);
            }
            part.done(k);
        }
        match (last, u16::try_from(sums.len() - from)) {
            (Some(Ins::Sum { op, .. }), Ok(count)) if count > 1 => new.push(Ins::Sums {
                op,
                count,
                from: from as u32,
            }),
            (last, _) => {
                sums.pop();
                new.extend(last);
            }
        }
    }
    while work > 0 {
        let units = work.min(u32::from(u16::MAX));
        new.push(Ins::Work(units as u16));
        work -= units;
    }
}
