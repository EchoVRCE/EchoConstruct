//! Good programs changed at random. Nothing may panic, take much memory or time, or leave the host an index outside its
//! list. The seed is fixed, so a failure comes again.
//!
//! The normal run takes some seconds. The long one:
//!   DAMAGE_SECONDS=600 DAMAGE_FILES=<folder with *.ecsp> cargo test --release --test damage

#![allow(unsafe_code)]

mod common;

use std::alloc::{GlobalAlloc, Layout, System};
use std::ffi::CStr;
use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};
use std::time::{Duration, Instant};

use script_check::border::{HostLimits, client_script_close, client_script_open};
use script_check::program::*;
use script_check::step_list::StepList;
use script_check::{Limits, open_with};

/// Counts the bytes taken and keeps a mark before and behind each piece of memory, looked at when it is given back.
struct Marked;

static TAKEN: AtomicUsize = AtomicUsize::new(0);
static MOST: AtomicUsize = AtomicUsize::new(0);
const EDGE: usize = 32;
const MARK: u8 = 0xa7;

fn with_edges(layout: Layout) -> Layout {
    Layout::from_size_align(layout.size() + 2 * EDGE, layout.align().max(EDGE)).unwrap()
}

unsafe impl GlobalAlloc for Marked {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        unsafe {
            let at = System.alloc(with_edges(layout));
            if at.is_null() {
                return at;
            }
            at.write_bytes(MARK, layout.size() + 2 * EDGE);
            MOST.fetch_max(TAKEN.fetch_add(layout.size(), Relaxed) + layout.size(), Relaxed);
            at.add(EDGE)
        }
    }

    unsafe fn dealloc(&self, at: *mut u8, layout: Layout) {
        unsafe {
            let start = at.sub(EDGE);
            let whole = std::slice::from_raw_parts(start, layout.size() + 2 * EDGE);
            let edges = whole[..EDGE].iter().chain(&whole[EDGE + layout.size()..]);
            if edges.into_iter().any(|b| *b != MARK) {
                eprintln!("written outside of {} bytes", layout.size());
                std::process::abort();
            }
            // whoever still reads it reads nonsense
            at.write_bytes(0xdd, layout.size());
            TAKEN.fetch_sub(layout.size(), Relaxed);
            System.dealloc(start, with_edges(layout));
        }
    }
}

#[global_allocator]
static MEMORY: Marked = Marked;

struct Dice(u64);

impl Dice {
    fn throw(&mut self, sides: usize) -> usize {
        self.0 ^= self.0 >> 12;
        self.0 ^= self.0 << 25;
        self.0 ^= self.0 >> 27;
        (self.0.wrapping_mul(0x2545_F491_4F6C_DD1D) >> 33) as usize % sides.max(1)
    }
}

const NUMBERS: [u64; 14] =
    [0, 1, 2, 3, 0x7f, 0xff, 0x100, 0x7fff, 0xffff, 0x7fff_ffff, 0xffff_ffff, 0x8000_0000, u64::MAX, 1 << 63];

fn damage(file: &mut Vec<u8>, other: &[u8], dice: &mut Dice) {
    for _ in 0..=dice.throw(4) {
        let at = dice.throw(file.len());
        let count = dice.throw(24).min(file.len() - at);
        match dice.throw(8) {
            0..=2 => file[at] = dice.throw(256) as u8,
            3 => file[at] ^= 1 << dice.throw(8),
            4 => {
                let number = NUMBERS[dice.throw(NUMBERS.len())].to_le_bytes();
                let size = [1, 2, 4, 8][dice.throw(4)].min(file.len() - at);
                file[at..at + size].copy_from_slice(&number[..size]);
            }
            5 => drop(file.drain(at..at + count)),
            6 => {
                let piece = file[at..at + count].to_vec();
                let to = dice.throw(file.len());
                file.splice(to..to, piece);
            }
            _ => {
                let from = dice.throw(other.len());
                let count = dice.throw(200).min(other.len() - from).min(file.len() - at);
                file[at..at + count].copy_from_slice(&other[from..from + count]);
            }
        }
        if file.is_empty() {
            file.push(0);
        }
    }
}

