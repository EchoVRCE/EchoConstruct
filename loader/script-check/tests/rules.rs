//! Every rule of docs/formats/client_script.md: a program that keeps them all, and one bad file for each way to break one.

mod common;

use common::*;
use script_check::Limits;
use script_check::program::op::*;

type Spoil = fn(&mut File);

const LAST_RULE: u8 = 31;

const BAD: &[(u8, &str, Spoil)] = &[
    (2, "too many threads", |f| f.threads = 4097),
    (2, "a long text", |f| f.texts.push(vec![b'x'; 1024])),
    (2, "running calls", |f| f.functions[0].running = 257),
    (2, "a listener's threads", |f| f.listeners[0].limit = 257),
    (2, "a long step", |f| f.before_end(SHOWS, vec![i(DELAY, &[]); 1024])),
    (2, "parts of a timeline", |f| f.before_end(TIMELINE, vec![i(SPAWN, &[0, 0, 0]); 64])),
    (2, "a log line's arguments", |f| f.before_end(LOOPS, vec![i(TRACE_ARG, &[0]); 9])),
    (2, "a step's values", |f| f.before_end(PICKS, vec![i(VAR, &[1]); 1000].into_iter().chain((0..60).map(|_| i(ASK, &[0]))).collect())),
    (3, "an exit to no step", |f| f.exits[0].2 = 11),
    (3, "an exit of no step", |f| f.exits.push((11, 0, 0))),
    (3, "a kind", |f| f.variables[0].0 = 12),
    (3, "an entry", |f| f.entries[0].1 = 11),
    (3, "a function's start", |f| f.functions[0].start = 11),
    (3, "a watch", |f| f.watches[0].0 = 5),
    (3, "a saved counter", |f| f.saved[0].1 = 2),
    (3, "an instruction", |f| f.step(PICKS)[0].0 = 200),
    (3, "a variable", |f| f.step(PICKS)[0] = i(VAR, &[5])),
    (3, "a function", |f| f.step(CALLS)[1] = i(CALL, &[3])),
    (3, "a parameter", |f| f.step(CALLS)[2] = i(ARG, &[2, 255, 0])),
    (3, "a parameter read", |f| f.values[1][0] = i(PARAM, &[0, 2])),
    (3, "a text", |f| f.step(SHOWS)[4] = i(SET_TEXT, &[hash("caption"), 3])),
    (3, "a value block", |f| f.step(SHOWS)[1] = i(VALUE, &[2])),
    (3, "a curve", |f| f.step(CLIPS)[0] = i(CURVE, &[1])),
    (3, "a step to start", |f| f.step(TIMELINE)[0] = i(SPAWN, &[11, 0, 0])),
    (3, "a listener", |f| f.step(SENDS)[4] = i(SEND_ONE, &[2, 0, 1, 2, 0])),
    (3, "a watch to start", |f| f.step(SENDS)[11] = with(WATCH, &[1], &[0; 4])),
    (3, "a step type", |f| f.step(SHOWS)[0] = i(NEW, &[1])),
    (3, "an expression type", |f| f.values[0][0] = i(ASK, &[1])),
    (3, "a test's variable", |f| f.listeners[0].tests[0] = (2, 5)),
    (3, "a test's block", |f| f.listeners[0].tests[2] = (3, 2)),
    (4, "steps", |f| f.steps[1].0 = 10),
    (4, "exits", |f| f.exits[1] = f.exits[0]),
    (4, "a text", |f| f.texts[2] = f.texts[0].clone()),
    (4, "a variable", |f| f.variables.push((INT, 100, vec![]))),
    (4, "a function's name", |f| f.functions[1].names = vec![201]),
    (4, "a parameter", |f| f.functions[0].params[1].1 = 300),
    (5, "a start value", |f| f.variables[0].2 = vec![1; 8]),
    (5, "an object's start value", |f| f.variables[1].2 = vec![1; 24]),
    (5, "a string without an end", |f| f.variables[2].2 = vec![1; 64]),
    (5, "a zero in a text", |f| f.texts[0] = b"a\0b".to_vec()),
    (5, "a zero in a name", |f| f.name_lists[0].1[0] = vec![0]),
    (6, "a value before it is made", |f| f.step(PICKS)[1] = i(A_SPACE, &[1])),
    (6, "a value of another type", |f| f.step(PICKS)[1] = i(Q_LOW, &[0])),
    (6, "a choice of two types", |f| f.before_end(PICKS, vec![i(SELECT, &[6, 1, 2])])),
    (6, "an argument's value after the call", |f| {
        f.step(CALLS).insert(2, i(VAR, &[1]));
        *f.step(CALLS) = vec![i(CALL, &[0]), i(VAR, &[1]), i(CALL_RUN, &[]), i(STORE, &[1, 255, 0]), i(LEAVE, &[0])];
    }),
    (6, "a loop's condition", |f| f.step(LOOPS)[0] = i(VAR, &[0])),
    (7, "a step's instruction in a block", |f| f.values[1].insert(0, i(DELAY, &[]))),
    (7, "a block's instruction in a step", |f| f.before_end(PICKS, vec![i(RET, &[0])])),
    (7, "a block without a result", |f| drop(f.values[1].pop())),
    (7, "something after the result", |f| f.values[1].push(i(GAME_TIME, &[]))),
    (8, "a step that doesn't leave", |f| drop(f.step(PICKS).pop())),
    (8, "an empty step", |f| f.step(LOOPS).clear()),
    (8, "something after leaving", |f| f.step(PICKS).push(i(LEAVE, &[0]))),
    (9, "two game steps", |f| f.step(SHOWS).insert(0, i(NEW, &[0]))),
    (9, "an input without a game step", |f| drop(f.step(SHOWS).remove(0))),
    (9, "a clip's instruction outside a clip", |f| f.clips.clear()),
    (9, "a call and a loop", |f| *f.step(CALLS).last_mut().unwrap() = i(WHILE, &[])),
    (10, "an output before the question", |f| f.values[0].swap(7, 8)),
    (10, "an input after the question", |f| f.values[0].swap(6, 7)),
    (10, "a question twice", |f| f.values[0].insert(7, i(ASK_RUN, &[0]))),
    (10, "a question never asked", |f| f.values[1].insert(0, i(ASK, &[0]))),
    (11, "a case without a switch", |f| f.before_end(LOOPS, vec![i(CASE, &[1, 1])])),
    (11, "a part without a timeline", |f| f.before_end(LOOPS, vec![i(SPAWN, &[0, 0, 0])])),
    (11, "an argument without a call", |f| drop(f.step(CALLS).remove(1))),
    (11, "a call that isn't run", |f| drop(f.step(CALLS).drain(3..6))),
    (11, "a result before the call", |f| f.step(OTHERS).swap(4, 5)),
    (11, "a repeat without its beginning", |f| *f.step(LOOPS) = vec![i(REPEAT_EVER, &[])]),
    (12, "a part of a number", |f| f.step(PICKS)[0] = i(VAR_PART, &[0, 0])),
    (12, "a fourth part of three", |f| f.step(PICKS)[0] = i(VAR_PART, &[3, 3])),
    (12, "a lane", |f| f.before_end(PICKS, vec![i(VAR, &[3]), i(LANE, &[7, 3])])),
    (12, "an object's place", |f| f.before_end(PICKS, vec![i(STORE, &[1, 0, 1])])),
    (12, "an argument's place", |f| f.step(CALLS)[2] = i(ARG, &[1, 0, 0])),
    (13, "a variable's size", |f| f.step(SENDS)[10] = with(STORE_BYTES, &[0, 255], &[0; 8])),
    (13, "a watch's size", |f| f.step(SENDS)[11] = with(WATCH, &[0], &[0; 8])),
    (13, "a string without an end", |f| f.step(SENDS)[10] = with(STORE_BYTES, &[2, 255], &[1; 64])),
    (13, "an object made of bytes", |f| f.step(SENDS)[10] = with(STORE_BYTES, &[1, 255], &[1; 24])),
    (13, "an input object made of bytes", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("who"), 255], &[0; 24])),
    (13, "a question's object made of bytes", |f| f.values[0][3] = with(IN_BYTES, &[0, hash("who"), 255], &[0; 24])),
    (14, "an object made of numbers", |f| f.step(PICKS)[2] = i(CONST_I, &[5])),
    (14, "an object made of two", |f| {
        f.variables.push((OBJECT, 105, vec![]));
        let end = i(LEAVE, &[0]);
        *f.step(PICKS) = vec![i(VAR, &[1]), i(VAR, &[5]), i(A_SPACE, &[0]), i(A_INDEX, &[0]), i(A_GENERATION, &[1]), i(A_JOIN, &[2, 3, 4, 2]), end];
    }),
    (14, "an object that changed in between", |f| {
        *f.step(PICKS) = vec![
            i(VAR, &[1]),
            i(A_SPACE, &[0]),
            i(A_INDEX, &[0]),
            with(STORE_BYTES, &[1, 255], &[0xff; 24]),
            i(VAR, &[1]),
            i(A_GENERATION, &[3]),
            i(A_JOIN, &[1, 2, 4, 1]),
            i(LEAVE, &[0]),
        ];
    }),
    (15, "a choice of nothing", |f| *f.step(LOOPS) = vec![i(RANDOM, &[0])]),
    (15, "a huge shuffle", |f| *f.step(LOOPS) = vec![i(SHUFFLE, &[1025, 0])]),
    (15, "a join of nothing", |f| *f.step(LOOPS) = vec![i(JOIN, &[0])]),
    (16, "an unknown step", |f| f.step_types.push(99)),
    (16, "a step for the game's own scripts", |f| f.step_types.push(2)),
    (16, "a refused step", |f| f.step_types.push(3)),
    (16, "an unknown question", |f| f.expression_types.push((99, vec![]))),
    (17, "an unknown input", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[1, 255], &[0; 12])),
    (17, "an input's size", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("place"), 255], &[0; 16])),
    (17, "an input's type", |f| f.step(SHOWS)[2] = i(SET, &[hash("place"), 255, 0])),
    (17, "a part outside an input", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("place"), 3], &[0; 4])),
    (17, "an output as an input", |f| f.values[0][2] = i(IN, &[0, hash("count"), 255, 0])),
    (17, "an input as an output", |f| f.values[0][8] = i(OUT, &[0, hash("n")])),
    (17, "the inputs of a question", |f| f.expression_types[0].1[0].2 = 8),
    (17, "the order of a question's inputs", |f| f.expression_types[0].1.swap(0, 1)),
    (18, "a pointer from a number", |f| f.step(SHOWS)[4] = with(SET_BYTES, &[hash("caption"), 255], &[1; 8])),
    (18, "a question's pointer from a number", |f| f.values[0][4] = with(IN_BYTES, &[0, hash("hint"), 255], &[1; 8])),
    (18, "a text into a number", |f| f.step(SHOWS)[4] = i(SET_TEXT, &[hash("label"), 0])),
    (19, "a number outside its limits", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("slot"), 255], &[4, 0, 0, 0])),
    (19, "a fixed value outside its limits", |f| f.step(SHOWS)[1] = i(CONST_I, &[0xffff_ffff])),
    (19, "a real that isn't finite", |f| f.step(SHOWS)[7] = i(CONST_F, &[0x7f80_0000])),
    (19, "a vector without a length", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("aim"), 255], &[0; 12])),
    (19, "a long text", |f| f.step(SHOWS)[4] = i(SET_TEXT, &[hash("caption"), 1])),
    (19, "an input that isn't for maps", |f| f.step(SHOWS)[3] = with(SET_BYTES, &[hash("old"), 255], &[0; 4])),
    (19, "an input that must be set", |f| {
        f.step_types.push(5);
        *f.step(LOOPS) = vec![i(NEW, &[1]), i(RUN, &[])];
    }),
    (20, "a log line's level", |f| f.step(SENDS)[9] = i(TRACE, &[9, 1])),
    (20, "a log line that writes", |f| f.texts[1] = b"%n and %s".to_vec()),
    (20, "a log line's width", |f| f.texts[1] = b"%*i and %s".to_vec()),
    (20, "a log line's order", |f| f.texts[1] = b"%s and %i".to_vec()),
    (20, "too few arguments", |f| f.texts[1] = b"%i and %s and %s".to_vec()),
    (20, "too many arguments", |f| f.texts[1] = b"%i".to_vec()),
    (20, "a line that ends early", |f| f.texts[1] = b"%i and %s %".to_vec()),
    (21, "an event's own data", |f| f.step(SENDS)[3] = i(SEND, &[0, 1, 2, 4096])),
    (22, "a parameter from an entry", |f| f.entries.push((2, INSIDE as u16))),
    (22, "a parameter along an exit", |f| f.exits.insert(1, (0, 1, INSIDE as u16))),
    (22, "a parameter through a timeline", |f| f.step(TIMELINE)[0] = i(SPAWN, &[INSIDE as u64, 0, 1])),
    (22, "a parameter of another kind", |f| f.functions[2].start = INSIDE as u16),
    (22, "a parameter only one function has", |f| f.step(INSIDE).insert(1, i(PARAM_PART, &[0, 1, 4]))),
    (23, "another function's result", |f| f.step(CALLS)[4] = i(RESULT, &[1, 0, 255])),
    // `value` can't stand in a block, so rule 7 answers for rule 24
    (7, "a block that runs a block", |f| f.values[1].insert(0, i(VALUE, &[0]))),
    (25, "a sender without its listener", |f| f.listeners[1].direct = 0),
    (25, "a listener without its sender", |f| f.listeners[0].direct = 1),
    (25, "a test of another type", |f| f.listeners[0].tests[0] = (2, 0)),
    (25, "a test with a parameter", |f| f.listeners[0].tests[2] = (3, 1)),
    (25, "a wait without its step", |f| f.waits[0].1 = LOOPS as u16),
    (25, "a step without its wait", |f| f.waits.clear()),
    (25, "a watched string", |f| f.watches.push((2, 0, 1))),
    (26, "a clip that runs backwards", |f| f.clips[0].1 = [2, 1, 1]),
    (26, "a clip from before the start", |f| f.clips[0].1 = [-1, 1, 1]),
    (26, "two clips of a step", |f| f.clips.push(f.clips[0])),
    (26, "a curve's keys", |f| drop(f.curves[0].1.pop())),
    (26, "a curve without keys", |f| f.curves[0].1.clear()),
    (26, "a curve that isn't finite", |f| f.curves[0].0[0] = f32::NAN),
    (26, "a curve that runs backwards", |f| f.curves[0].1[0] = 2.0),
    (27, "memory", |f| {
        let params: Vec<_> = (0..11).map(|n| (STRING, 1000 + n)).collect();
        f.functions.extend((0..40).map(|n| Function { names: vec![2000 + n], params: params.clone(), running: 256, start: 0xffff }));
    }),
    (28, "parameters", |f| f.functions[2].params = (0..13).map(|n| (STRING, 1000 + n)).collect()),
    (29, "a saved game", |f| f.threads = 4096),
    (31, "an argument of another type", |f| f.step(OTHERS)[3] = i(XARG, &[300, 1])),
    (31, "an argument of another type that only the game's function names", |f| f.step(OTHERS)[3] = i(XARG, &[302, 0])),
    (31, "a result of another type",|f| f.step(OTHERS)[5] = i(XRESULT, &[301, 0])),
    (31, "a function the game calls with another type", |f| {
        f.functions.push(Function { names: vec![210], params: vec![(INT, 300)], running: 1, start: 0xffff });
    }),
    (12, "a whole asset as a lane", |f| f.before_end(PICKS, vec![i(CONST_Q, &[1]), i(ASSET, &[7, 7, 7, 7]), i(LANE, &[8, 255])])),
    (30, "a flag of two", |f| f.before_end(LOOPS, vec![i(CONST_B, &[2])])),
];

