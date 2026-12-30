# The script program (`ECSP`)

A map's own script as data: the player's game reads it, checks it and runs it with the loader's own host. It holds no
machine code. `src/scripting/client_program.cpp` makes it from the same text the compiled way builds, so both do the
same. One file serves the PC (x64) and the Quest (ARM64).

Status: draft of version 1. The limits are provisional until the measured times are in.

## Bytes

- Little-endian, no padding, no offsets, no sizes or places of anything in the game's memory, no addresses. `u8`..`u64`: whole numbers.
- `list8 / list16 / list32 of X`: a count of that width, then the entries. `bytes8 / bytes16`: a count, then the bytes.
- Hashes are the game's 64-bit name hashes. A step in a list is its place in the step table (`u16`).
- `[..]` stands only when the field before says so. The sections stand in this order, each always there:

| Section | Holds |
|---|---|
| head | `"ECSP"`, u32 version = 1, u16 threads, u16 thread data |
| step types | list16 of u64: the type hashes of the game's steps it uses |
| expression types | list16 of {u64 type hash, list16 of inputs {u64 name, u8 type, u8 width}} |
| texts | list16 of bytes16 |
| name lists | list8 of {u64 type, list16 of bytes8}: the names the game asks for by type |
| variables | list16 of {u8 kind, u64 name, u8 has id, [u64 id], bytes8 start value (empty: the kind's own)} |
| functions | list16 of {list8 of u64 names (its own first), bytes8 name for the log, list8 of parameters {u8 kind, u64 name, u8 is an actor name}, u32 running, u16 start, u32 full running, [u16 full start]} |
| curves | list16 of {u32 fps, u32 start, u32 end, list16 of u32}: bits of reals, six per key |
| values | list16 of code |
| steps | list16 of {u64 number, code}, ascending by number |
| exits | list32 of {u16 step, u64 pin, u16 to}, ascending by step, then pin |
| clips | list16 of {u16 step, i64 start, i64 end, i64 length}, microseconds |
| entries | list16 of {u8 when (0 initialize, 1 autorun, 2 run, 3 checkpoint), [u64 checkpoint], u16 step} |
| listeners | list16 of {u64 event, u32 limit, u16 step, u8 direct, u8 once, test object, test component, test gate} |
| waits | list16 of {u64 event, u16 step, test object} |
| watches | list16 of {u16 variable, u16 step, u32 limit, u8 from outside} |
| saved counters | list16 of {u8 of (0 nothing, 1 listener, 2 watch), [u16 index], u8 in (0 events, 1 event groups, 2 variable groups), [u64 group], u64 key} |

- Code: a list16 of {u8 instruction, operands}. A test: {u8 kind (0 any, 1 constant, 2 variable, 3 value block), then nothing, u64, u16, u16}.
- Kinds: 0 flag, 1 int, 2 real, 3 symbol, 4 sound symbol, 5 string, 6 object, 7 real2, 8 real3, 9 real4, 10 rotation, 11 asset element.
  A kind's own start value: zeros; for a symbol and an object as the generated text sets it (all ones; the object named as the variable). An object's start value is its name alone, 8 bytes.
- An expression's inputs: all of them, in the order of its table, also those no instruction fills (they answer zeros). The game
  asks by name and type; another type isn't answered, the right one gets `width` bytes. Types: 0 int (4 bytes), 1 real
  (4, 8, 12 or 16), 2 symbol (8), 3 sound symbol (8 or 4), 4 flag (1), 5 text pointer (8 for the file; the host has its own pointers),
  6 text (64), 7 object (24).
- A function's start 0xFFFF: its definition leads nowhere; a thread started there ends at its first turn.
- Functions stand in the generated script's own order, which a saved game has too. In a script with a function that has a
  full start, a saved game has the variables ascending by signed name hash.
- A listener's `once`: 1 = a thread that ends doesn't make room for another, so the limit is how many it ever starts.

## Values and instructions

Types: `f` real, `i` 32-bit whole number, `b` flag byte, `q` hash or 64-bit number, `s` text of 64 bytes, `a` object, `2` `3` `4`
reals together, `e` asset element. A kind's type: flag b; int and sound symbol i; real f; symbol q; string s; object a;
real2 2; real3 3; real4 and rotation 4; asset element e.

Instructions run one after the other; there is no jump. Each one that makes a value gives it the next number of its code
(0, 1, ..); `ask`s count by themselves. A value is worked out where it stands, every time, also when nothing uses it. Two
uses of a value block run it twice, as the original does.

Operands: `v` value, `k` ask, `V` variable, `C` value block, `F` function, `T` step type, `E` expression type, `L` listener,
`W` watch, `U` curve, `S` step, `t` text (all u16); `A` parameter, `p` part, `B` byte (u8); `n` input or output name, `h` hash or
number, `P` exit (u64); `i` u32; `b` bytes8, always last. A part of a variable or a value: 0 to 3 = x y z w, 4 = an object's
name, 5 to 8 = an asset element's type, name, element name, element type, 255 = the whole. In `in`, `param.part`, `store.param`,
`arg` and `result` it counts in 4 bytes from the start (4 in an object = its name). Part 0 of several reals is the first one, 255 is all of them.

What the originals' machine code does, and the exporter writes out: a whole number as a condition asks whether any of its 32 bits is
set (`i.ne` with 0; `not` of that when negated), a hash likewise (`q.ne`), a real whether it isn't 0 (`f.ne`). One of several reals is
taken with `lane` or `param.part`, never by using the whole as one. "No object" passed as four reals is `const.a` with all ones.
A `shuffle` of 0 exits leaves by 0 and still has its place in a saved game.

"Leaves" ends the step: the thread goes to the step its exit leads to; an exit that isn't in the table ends the thread; -1
keeps it here for the next frame. What a step remembers (rounds, children, first time or not) stays with the thread or the
graph, as in the original. The last column: how often the 567 scripts of the game use it, and how many of them.

<!-- ops -->
| No. | Name | Makes | Operands | Where | Meaning | Uses / scripts |
|---|---|---|---|---|---|---|
| 0 | `const.f` | f | i | both | a real, by its bits | 6525 / 227 |
| 1 | `const.i` | i | i | both | a whole number | 8308 / 366 |
| 2 | `const.b` | b | B | both | a flag byte | 726 / 109 |
| 3 | `const.q` | q | h | both | a hash or 64-bit number | 10782 / 414 |
| 4 | `const.s` | s | t | both | a text (at most 63 bytes, zeros after it) | 2043 / 155 |
| 5 | `const.a` | a | h | both | the object with this name and no place: space -1, index -1, generation 0xFFFF; all ones = no object | 5119 / 338 |
| 6 | `var` | ? | V | both | the variable's value | 23032 / 521 |
| 7 | `var.part` | ? | Vp | both | one part of the variable | 6080 / 252 |
| 8 | `param` | ? | FA | both | the running function's parameter | 2931 / 199 |
| 9 | `param.part` | ? | FAp | both | one part of it | 173 / 29 |
| 10 | `game.time` | q |  | both | the graph's time, microseconds | 529 / 77 |
| 11 | `game.delta` | q |  | both | the length of this frame, microseconds | 297 / 79 |
| 12 | `game.seed` | i |  | both | the graph's seed | 137 / 27 |
| 13 | `game.closing` | b |  | both | whether the graph is shutting down | 1 / 1 |
| 14 | `thread.start` | q |  | both | the thread's start time | 150 / 33 |
| 15 | `thread.spawn` | q |  | both | the time it was spawned | 23 / 12 |
| 16 | `thread.timeline` | q |  | both | the start of its timeline | 0 / 0 |
| 17 | `thread.end` | q |  | both | the end of its clip | 0 / 0 |
| 18 | `thread.actor` | q |  | both | the name of the object whose event started it | 1 / 1 |
| 19 | `thread.loop` | i |  | both | the number of its round | 277 / 27 |
| 20 | `f.add` | f | vv | both | a + b | 3175 / 171 |
| 21 | `f.sub` | f | vv | both | a - b | 2618 / 171 |
| 22 | `f.mul` | f | vv | both | a * b | 4581 / 156 |
| 23 | `f.div` | f | vv | both | a / b | 1420 / 146 |
| 24 | `f.divz` | f | vv | both | a / b as the game's checked division: a zero b logs and gives what the generated helper gives | 327 / 72 |
| 25 | `f.round` | f | vv | both | a rounded to steps of b | 6 / 5 |
| 26 | `f.powi` | f | vv | both | a to the power b | 22 / 2 |
| 27 | `f.lerp` | f | vvv | both | (1 - c) * a + c * b, three operations in this order, never joined | 96 / 7 |
| 28 | `f.sin` | f | v | both | sine | 288 / 32 |
| 29 | `f.invsqrt` | f | v | both | 1 / square root | 170 / 39 |
| 30 | `f.acos` | f | v | both | arc cosine | 13 / 8 |
| 31 | `f.atan` | f | v | both | arc tangent | 9 / 3 |
| 32 | `f.min` | f | vv | both | a < b ? a : b (this order decides for NaN) | 0 / 0 |
| 33 | `f.max` | f | vv | both | a > b ? a : b | 0 / 0 |
| 34 | `f.abs` | f | v | both | the sign bit cleared | 606 / 97 |
| 35 | `f.neg` | f | v | both | the sign bit turned | 46 / 8 |
| 36 | `f.gt` | b | vv | both | a > b | 1902 / 168 |
| 37 | `f.ge` | b | vv | both | a >= b | 1423 / 149 |
| 38 | `f.ne` | b | vv | both | a != b | 0 / 0 |
| 39 | `f.unordered` | b | vv | both | either is NaN | 20 / 7 |
| 40 | `f.eq_unordered` | b | vv | both | neither smaller nor larger (NaN: true) | 20 / 7 |
| 41 | `not` | b | v | both | 1 for 0, else 0 | 4446 / 299 |
| 42 | `select` | ? | vvv | both | a != 0 ? b : c; both are worked out before | 10832 / 325 |
| 43 | `b.to_i` | i | v | both | the byte as a number | 5345 / 318 |
| 44 | `i.add` | i | vv | both | a + b, wraps | 810 / 119 |
| 45 | `i.sub` | i | vv | both | a - b, wraps | 420 / 78 |
| 46 | `i.mul` | i | vv | both | a * b, wraps | 624 / 50 |
| 47 | `i.and` | i | vv | both | bits | 22 / 10 |
| 48 | `i.or` | i | vv | both | bits | 7 / 4 |
| 49 | `i.xor` | i | vv | both | bits | 341 / 35 |
| 50 | `i.shl` | i | vv | both | a << (b & 31) | 1 / 1 |
| 51 | `i.shr` | i | vv | both | a >> (b & 31), zeros in | 205 / 32 |
| 52 | `i.sar` | i | vv | both | a >> (b & 31), sign in | 63 / 17 |
| 53 | `i.mulhi` | i | vv | both | the high half of the signed product | 23 / 5 |
| 54 | `i.div` | i | vv | both | signed; b = 0 gives 0, smallest / -1 wraps | 1 / 1 |
| 55 | `i.rem` | i | vv | both | signed; b = 0 gives 0, smallest % -1 gives 0 | 8 / 3 |
| 56 | `i.eq` | b | vv | both | a == b | 4714 / 321 |
| 57 | `i.ne` | b | vv | both | a != b | 4522 / 277 |
| 58 | `i.ugt` | b | vv | both | unsigned a > b | 59 / 19 |
| 59 | `i.uge` | b | vv | both | unsigned a >= b | 0 / 0 |
| 60 | `i.ult` | b | vv | both | unsigned a < b | 0 / 0 |
| 61 | `i.ule` | b | vv | both | unsigned a <= b | 3 / 1 |
| 62 | `i.gt` | b | vv | both | signed a > b | 283 / 77 |
| 63 | `i.ge` | b | vv | both | signed a >= b | 98 / 40 |
| 64 | `i.lt` | b | vv | both | signed a < b | 204 / 52 |
| 65 | `i.le` | b | vv | both | signed a <= b | 149 / 39 |
| 66 | `i.to_f` | f | v | both | signed to real | 708 / 67 |
| 67 | `u.to_f` | f | v | both | unsigned to real | 182 / 27 |
| 68 | `f.to_i` | i | v | both | real to signed, towards zero; out of range or NaN gives 0x80000000 (on every platform, open point 1) | 518 / 51 |
| 69 | `q.to_f` | f | v | both | signed 64-bit to real | 826 / 123 |
| 70 | `q.low` | i | v | both | the low 32 bits | 137 / 27 |
| 71 | `q.sub` | q | vv | both | a - b, wraps | 36 / 18 |
| 72 | `q.eq` | b | vv | both | a == b | 1187 / 180 |
| 73 | `q.ne` | b | vv | both | a != b | 88 / 35 |
| 74 | `a.space` | q | v | both | the object's space | 28 / 12 |
| 75 | `a.index` | i | v | both | low 16 bits of its index | 28 / 12 |
| 76 | `a.index_high` | i | v | both | high 16 bits of its index | 10 / 3 |
| 77 | `a.generation` | i | v | both | low 16 bits of its generation | 10 / 3 |
| 78 | `a.name` | q | v | both | its name | 11 / 4 |
| 79 | `a.join` | a | vvvv | both | an object from space, index, generation, name: the parts of an object the script already holds | 68 / 19 |
| 80 | `a.named` | a | v | both | the object with name a and no place, as const.a | 5508 / 219 |
| 81 | `s.first` | i | v | both | the first byte | 28 / 8 |
| 82 | `s.join` | s | vv | both | a then b, cut at 63 bytes | 932 / 101 |
| 83 | `s.compare` | i | vv | both | the game's exact compare: 0 when equal | 55 / 20 |
| 84 | `s.compare_nocase` | i | vv | both | the same with A-Z folded | 0 / 0 |
| 85 | `s.length` | i | v | both | its length as the game counts it | 32 / 14 |
| 86 | `s.part` | s | vvv | both | the part from b, c long, by the game's characters | 30 / 5 |
| 87 | `s.upper` | s | v | both | a-z to upper case | 8 / 4 |
| 88 | `vec2` | 2 | vv | both | two reals | 137 / 26 |
| 89 | `vec3` | 3 | vvv | both | three | 682 / 157 |
| 90 | `vec4` | 4 | vvvv | both | four | 120 / 44 |
| 91 | `asset` | e | vvvv | both | an asset element from its four ids | 11 / 3 |
| 92 | `lane` | ? | vp | both | one real of a value of several, or with 5 to 8 a symbol of an asset element | 1308 / 116 |
| 93 | `ask` | k | E | value | opens a question to a game expression; all its inputs start empty | 15274 / 459 |
| 94 | `in` |  | knpv | value | an input from a value; p = the part it fills, 255 = the whole | 14878 / 389 |
| 95 | `in.bytes` |  | knpb | value | an input from fixed bytes | 23790 / 387 |
| 96 | `in.text` |  | knt | value | an input that points to a text of the program | 0 / 0 |
| 97 | `ask.run` |  | k | value | asks the game: exactly once per question, after its inputs, before its outputs | 15274 / 459 |
| 98 | `out` | ? | kn | value | an output of it | 17761 / 459 |
| 99 | `ret` |  | v | value | the block's value; always the last instruction, never anywhere else | 15549 / 476 |
| 100 | `trace.arg` |  | v | both | one more argument of the next `trace` | 85 / 11 |
| 101 | `trace` |  | Bt | both | writes to the game's log with level B; arguments are used up | 24 / 14 |
| 102 | `value` | ? | C | step | runs value block C now and gives its value; nothing is kept between two uses | 15103 / 468 |
| 103 | `curve` | f | U | step | curve U at the thread's place in its clip | 371 / 45 |
| 104 | `delay` |  |  | step | leaves with -1 when the thread is still in its delayed start | 14525 / 435 |
| 105 | `new` |  | T | step | an empty node of game step T; one per step | 17482 / 552 |
| 106 | `set` |  | npv | step | an input of the node from a value | 22936 / 529 |
| 107 | `set.bytes` |  | npb | step | an input from fixed bytes | 95856 / 548 |
| 108 | `set.text` |  | nt | step | an input that points to a text of the program | 5059 / 245 |
| 109 | `set.text_value` |  | nv | step | an input that points to a 64-byte buffer of this instruction, filled from the value | 64 / 13 |
| 110 | `run` |  |  | step | runs the game's step and leaves with its answer | 16250 / 551 |
| 111 | `run.clip` |  |  | step | the same in a clip: -1 leaves; any other answer that is not 0 is kept for the thread that waits, and the step goes on | 1232 / 67 |
| 112 | `store` |  | Vpv | step | a variable (or its part) from a value | 4215 / 317 |
| 113 | `store.bytes` |  | Vpb | step | a variable from fixed bytes | 5098 / 306 |
| 114 | `store.param` |  | FApv | step | a parameter of the running function | 347 / 63 |
| 115 | `store.name` |  | Vv | step | an object variable: its name = v, bytes 8 to 13 all ones, the rest stays | 42 / 11 |
| 116 | `flag.by_name` |  | vB | step | the flag variable whose name is v = B; no such flag: nothing | 4 / 1 |
| 117 | `watch` |  | Wb | step | starts watch W when its counter is below its limit and the variable differs from b | 20 / 6 |
| 118 | `leave` |  | P | step | leaves by exit P (0 = the first) | 41451 / 565 |
| 119 | `leave.past` |  | P | step | leaves by P when the clip's end has passed | 1312 / 180 |
| 120 | `leave.ending` |  | P | step | leaves by P when the thread has an end | 1095 / 244 |
| 121 | `pick` |  | vPP | step | leaves by the first exit when v is not 0, else by the second | 4906 / 389 |
| 122 | `hold_until` |  | vP | step | leaves by P when v is not 0, else waits (-1) | 374 / 125 |
| 123 | `wait.event` |  |  | step | the first time: forgets old events; then waits until its event has come and takes one | 56 / 18 |
| 124 | `case` |  | hP | step | one more case of the next `switch` | 1487 / 114 |
| 125 | `switch` |  | vPP | step | the case that equals v, first one first; v all ones: the second exit; none: the first exit | 299 / 114 |
| 126 | `random` |  | i | step | leaves by exit (thread start time % i) | 11 / 6 |
| 127 | `toggle` |  |  | step | leaves by 0 and 1 in turn, 0 first | 8 / 6 |
| 128 | `limit` |  | i | step | leaves by 0 the first i times, then by 1 | 7 / 2 |
| 129 | `shuffle` |  | iB | step | leaves by each of i exits in shuffled order; B = 1 shuffles anew after a round, 0 = then no more | 38 / 11 |
| 130 | `join` |  | i | step | waits for i threads: the last one leaves by 0, the others by 1 | 56 / 12 |
| 131 | `fork` |  | P | step | a new thread, holding what this one holds, goes on at exit P | 621 / 93 |
| 132 | `while` |  |  | step | loops for ever: a child runs exit 0 again and again; `leave.past` before it ends it | 225 / 90 |
| 133 | `while.if` |  | v | step | the same while v is not 0; then leaves by 1 | 315 / 145 |
| 134 | `for` |  | v | step | starts a child on exit 0 for each round below v, waits for all, then leaves by 1 | 101 / 36 |
| 135 | `repeat.begin` |  |  | step | waits while rounds of this repeat still run | 24 / 18 |
| 136 | `repeat` |  | v | step | a round on exit 0, v rounds in all, then leaves by 1 | 8 / 6 |
| 137 | `repeat.ever` |  |  | step | a round on exit 0, without an end | 16 / 12 |
| 138 | `spawn` |  | ShB | step | one more thread of the next `spawn.run`: starts at step S; h not 0: left out while fast-forwarding; B 1: a clip, which works out its times itself (start and end -1), 0: starts now (start = the graph's time, end 0) | 1204 / 66 |
| 139 | `spawn.run` |  |  | step | starts them at one time as a timeline, waits for all, leaves with the first answer that is not 0 | 762 / 66 |
| 140 | `send` |  | vvvh | step | an event to this script: name, object, component, userdata | 678 / 167 |
| 141 | `send.one` |  | Lvvvh | step | the same when only listener L can hear it | 16 / 9 |
| 142 | `call` |  | F | step | opens a call of function F of this script; the arguments follow, worked out only when the call starts | 3468 / 263 |
| 143 | `arg` |  | Apv | step | parameter A (part p) of the called function | 3324 / 142 |
| 144 | `call.run` |  |  | step | runs the call; waits until its threads have ended | 3468 / 263 |
| 145 | `result` | ? | FAp | step | a parameter of the called function after the call | 40 / 7 |
| 146 | `xcall` |  | hvvBB | step | opens a call of function h of the script with name v on object v; first B: waits for it; second B: the call's own flag (reserve's last argument). No such function: leaves by 0 | 1312 / 180 |
| 147 | `xarg` |  | hv | step | an argument, by its name hash | 1409 / 144 |
| 148 | `xcall.run` |  |  | step | makes the call; when it waits: goes on when the other script is done | 1312 / 180 |
| 149 | `xresult` |  | hV | step | a parameter of the called function into variable V after the call | 42 / 11 |
| 150 | `missing` |  |  | step | the original never asks the game for this step's function, so nothing can run it: the host ends the script with a line in the log | 30 / 30 |
<!-- end of ops -->

Reals: 32-bit, each operation rounded by itself; no multiply and add in one, no wider numbers in between. The host is built
without fast math and doesn't touch the processor's setting for reals. A real out of range to a whole number (`f.to_i`, and
inside `f.round`, `f.sin`, `f.atan`) goes as that platform's original does it: 0x80000000 on the PC.

## The host's part

Not in the file, because the host works it out: the layout of the variables, of a function's parameters and of a thread's
data; the buffer a step keeps for itself; the save form (from variables, saved counters, steps with a memory, functions);
which steps are calls, loops or waits; the game's step and expression functions and where their inputs lie (asked from the
game by name); the table of functions the game calls; an object's unused fields.

## Examples

[client_script_examples.txt](client_script_examples.txt): five small programs, each a name, a tab and its bytes in hex. Their step
and expression types are made up: they need a step list that has them. `client_program_tests` keeps them true.

- `empty`: no step at all.
- `count`: starts by itself, adds 1 to a saved number, and leaves by an exit nothing hangs on.
- `events`: a listener for one object's event; its step sends another event, which a waiting step takes.
- `function`: a function with a real as its parameter, called from inside, its result kept.
- `game`: a value block that asks a game expression, and a clip that fills a game step from a curve and that value.

## Rules for the checker

A file that breaks one is refused as a whole, before the game sees any of it. The number stands in the refusal.

Form
1. Magic and version are known; every section is complete; nothing stands after the last.
2. Every count is within its limit (below) and is checked before memory is taken for it. At most 8 `trace.arg` for one `trace`. A code's
   values, each rounded up to 8 bytes, and 768 bytes for each `ask` take at most 64 KB together.
3. Every flag is 0 or 1; every enumeration is a known number; every index is inside its list.
4. Step numbers strictly ascend; exits strictly ascend. No type hash, text, variable (name and kind), function name or parameter name twice.
5. A start value is empty or has its kind's size (an object: 8, its name); a string's holds a zero byte. No text, name of a name list or log name holds a zero byte.

Code
6. An operand value is made earlier in the same code and has the type the instruction needs. `select`: both the same type.
   As the game's own scripts have it, some may differ: an `f` operand of arithmetic also takes an `i` (its bits) or the first real of
   a `2`, `3`, `4`; an input of type `2` or `3` takes a wider one and copies only its own size; a `q` input takes an `i`, filled up with zeros.
   Never the other way: an input, a store or an argument of one real takes no value of several.
   A value made between `leave.past`, `call` or `xcall` and its `call.run` or `xcall.run` isn't used after that run, constants aside.
7. An instruction stands only in the code its column allows. A value block ends with its only `ret`.
8. The last instruction of a step leaves (`leave`, `pick`, `hold_until`, `wait.event`, `switch`, `random`, `toggle`, `limit`, `shuffle`, `join`, `while`, `while.if`, `for`, `repeat`, `repeat.ever`, `spawn.run`, `run`, `missing`), and none of these stands before it.
9. At most one `new` in a step, before every `set`; at most one `run` or `run.clip`, after them. `run.clip` and `curve` stand only in a clip's step. A step with `missing` has no `new`.
10. `ask`, then its `in`s, one `ask.run`, then its `out`s.
11. `case` stands only before a `switch`, `spawn` only before a `spawn.run`, `arg` only between `call` and `call.run`, `xarg` between `xcall` and `xcall.run`, `result` and `xresult` after them.
    A `spawn.run` has 1 to 64 `spawn`s. At most one of these stands in a step, because they share the thread's buffer and its child: `run`, `run.clip`, `call`, `xcall`,
    `wait.event`, `while`, `while.if`, `for`, `repeat.begin` with its `repeat` or `repeat.ever`, `spawn.run`.
12. A part exists in the thing it is a part of and has the value's type.
13. `store.bytes` and `watch` hold exactly the variable's size. A string's bytes hold a zero. Fixed bytes of an object, here and in `set.bytes`
    and `in.bytes`, are 14 of 0xFF, two of any value, then the name; and the only part of an object is 4, its name: so no numbers become an object's place.
14. All parts of one `a.join` come, through `select`s with the same conditions in the same order, from the same object value (`a.space`,
    `a.index` with `a.index_high`, `a.generation`, `a.name`). Where one branch is constant, all of them are: space -1, index -1, generation 0xFFFF; the name is free. So no script makes up an object's place.
15. `random`: the number is at least 1; `shuffle`: 0 to 1024; `join`: 1 to 65535.

Calls into the game
16. Every step and expression type is in the step list, is allowed there, and exists on this platform. What isn't in the list is refused.
17. Every input and output named exists in the list and is used in its direction with its type; fixed bytes have exactly its size, a part lies inside it. An expression type's inputs are the list's: the same names in the same order, the same types and widths.
    A type may stand twice in the step list's rows. A text's fixed bytes may be shorter than its place (it is filled up with zeros), a sound's name is 4 or 8 bytes.
    Compared with the full list, without looking at the platform. An input this platform doesn't have isn't bound; setting it is refused there only if the list says it must be set.
18. An input that is a pointer to a text is only ever set by `in.text`, `set.text`, `set.text_value`, and those set nothing else.
19. The limits the step list gives for an input hold; an input the list wants set is set. For a value that is worked
    out, the checker gives the host a guard: when it fails, the step or question isn't run (the step leaves by 0, the outputs are zeros), with one line in the log.
20. `trace`: level 0 to 8. Its text has only `%s %x %i %d %u %f %llx %%` and `0x%..`, as many as arguments and in their order, `%s` with a text, `%llx` with a `q`, `%f` with an `f`, the others with an `i` or a `b`; no width, no `*`, no `%n`.
21. The userdata of `send` and `send.one` is all ones or 0.

Flow
22. A step that uses a parameter, itself or in a value block it runs, is reached only from functions whose parameters up to that one have the same kinds, and never from an entry, a listener or a watch. Followed are exits and `spawn`. A step nothing leads to is free of this rule.
23. `result` names the called function.
24. A value block never runs another (`value` stands only in steps), so no code calls itself.
25. A listener's `direct` is 1 exactly when a `send.one` names it. A test's constant, variable or block has the type of what it is compared with (object, or its name as a constant; component q; gate b); such a block uses no parameter. A wait's step has a `wait.event`, and each `wait.event` has exactly one wait. A watched variable is a flag or a whole number.
26. A clip's start and end are not negative and don't run backwards, all its times are at most 10^15; at most one clip per step. Curve keys come in sixes, at least one six, are finite, as are its fps, start and end, and the keys' times don't fall.
27. The script's memory, as the host will take it, is within the limit; so is the sum of the map.

28. The parameters of one function, laid out one after the other with their alignment from 0, end at 768 or before: that is
    the game's place for a call from another script, and the game never compares.
29. The most a saved script can take is at most 786432 bytes: the game's buffer is fixed and compared only after the script has
    written it. Counted, rounded up: 1024, 24 per saved counter and per function, each variable's size + 12, what steps keep (shuffle
    4 x count + 8, limit, toggle and wait 8, each + 12), threads x (208 + the largest function's parameters, each size + 16), thread
    data x (48 + 12 per step that joins, loops or repeats).
30. `const.b` is 0 or 1.
31. A function and parameter that the game's own scripts call has a kind from `data/client_calls.tsv` (made from the 567). Its columns, parted by
    tabs, `#` begins a remark: `function` and `parameter` (name hashes, 0x and 16 digits), `kind` (0 to 11 as above, the kind the caller holds),
    `use` (`arg` or `result`: a call; `offer`: a function one of the 567 has), `scripts` (how many call or have it so), `target` (the called
    script's hash, or `?`). Ascending by the first four, each once. A map's own function has the kind the game's callers hold; what a map passes to
    another script or takes from it has the kind the game's function offers. An int may stand for a real. A name that isn't in the table is free.

## What the host sees to at run time

- **Budget.** Per script and game time, over all entries; only a new game time fills it. An event also costs its matching waits times the threads. When it is spent the script is *ended*:
  instructions still inside return at once; every thread is freed as in stop, so counters of waiting scripts go down; its reserved
  calls are given back; one line in the log. After that update, run, events and loading do nothing; a call from outside answers "refused" and
  clears the caller's mark; variables can still be read and written; save writes the state without threads; stop and shutdown work
  normally. Only a new graph starts it again. Shutting down threads makes at most 16 passes, then they are freed.
- **Nesting.** At most 128 threads run inside each other, counted over all scripts together. The values of a code lie in memory taken at the start, not on the stack.
- **Own calls.** The parameters lie in the host's own memory, sized for the largest function and counted in rule 27, never in the step
  buffer. When a call opens, the host sets every parameter to its kind's start value (object: none; text: empty). What it does keep in the step buffer is
  compared with the graph's buffer size when the graph is made; too small: the script doesn't start. As long as a thread of an earlier call still
  holds the parameters, the next call gets others. A thread that outlives the step that started it no longer counts in that step's buffer.
  The parameters of a call from another script lie in the game's memory, which the game reuses once the call has ended, without ending
  timelines that still run. From then on these work on a copy: they read the call's last values, and what they write reaches nobody.
  *Known difference:* the original goes on reading and writing in the game's memory, and so in the next call's parameters.
  *Known difference:* the original leaves in an argument the call doesn't name whatever lay there. 14 of the 567 read such an argument before
  they write it, and as a program they get the start value instead: `UpdateHolsteringTarget` in 6dae619456bb4f17, 6dae7e9a52be5f0e,
  9ef94a60d3d89693, a9db8988989bb09e, a9db89899292a98f, a9db89989395ac84, cff4557b7d2ce426 and cff74a696f2ded20; `limb_stun` in a005fd93848aa436
  and a005ff9a889cb521; `AlphaElement` in 2ac65d95e5e70f7f and e887de931a91a78c; `TransitionToPage` in 18000621255c6ea5; `set_all_labels` in d56c95e9f5c64131.
- **Calls to other scripts.** Arguments and results go through a cleared 64-byte buffer. Between two maps' scripts the called one compares the
  kind the caller holds with its own at every argument and result. Another kind: this argument isn't passed, this result isn't taken, one line
  in the log per script. For the game's scripts rule 31 has compared them. An object parameter nobody passed is "no object" when the call begins.
- **Work inside the game.** Steps that create or search have a count per frame and per script in the step list. Above it, the answer of rule 19's guard.
- **Guards** (rule 19) are looked at when the step or question runs, on the filled input. A text worked out at run time that is longer than its
  target holds is never cut: it ends the script, with one line in the log, unless the original's own function says what happens then.
- **Saved games.** Loading compares counts and places with the program's own. Unknown step number, no thread data, a call whose
  function isn't its step's, or a parameter step without parameter memory: that thread isn't restored. A child number outside the threads
  becomes -1. If a count is above the program's limit, loading stops and the graph starts new.
- **Texts and flags that come in** (from the game, as parameter or result, from a saved game, set from outside): copied with an end at byte 63 at the latest; a flag becomes 0 or 1.
- **The log.** Names from the file reach it only as an argument of `%s`; the host builds a `trace` line itself. All scripts together write 200 lines per second at most.

## Keeping the exporter whole

The exporter reads the generator's C++ line by line and refuses a line it has no rule for. `client_program_tests` also turns red
when the generator can write a line that no script of the test has, or when the host's own part of the text changes. Then either a rule goes
into `client_program.cpp` (and the change into `loader/script-host`), or a row with the reason into `tests/data/client_lines_kept.tsv`.
A question type that no step asks isn't written to the file.

## Limits

At least eight times what any of the game's own 567 scripts needs.

| Name | Limit | Most in the 567 |
|---|---|---|
| threads | 4096 | 451 |
| thread data | 2048 | 198 |
| step types; expression types; inputs of one | 512; 512; 640 | 41; 37; 77 |
| texts; bytes of a text | 4096; 1023 | 214; 102 |
| name lists; names | 128; 4096 | 10; 291 |
| variables | 4096 | 268 |
| functions; parameters of one | 1024; 160 | 112; 17 |
| running calls of a function | 256 | 32 |
| curves; numbers of one | 1024; 2048 | 64; 240 |
| value blocks; instructions of one | 4096; 4096 | 379; 424 |
| steps; instructions of one | 16384; 1024 | 2048; 74 |
| exits | 65535 | 4050 |
| clips | 4096 | 222 |
| entries | 512 | 46 |
| listeners; threads of one | 1024; 256 | 110; 30 |
| waits; watches | 256; 64 | 13; 4 |
| saved counters | 2048 | 148 |
| file | 2 MB | 212 KB |
| memory of a script; of a map | 4 MB; 32 MB | not measured yet |

## Open points

1. Quest: the original Quest libraries may round reals differently (joined multiply and add, conversion out of range). The
   app's own Android build of a script doesn't forbid the compiler to join them either (no `-ffp-contract=off`), so `f.lerp` may already differ there. If they
   do, that becomes a switch in the host for that platform, never in the file.
2. A step type may be missing on the Quest: the step list says so, the export names the script and step, and the checker
   refuses on that platform only.
3. What the scripts of a map may do to each other (`xcall` to any script by name) is as in the original; no rule yet.
