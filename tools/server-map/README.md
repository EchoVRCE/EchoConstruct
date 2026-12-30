# server-map-check

Reads and checks Echo server map files (`<level>.server.json`): one file that tells a game server the network ids, variables, events, places, collision and scripts of a map. A library (`echo_server_map`) and a small command-line program. It needs no game files, no editor and no server.

The format is a draft: `FORMAT.md` describes it, `schema` is for editors, `examples` has two maps and a few scripts. This version reads every section, each at version 1. Scripts are unpacked and loaded with the interpreter in `echo-script`, but not played.

## Check a file

You need [Rust](https://rustup.rs) 1.88 or later and, for zstd, a C compiler (on Windows the Visual C++ build tools). In this folder:

```
cargo run --release -- check my_map.server.json
```

No map at hand? Take `cases/good/yard.server.json`, and `cases/bad/bad_collision/bomb.server.json` for one that is refused.

Several files can stand in one command. Each problem is one line: file, code, place as a JSON pointer, reason. The exit code is 0 if all are fine, 1 if one is refused, 2 for wrong use.

| Answer | What it means |
|---|---|
| `fine` | The file can be loaded. The line counts what is in it. It doesn't say that the map plays well: no server has loaded one yet. |
| `warning` | The file is fine, but something in it is ignored or left out, such as a field this version doesn't know |
| `not_json` | Not JSON, or the same key stands twice in one object |
| `too_big` | Over one of the limits in section 2 of `FORMAT.md` |
| `bad_value`, `bad_ref`, `bad_collision` | A field is missing or has a wrong value; a name points to nothing; the collision block is damaged or doesn't fit its numbers |
| `twice` | Something may stand only once. Also: the game's own rules script runs in a mode whose rules the server counts already |
| `bad_script` | A script in the file is damaged, or it jumps to a step or uses a value that doesn't exist |
| `needs` | The map can't do without a part this server doesn't have, such as running scripts |
| `needs_step` | A script uses steps this server doesn't have. All of them are named. |

Section 13 of `FORMAT.md` has all codes.

- `check --have ids,vars,events FILE` checks as a server that can only do these.
- `check --steps LIST FILE` checks whether a server has every script step the map needs. `LIST` is what the server prints with `--script-steps`: version, step, output and inputs, with tabs between. Without it, steps aren't checked.
- `steps FILE` lists the steps the map's scripts need.
- `check --allow-stock mpl_arena_a FILE` takes a file for one of the game's own levels, which is refused otherwise.
- `ids FILE` lists ids with handles, targets, and the disc's id for each kind of client.

## In a server

```rust
let host = Host { have: &Capability::ALL, stock: &["mpl_arena_a"], allowed: &[] };
let loaded = echo_server_map::load(&bytes, &host)?;           // Err: 1 to 20 problems
let row = loaded.map.client(asked_level);                     // which kind of client is this?
let answer = row.and_then(|row| loaded.map.ids_reply(row, asked_level));
```

`loaded.map.scripts` then has each program as text, with the objects it runs on. `programs::load` (feature `programs`, on by default) goes one step further: it loads them with the server's own steps, leaves out what is optional, and gives the rows for `echo_script::Map::new`. A server that does this itself turns the feature off and needs no `echo-script` from here.

The caller checks a file's size before reading it into memory (`limits::FILE_BYTES`). Everything after that is up to `load`: it counts before it allocates, unpacks at most the stated size, and has no `unsafe` code of its own.

## Test files

`cargo test` runs them. `cases/good` must load, `cases/bad/<code>` must be refused with that code. They are made-up maps with made-up scripts, apart from `stock_arena`, which carries hashes of the game's arena.

## Dependencies

`echo-script` is a copy of the crate we offer to Echo-RS, without its tests. Change it there first.

| Crate | For | Licence |
|---|---|---|
| `serde`, `serde_json` | JSON | MIT or Apache-2.0 |
| `sha2` | SHA-256 | MIT or Apache-2.0 |
| `zstd` | Unpacking collision and scripts; contains Meta's C library | BSD-3-Clause; the C library BSD-3-Clause and BSD-2-Clause |

What these bring along is MIT, or MIT or Apache-2.0, or (`memchr`) MIT or Unlicense.
