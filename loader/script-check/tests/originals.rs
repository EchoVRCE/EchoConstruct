//! The game's own scripts, written as programs by EchoConstruct, all open. They aren't part of the source:
//!   ORIGINALS=<folder with *.ecsp> cargo test --release --test originals -- --nocapture

use std::collections::BTreeMap;
use std::time::{Duration, Instant};

use script_check::step_list::StepList;
use script_check::{Limits, open_with};

const STEPS: &str = include_str!(concat!(env!("OUT_DIR"), "/client_steps.tsv"));
const CALLS: &str = include_str!(concat!(env!("OUT_DIR"), "/client_calls.tsv"));

/// Which steps keep an original from running on the Quest. Each missing one is allowed after it was named, to find the next.
#[test]
fn originals_on_the_quest() {
    let Ok(folder) = std::env::var("ORIGINALS") else { return };
    let limits = Limits { platform: 2, memory: 4 << 20 };
    let allowed = STEPS.replace("\tgame\t", "\tchecked\t").replace("\trefused\t", "\tchecked\t");
    let open_list = |text: &str| StepList::parse(text).unwrap().with_calls(CALLS).unwrap();
    let as_shipped = open_list(&allowed);
    let (mut files, mut opened, mut other) = (0, 0, Vec::new());
    let mut missing: BTreeMap<String, u32> = BTreeMap::new();
    for entry in std::fs::read_dir(folder).unwrap() {
        let path = entry.unwrap().path();
        if path.extension().is_none_or(|e| e != "ecsp") {
            continue;
        }
        files += 1;
        let file = std::fs::read(&path).unwrap();
        let Err(mut why) = open_with(&file, &limits, &as_shipped) else {
            opened += 1;
            continue;
        };
        let mut text = allowed.clone();
        while let Some(name) = why.what.strip_suffix(" doesn't exist in this version of the game") {
            *missing.entry(name.to_string()).or_default() += 1;
            let row = text.lines().find(|l| l.split('\t').nth(1) == Some(name) && l.split('\t').nth(5) != Some("yes")).unwrap();
            let mut columns: Vec<&str> = row.split('\t').collect();
            columns[5] = "yes";
            text = text.replace(row, &columns.join("\t"));
            match open_with(&file, &limits, &open_list(&text)) {
                Ok(_) => break,
                Err(next) => why = next,
            }
        }
        if !why.what.ends_with("doesn't exist in this version of the game") {
            other.push(format!("{}: {why}", path.file_stem().unwrap().to_string_lossy()));
        }
    }
    println!("  Quest: {opened} of {files} open, {} for another reason", other.len());
    let mut by_count: Vec<_> = missing.into_iter().collect();
    by_count.sort_by_key(|(_, count)| std::cmp::Reverse(*count));
    by_count.iter().for_each(|(name, count)| println!("  {count} x {name}"));
    other.iter().take(10).for_each(|why| println!("  {why}"));
}

#[test]
fn no_original_is_refused() {
    let Ok(folder) = std::env::var("ORIGINALS") else {
        println!("  ORIGINALS isn't set: nothing looked at");
        return;
    };
    // What only the game's own scripts may use is allowed here, so that every other rule is tried on them too.
    let as_listed = StepList::parse(STEPS).unwrap().with_calls(CALLS).unwrap();
    let all_allowed = StepList::parse(&STEPS.replace("\tgame\t", "\tchecked\t").replace("\trefused\t", "\tchecked\t")).unwrap();
    let all_allowed = all_allowed.with_calls(CALLS).unwrap();
    let limits = Limits { platform: 1, memory: 4 << 20 };

    let (mut files, mut most_memory, mut slowest) = (0, 0, Duration::ZERO);
    let mut refused = Vec::new();
    let mut by_class: BTreeMap<String, u32> = BTreeMap::new();
    for entry in std::fs::read_dir(folder).unwrap() {
        let path = entry.unwrap().path();
        if path.extension().is_none_or(|e| e != "ecsp") {
            continue;
        }
        files += 1;
        let file = std::fs::read(&path).unwrap();
        let start = Instant::now();
        let opened = open_with(&file, &limits, &all_allowed);
        slowest = slowest.max(start.elapsed());
        match opened {
            Ok(checked) => most_memory = most_memory.max(checked.program().memory),
            Err(why) => refused.push(format!("{}: {why}", path.file_stem().unwrap().to_string_lossy())),
        }
        if let Err(why) = open_with(&file, &limits, &as_listed) {
            *by_class.entry(why.what).or_default() += 1;
        }
    }
    println!("  {files} files, slowest {slowest:?}, most memory {} KB", most_memory >> 10);
    println!("  as maps, with the list's classes: {} refused", by_class.values().sum::<u32>());
    by_class.iter().for_each(|(why, count)| println!("  {count} x {why}"));
    assert!(files > 0, "an empty folder");
    assert!(refused.is_empty(), "{} refused:\n{}", refused.len(), refused.join("\n"));
}