#[test]
fn a_good_program_is_opened() {
    let checked = open(&good().write()).map_err(|e| e.to_string()).unwrap();
    let p = checked.program();
    assert_eq!((p.steps.len(), p.values.len(), p.threads), (11, 2, 8));
    let show = &p.step_types[0];
    assert_eq!((show.ports.count, show.per_frame, show.flags), (10, 8, 0));
    assert_eq!(p.expression_types[0].flags, 1);
    // `n` became the input's place, and a value that is worked out has its guard there.
    let set = p.instructions[p.steps[SHOWS].code.first as usize + 2];
    assert_eq!(p.operands_of(set)[0], 0);
    let slot = p.ports[show.ports.first as usize];
    let guard = p.guards[slot.guards.first as usize];
    assert_eq!((p.blob(u64::from(slot.text)), slot.guards.count, guard.low, guard.high), (&b"slot"[..], 1, 0.0, 3.0));
}

#[test]
fn every_rule_refuses() {
    let mut wrong = Vec::new();
    for (rule, name, spoil) in BAD {
        let mut file = good();
        spoil(&mut file);
        match open(&file.write()) {
            Ok(_) => wrong.push(format!("rule {rule}, {name}: opened")),
            Err(e) if e.rule != *rule => wrong.push(format!("rule {rule}, {name}: {e}")),
            Err(e) if e.to_string().len() > 200 => wrong.push(format!("rule {rule}, {name}: a long refusal")),
            Err(_) => {}
        }
    }
    assert!(wrong.is_empty(), "{}", wrong.join("\n"));
    let missing: Vec<u8> = (2..=LAST_RULE).filter(|r| *r != 24 && !BAD.iter().any(|(rule, ..)| rule == r)).collect();
    assert!(missing.is_empty(), "rules without a bad file: {missing:?}");
}