/// Reads all of a checked program by its header, as the host does: through the pointers and without a doubt.
unsafe fn read_as_the_host(h: &Header) -> u64 {
    unsafe fn list<'a, T>(at: *const T, count: u32) -> &'a [T] {
        unsafe { std::slice::from_raw_parts(at, count as usize) }
    }
    let [
        step_types, expression_types, inputs, bytes, texts, name_lists, names, variables, functions, function_names, params, curves,
        curve_keys, values, steps, exits, clips, entries, listeners, waits, watches, saved, instructions, operands, ports, guards,
    ] = h.counts;
    unsafe {
        let code = list(h.instructions, instructions);
        let numbers = list(h.operands, operands);
        let blobs = list(h.bytes, bytes);
        let mut sum = 0u64;
        for b in blobs {
            sum += list(b.at, b.size + 1).iter().map(|b| u64::from(*b)).sum::<u64>();
            assert_eq!(*b.at.add(b.size as usize), 0);
        }
        let all_ports = list(h.ports, ports);
        for p in all_ports {
            assert!(p.text < bytes && (1..=64).contains(&p.size) && p.guards.first + p.guards.count <= guards);
        }
        let types = list(h.step_types, step_types);
        let questions = list(h.expression_types, expression_types);
        assert!(types.iter().all(|t| t.ports.first + t.ports.count <= ports));
        assert!(questions.iter().all(|t| t.ports.first + t.ports.count <= ports && t.inputs.first + t.inputs.count <= inputs));
        assert!(list(h.texts, texts).iter().chain(list(h.names, names)).all(|t| *t < bytes));
        assert!(list(h.name_lists, name_lists).iter().all(|l| l.names.first + l.names.count <= names));
        let vars = list(h.variables, variables);
        assert!(vars.iter().all(|v| v.kind < 12 && (v.initial < bytes || v.initial == u32::MAX)));
        let functions_ = list(h.functions, functions);
        let is_step = |s: u32| s < steps || s == 0xffff;
        for f in functions_ {
            assert!(is_step(f.start) && is_step(f.full_start) && f.display < bytes);
            assert!(f.names.first + f.names.count <= function_names && f.params.first + f.params.count <= params);
        }
        assert!(list(h.params, params).iter().all(|p| p.kind < 12));
        assert!(list(h.curves, curves).iter().all(|c| c.keys.count >= 6 && c.keys.first + c.keys.count <= curve_keys));
        assert!(list(h.exits, exits).iter().all(|e| e.to < steps));
        assert!(list(h.clips, clips).iter().all(|c| c.step < steps));
        assert!(list(h.entries, entries).iter().all(|c| c.step < steps));
        assert!(list(h.listeners, listeners).iter().all(|c| c.step < steps));
        assert!(list(h.waits, waits).iter().all(|c| c.step < steps));
        assert!(list(h.watches, watches).iter().all(|c| c.step < steps && c.variable < variables));
        assert!(list(h.saved, saved).iter().all(|s| s.index < [1, listeners, watches][usize::from(s.of)]));

        let blocks = list(h.values, values);
        let codes = blocks.iter().map(|v| (v.code, v.value_count, v.value_bytes));
        let codes = codes.chain(list(h.steps, steps).iter().map(|s| {
            assert!(s.exits.first + s.exits.count <= exits);
            (s.code, s.value_count, s.value_bytes)
        }));
        for (range, value_count, value_bytes) in codes {
            assert!(range.first + range.count <= instructions);
            let mut made: Vec<u8> = Vec::new();
            let (mut asks, mut node, mut called) = (Vec::new(), None, 0);
            let mut room = 0;
            for i in &code[range.first as usize..(range.first + range.count) as usize] {
                assert!(i.first + u32::from(i.count) <= operands);
                let o = &numbers[i.first as usize..i.first as usize + usize::from(i.count)];
                let op = &OPS[usize::from(i.op)];
                assert_eq!(op.operands.len(), o.len());
                for (letter, n) in op.operands.iter().zip(o) {
                    let below = match letter {
                        b'v' => made.len() as u64,
                        b'k' => asks.len() as u64,
                        b'V' => variables.into(),
                        b'C' => values.into(),
                        b'F' => functions.into(),
                        b'T' => step_types.into(),
                        b'E' => expression_types.into(),
                        b'L' => listeners.into(),
                        b'W' => watches.into(),
                        b'U' => curves.into(),
                        b'S' => steps.into(),
                        b't' => texts.into(),
                        b'b' => bytes.into(),
                        b'A' => functions_[if op.operands[0] == b'F' { o[0] } else { called } as usize].params.count.into(),
                        _ => continue,
                    };
                    assert!(*n < below, "{} {n} of {below}", op.name);
                }
                let place = |ports: Range, n: u64| {
                    assert!(n < u64::from(ports.count));
                    all_ports[ports.first as usize + n as usize]
                };
                match i.op {
                    op::ASK => asks.push(questions[o[0] as usize].ports),
                    op::NEW => node = Some(types[o[0] as usize].ports),
                    op::CALL => called = o[0],
                    op::IN | op::IN_BYTES => {
                        let port = place(asks[o[0] as usize], o[1]);
                        assert!(port.output == 0 && port.kind != 5);
                        let size = if i.op == op::IN { size_of(made[o[3] as usize]) } else { blobs[o[3] as usize].size };
                        inside(port, o[2], size);
                    }
                    op::OUT => assert_eq!(u32::from(place(asks[o[0] as usize], o[1]).size), size_of(i.ty)),
                    op::SET | op::SET_BYTES => {
                        let port = place(node.unwrap(), o[0]);
                        assert!(port.output == 0 && port.kind != 5);
                        let size = if i.op == op::SET { size_of(made[o[2] as usize]) } else { blobs[o[2] as usize].size };
                        inside(port, o[1], size);
                    }
                    op::SET_TEXT | op::SET_TEXT_VALUE => assert_eq!(place(node.unwrap(), o[0]).kind, 5),
                    op::STORE_BYTES if o[1] == 255 => {
                        let kind = &KINDS[usize::from(vars[o[0] as usize].kind)];
                        let size = blobs[o[2] as usize].size as usize;
                        assert!(size == kind.size || (kind.ty == b's' && size < kind.size));
                    }
                    _ => {}
                }
                if i.ty != 0 {
                    made.push(i.ty);
                    room += size_of(i.ty).next_multiple_of(8);
                }
            }
            assert_eq!((made.len() as u32, room), (value_count, value_bytes));
        }
        sum
    }
}

