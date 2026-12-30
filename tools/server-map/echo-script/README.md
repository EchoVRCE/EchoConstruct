# echo-script

Runs the server half of an Echo VR map's scripts. A script is a graph of steps such as "wait 1 s", "if" or "send this event", stored as JSON ([FORMAT.md](FORMAT.md)). This crate reads it, checks all of it, and plays it one frame at a time. It never runs compiled code.

The files come from strangers. So the crate has no unsafe code, no dependencies, no clock, and no access to files or the network. A script can do only what the server offers as a step.

```rust
use echo_script::{Act, Call, Host, HostStep, Limits, Map, Program, Row};

struct Server;
impl Host for Server {
    fn steps() -> &'static [HostStep<Self>] {
        const { &[HostStep::act("ServerNews", &["text"], Server::news)] }
    }
}
impl Server {
    fn news(&mut self, call: &Call) -> Act {
        println!("{:.1} s: {}", call.now_us as f64 / 1e6, call.text(0));
        Act::Done
    }
}
let text = r#"{"program": 1, "name": "hello", "starts": [{"on": "start", "step": 0}], "steps": [
    {"id": "1", "do": "DelayNode", "in": {"time": {"r": 1.0}}, "next": [1]},
    {"id": "2", "do": "ServerNews", "in": {"text": {"t": "Hello"}}, "next": [0]}]}"#;
let limits = Limits::default();
let program = Program::load(text, &limits).map_err(|problems| problems[0].clone())?;
let mut map = Map::new(vec![Row::new(program.into(), 1, 2)], 77, limits)?;
for frame in 1..=600 {
    map.frame(frame * 8333, &mut Server);
}
# Ok::<(), echo_script::Problem>(())
```

## What the server does

- **Steps.** `Host::steps` lists every step the server has, each with its name in the game, its inputs and a method: `ask` answers a question, `ask_text` answers with a text, `act` does something. A program that needs a step that isn't there is refused, and the message names the missing steps.
- **Events.** `Map::event` is for what the server says, `Map::player_event` for what a player's game sent. Players' events have work of their own, so a player can't use up a script's.
- **Time.** Call `Map::frame` once per frame. `Host::out_of_time` can end the scripts' work for this frame; they go on in the next one. That never ends a match.
- **The end.** `frame` gives an `End` when a script did too much again and again, or when the match took too long. Only this match is affected.

## Limits

`Limits::default()` allows a script 200,000 units of work in a frame and a map 300,000. A unit is about 4 ns; `FORMAT.md` 10.6 of `echo-server-map` lists what costs how many. A script that goes over ten times within a minute is stopped, and `Map::fault` says at which step. The other limits (size, threads, nesting, memory, waiting events) are fields of `Limits` or constants beside the code they protect.

A step of the server costs what its row says, not what it takes. Give a slow one a `price`. Where the map decides how much a step has to do, count it and give it back from `Host::extra_work`: the script pays, and the clock is asked sooner. Only units stop a script, `out_of_time` just puts it off.

## Examples and tests

`examples/` has three made-up modes: king of the hill, gun game and infection. None of them is a script of the game. `examples/play.rs` plays one with a list of events. In this folder:

```text
cargo run --example play examples/king_of_the_hill.json tests/data/king_of_the_hill.input.tsv
```

`cargo test -p echo-script` (a plain `cargo test` in the main folder runs the server's tests only) also runs programs that mean harm (`tests/hostile.rs`) and programs damaged at random with a fixed seed (`tests/damaged.rs`). `DAMAGED_SECONDS=600` makes the last one go on for ten minutes.

Needs Rust 1.85. MIT, see `LICENSE`.