/// Rule 1, and the guard against a count that promises more than the file holds.
#[test]
fn a_cut_file_is_refused() {
    let file = good().write();
    for length in 0..file.len() {
        let refused = open(&file[..length]).err().unwrap_or_else(|| panic!("{length} bytes are enough"));
        assert_eq!(refused.rule, 1, "{length} bytes: {refused}");
    }
    let mut longer = file.clone();
    longer.push(0);
    assert_eq!(open(&longer).err().unwrap().rule, 1);
    let mut other = file.clone();
    other[4] = 2;
    assert_eq!(open(&other).err().unwrap().rule, 1);
    assert_eq!(open(&vec![b'x'; (2 << 20) + 1]).err().unwrap().rule, 2);
}

#[test]
fn a_step_of_the_other_platform_is_refused_there_only() {
    let mut file = good();
    file.step_types.push(4);
    let file = file.write();
    assert!(open(&file).is_ok());
    let quest = Limits { platform: 2, memory: 4 << 20 };
    assert_eq!(script_check::open_with(&file, &quest, &list()).err().unwrap().rule, 16);
}

#[test]
fn an_object_put_together_again_by_the_same_choices_is_allowed() {
    let mut file = good();
    let choose = |part| i(SELECT, &[1, part, part + 1]);
    *file.step(PICKS) = vec![
        i(VAR, &[1]),
        i(VAR, &[4]),
        i(A_SPACE, &[0]),
        i(CONST_Q, &[u64::MAX]),
        choose(2),
        i(A_INDEX, &[0]),
        i(CONST_I, &[0xffff_ffff]),
        choose(5),
        i(A_GENERATION, &[0]),
        i(CONST_I, &[0xffff]),
        choose(8),
        i(A_NAME, &[0]),
        i(A_JOIN, &[4, 7, 10, 11]),
        i(STORE, &[1, 255, 12]),
        i(LEAVE, &[0]),
    ];
    open(&file.write()).map_err(|e| e.to_string()).unwrap();
}