fn size_of(ty: u8) -> u32 {
    KINDS.iter().find(|k| k.ty == ty).unwrap().size as u32
}

fn inside(port: Port, part: u64, size: u32) {
    // The host copies as many reals as the input holds.
    let size = if part == 255 && port.kind == 1 && [8, 12].contains(&port.size) { size.min(port.size.into()) } else { size };
    let from = if part == 255 { 0 } else { part as u32 * 4 };
    let has = u32::from(port.size);
    assert!(from + size <= has, "{size} bytes at {from} of {has}");
    // The host fills up a symbol, a sound symbol and a text with zeros; nothing else may be shorter.
    assert!(part != 255 || size == has || [2, 3, 6].contains(&port.kind), "{size} bytes of {has}, type {}", port.kind);
}

#[test]
fn damaged_programs() {
    let seconds = std::env::var("DAMAGE_SECONDS").ok().map_or(5, |s| s.parse().unwrap());
    let mut files = vec![(common::good().write(), common::list())];
    if let Ok(folder) = std::env::var("DAMAGE_FILES") {
        for entry in std::fs::read_dir(folder).unwrap() {
            let path = entry.unwrap().path();
            if path.extension().is_some_and(|e| e == "ecsp") {
                let list = StepList::parse(include_str!(concat!(env!("OUT_DIR"), "/client_steps.tsv"))).unwrap();
                files.push((std::fs::read(path).unwrap(), list));
            }
        }
    }
    let mut dice = Dice(0x5eed);
    let (mut opened, mut runs, mut slowest, mut most) = (0u64, 0u64, Duration::ZERO, 0);
    let end = Instant::now() + Duration::from_secs(seconds);
    while Instant::now() < end {
        for _ in 0..64 {
            // half of the runs change the small program that uses everything
            let which = if dice.throw(2) == 0 { 0 } else { dice.throw(files.len()) };
            let other = files[dice.throw(files.len())].0.clone();
            let (file, list) = &files[which];
            let mut file = file.clone();
            if dice.throw(200) == 0 {
                file = (0..dice.throw(4000)).map(|_| dice.throw(256) as u8).collect();
                file.splice(0..0, *b"ECSP\x01\0\0\0");
            } else {
                damage(&mut file, &other, &mut dice);
            }
            let before = TAKEN.load(Relaxed);
            MOST.store(before, Relaxed);
            let start = Instant::now();
            let checked = open_with(&file, &Limits { platform: 1, memory: 4 << 20 }, list);
            slowest = slowest.max(start.elapsed());
            let took = MOST.load(Relaxed) - before;
            most = most.max(took);
            assert!(took < 4 << 20 | file.len() * 64, "{took} bytes of memory for {} of file", file.len());
            if let Ok(checked) = checked {
                opened += 1;
                unsafe { read_as_the_host(&checked.header) };
            }
            runs += 1;
        }
    }
    println!("  {runs} files, {opened} opened, slowest {slowest:?}, most memory {} KB", most >> 10);
    assert!(opened > runs / 1000, "nearly nothing gets through: this proves little");
    assert!(slowest < Duration::from_secs(1), "{slowest:?} for one file");
}

/// The C border: a program in, a refusal as text, and nothing left behind.
#[test]
fn through_the_border() {
    let limits = HostLimits { platform: 0, unused: 0, script_memory_max: 4 << 20, map_memory_left: 32 << 20 };
    let mut file = b"ECSP\x01\0\0\0".to_vec();
    file.resize(45, 0);
    let mut why = [1; 40];
    unsafe {
        let program = client_script_open(file.as_ptr(), file.len() as u64, &limits, why.as_mut_ptr(), 40);
        assert!(!program.is_null(), "{:?}", CStr::from_ptr(why.as_ptr()));
        assert_eq!((*program).interface_version, 2);
        read_as_the_host(&*program);
        client_script_close(program);
        client_script_close(std::ptr::null());

        let refused = client_script_open(file.as_ptr(), 9, &limits, why.as_mut_ptr(), 40);
        assert!(refused.is_null());
        assert_eq!(CStr::from_ptr(why.as_ptr()).to_str().unwrap(), "the file ends early (rule 1).");
        client_script_open(file.as_ptr(), 9, &limits, why.as_mut_ptr(), 4);
        assert_eq!(CStr::from_ptr(why.as_ptr()).to_str().unwrap(), "the");
    }
}