/// Reals of a wider value for a whole input, and an asset's own numbers.
#[test]
fn the_start_of_a_wider_value_and_the_numbers_of_an_asset_open() {
    let real = |n| i(CONST_F, &[n]);
    let mut file = good();
    *file.step(SHOWS) = vec![i(NEW, &[0]), real(1), i(VEC4, &[0, 0, 0, 0]), i(SET, &[hash("place"), 255, 1]), i(RUN, &[])];
    let numbers = (5..9).map(|part| i(LANE, &[1, part]));
    let compared = [i(Q_NE, &[2, 5]), i(PICK, &[6, 0, 1])];
    *file.step(PICKS) = [i(CONST_Q, &[7]), i(ASSET, &[0, 0, 0, 0])].into_iter().chain(numbers).chain(compared).collect();
    open(&file.write()).map_err(|e| e.to_string()).unwrap();

    *file.step(SHOWS) = vec![i(NEW, &[0]), real(1), i(VEC2, &[0, 0]), i(SET, &[hash("place"), 255, 1]), i(RUN, &[])];
    assert_eq!(open(&file.write()).err().unwrap().rule, 17, "too few reals");
}

/// The examples of the format's note, but the one whose types are made up.
#[test]
fn the_examples_open() {
    let text = include_str!("../../../docs/formats/client_script_examples.txt");
    let mut opened = 0;
    for line in text.lines().filter(|l| !l.starts_with("game\t")) {
        let (name, hex) = line.split_once('\t').unwrap();
        let bytes: Vec<u8> = (0..hex.len() / 2).map(|k| u8::from_str_radix(&hex[2 * k..2 * k + 2], 16).unwrap()).collect();
        open(&bytes).map_err(|e| format!("{name}: {e}")).unwrap();
        opened += 1;
    }
    assert_eq!(opened, 4);
}
