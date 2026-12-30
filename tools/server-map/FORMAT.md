# Echo server map, format version 1

One file per map that tells a game server what it needs to run that map: the network ids, the replicated variables, the places it must watch, and the server half of the map's scripts, the game's own ones too. Nothing has to come from a copy of the game. Everything a player only sees stays in the map itself.

Status: in use. This crate reads and checks it, `echo-script` plays the scripts (section 10), and Echo-RS hosts such maps, from a host's folder (`--maps`) or from the list the players' games use (`CDN.md`). So far only test clients have played them, not the real game. Where Echo-RS leaves something out, the text says so beside the rule.

MUST, MUST NOT and SHOULD have their usual meaning. "Reader" is a server or a checker, "writer" is the program that makes the file.

Contents: 1 Encoding. 2 Limits. 3 Versions. 4 Map identity. 5 Network ids. 6 Variables. 7 Events. 8 Balance. 9 Places, collision, objects. 10 Modes and scripts. 11 Who decides what. 12 Finding the file, other versions. 13 Refusals. 14 Performance and trials. 15 Stock maps, field by field. 16 What makers can build. 17 What comes from game files. 18 Not known yet. 19 Decisions.

## 1. Encoding

One UTF-8 JSON document (RFC 8259), named `<level name>.server.json`. The two big parts, collision and programs, are compressed blobs inside it as base64 text.

| Choice | For | Against |
|---|---|---|
| **One JSON file, blobs as zstd + base64 (chosen)** | Opens in any text editor, can be compared line by line, one file to copy. Echo-RS already uses `serde_json`, `zstd` and `sha2`; base64 is about 20 lines | base64 costs a third more. |
| Zip with JSON and binary parts | Smaller, familiar | Needs a zip reader, which Echo-RS doesn't have, plus rules for member names and lying sizes |
| Own binary file | Smallest, fastest | Nobody can read or fix it by hand, and every new field needs new code on both sides |
| Inside the `.kfclvl` | One file for everybody | The server would download a whole map for a small part of it; PC and Quest have separate files; stock maps have none |

Rules for the JSON:

- No byte order mark, no comments. Unknown fields: section 3.
- A key MUST NOT appear twice in one object. **Every reader, servers too, MUST refuse that.** (`serde_json` keeps the last one by default, so the reader needs a small visitor of its own. Otherwise a file could mean one thing to the checker and another to the server.)
- **Numbers** are read exactly. With `serde_json` that takes `float_roundtrip`. Echo-RS leaves it off, because it would change how the whole server reads numbers: the last bit of a 64-bit number can then be off, which is gone in the 32-bit float that goes out. A number without a fraction counts as whole (`45.0` is 45).
- **Hashes** (names, symbols, variable keys, raw values) are strings of 16 lowercase hex digits, highest digit first: `"576ed3f8428ebc4b"`. They are never JSON numbers, since many JSON readers lose the last digits of a 64-bit number. On the wire they are little-endian, as in the game.
- **Handles** are strings of 4 lowercase hex digits: `"a02d"`.
- **Places** are metres, y up, in the level's own space. Rotations are quaternions `[x, y, z, w]`. The game stores 32-bit floats: a writer converts the float to 64 bit and prints the shortest text that reads back to the same 64-bit value. The reader then gets the exact 32-bit value back.
- **Times** are whole milliseconds, in fields ending in `_ms`.
- **Names** made up by the file (`id`) match `[a-z][a-z0-9_]*`, at most 63 characters, and are unique within their list. `events.send` and `events.lists` count as one list. Reserved: `global` as a target, `disc` as a loose object, `any` as a zone, goal or breakable.
- **Name hash**: the game's CSymbol64. In Echo-RS it is `wire::symbol::symbol`. For other readers: a table `T` of 256 numbers, where `T[i]` is the exclusive or of `0x2B5926535897936A << b` (64 bits, the rest falls off) over every bit `b` that is set in `i`. Start with `h` = all 64 bits set. For each byte `c`, with A to Z as a to z: `h = T[h >> 56] ^ c ^ (h << 8)`. Test value: `mpl_arena_a` gives `576ed3f8428ebc4b`.

**Blobs** (`collision`, each program): `packing` is `zstd+base64`: base64 with padding (RFC 4648, no line breaks) of one zstd frame without a dictionary and with a window of at most 8 MiB. `size` is the unpacked size. The reader checks `size` against its limit, unpacks into at most `size` bytes, and then compares `sha256`, the sum of the unpacked bytes.

Top level:

| Field | Needed | Holds |
|---|---|---|
| `format` | yes | `"echo-server-map"` |
| `version` | yes | `1` |
| `requires` | yes | Capabilities a server must have to host this map (section 3) |
| `uses` | no | Capabilities the map uses when present, and can do without |
| `note` | no | Free text |
| `map`, `ids`, `vars`, `modes` | yes | Sections 4, 5, 6, 10 |
| `events`, `balance`, `places`, `collision`, `objects`, `motions`, `scripts` | no | Sections 7 to 10 |

The shape is in `schema/echo-server-map.schema.json`. This document adds what a schema can't say. If the two disagree, this document wins and the schema has a bug.

## 2. Limits

Files come from strangers. A reader checks a size before it allocates memory for it, does count arithmetic with overflow checks, and never uses a name from the file as a path.

| Thing | Most |
|---|---|
| Whole file | 16 MiB, checked before reading it into memory |
| JSON without `collision.data` and `scripts.programs[].data` | 4 MiB, checked after `format`, `version` and `requires` |
| Commas and opening brackets outside of texts, without the same two | 250,000, counted together with the nesting (`too_big`) |
| Nesting of the JSON | 48 levels, counted before parsing |
| Text (`title`, `author`, `note`) / `map.version` | 1,000 characters; control characters are removed before logging / 32 characters |
| Levels / id entries per level / handles in all / targets | 16 / 2,048 / 4,096 / 1,024 |
| Variables per stream / streams | 1,024 / 8 |
| Events / lists / client rules / reflexes | 512 / 64 / 256 / 1,024 |
| Zones / positions of a zone / goals / breakables / track points / stations | 1,024 / 32 / 64 / 1,024 / 1,024 / 512 |
| Places for the disc | 256 |
| Loose objects / points per hull | 256 / 64 |
| Motions / of one object | 1,024 / 64 |
| Objects moved in a frame when all motions run: for each motion its own object and all that hangs on it | 131,072 |
| Zones that notice discs, times the discs and other loose objects zones see | 50,000 |
| Collision, unpacked / zstd window / bodies / triangles | 8 MiB / 8 MiB / 256 / 600,000 |
| Bodies that belong to an object (`collision.objects`) / triangles of one of them / of all of them | 64 / 4,096 / 65,536 |
| Standing in a match at once, with the copies of created objects: bodies of objects / their triangles | 1,024 / 65,536 |
| Objects that hang on players and the disc, at any depth, all together | 1,024 |
| Collision grid, 2 m cells: cells per triangle / entries in all / triangles in one cell | 4,096 / 1,500,000 / 8,192 |
| Programs / scripts running / one program unpacked / all unpacked | 512 / 1,024 / 1 MiB / 8 MiB |
| Scripts named in `missing` | 512 |
| One program: commas and opening brackets / nesting | 250,000 / 16 |
| One program: steps / values / variables / starts / functions / inputs of a function | 16,384 / 32,768 / 4,096 / 1,024 / 1,024 / 12 |
| Inputs of one engine step | 64 |
| One program: threads / values one behind the other / loops and calls inside each other | 1,024 / 64 / 64 |
| Memory while running: one script / all of a map | 4 MiB / 32 MiB |
| Memory a loaded file keeps, counted as below | 64 MiB |

**What a loaded file keeps** in memory: 6 bytes for each byte of JSON (without `collision.data` and `scripts.programs[].data`), 5 for each byte of an unpacked program, 256 for each variable and game type, and its walls as they are: 36 bytes a triangle, 4 a grid entry, 6 a grid cell with triangles in it, 4 a column of cells in the box around the walls. A reader whose grid takes more counts what it takes. A server also needs a limit for all its files together, because a stranger's folder may hold many: Echo-RS allows 1 GiB for the host's folder, counted as if every file were loaded, and refuses the files after that with `too_big`. It has a map in memory only while a session is on it. The largest stock values are 640,331 entries, 6,571 triangles in a cell and 630 cells for a triangle, so stock maps fit with room.

The script limits are set by whole stock maps, of which the lobby with the players' level has the most scripts. One stock step has 59 inputs.

Without the row on commas, 4 MiB of `{"":0},` fill several hundred MB in `serde_json`. This crate moves `balance` out of the parsed file; a server SHOULD do the same, since a copy doubles that part.

Numbers MUST be finite. Coordinates lie within ±10,000 m, collision reaches ±327.67 m, and disc spawns and loose objects ±250 m, because the game's object message can't carry more (section 9.3).

**What these limits don't protect against:** a map may send stock events at the wrong time, "return to lobby" for example. It can spoil its own match, not the server. A host should trust the maker of a map, as with any game add-on.

What happens at run time when a script is too busy: section 10.6.

## 3. Versions

**`version`** changes only when an old reader would misread the file. A reader refuses any other number.

**Capabilities** let a server adopt the format in steps. Each is a section name and that section's version:

| Capability | The server can | Step |
|---|---|---|
| `ids/1` | Answer with the id lists, and know the disc by the id in `ids.disc` | A |
| `vars/1` | Send the variables with their start values | A |
| `events/1` | Relay, answer and reflex | A |
| `balance/1` | Lay the file's settings over its own | A |
| `places/1` | Use goals, disc spawns, zones, capture shapes, track, breakables and stations from the file | B |
| `collision/1` | Use the file's collision, with bodies that belong to objects | B |
| `scripts/1` | Run the programs, with the steps it has (section 10) | C |
| `objects/1` | Run the file's loose objects | C |
| `motions/1` | Move objects along straight ways, with their walls and zones | with B and C |
| `match/1` | Follow a match that the map's scripts run, and lock objects by the map's own conditions (10.9) | with C |

Echo-RS has all of these but `events/1`. A file that `requires` it is refused; in `uses` its reflexes work with the built-in combat rules of a custom map, and the rest of the section does nothing (section 7).

- `requires` lists what the map can't be played without. If the server lacks one, it MUST NOT host the map from this file, and says which one is missing.
- `uses` lists the rest. If the server lacks one, it warns and goes on without that section. A section listed there with a version the reader doesn't know isn't looked at at all, and references into it aren't checked. `ids` and `vars` can't be left out: listed in `uses`, they count as `requires`.
- A section in the file but in neither list counts as `uses`. A listed capability whose section is missing is an error (`bad_ref`).
- **Unknown fields**: ignore and warn once per file, naming the field. So a writer may add a field that is safe to ignore without a new version. If ignoring it would change how the map plays, the writer MUST raise that section's capability (`places/2`) and put it in `requires`.
- **Unknown values** in a known field that takes fixed words are errors. One exception: an unknown `flow` with a known `instead` is a warning, and `instead` runs.
- **Steps** of scripts have no version number. Their names are checked one by one at load (section 10.5).

| | Old file | New file |
|---|---|---|
| **Old server** | Fine | Optional news: warning. Needed news: refused, naming the capability or the step |
| **New server** | MUST keep reading `/1` of every section it supports | Fine |

## 4. Map identity (`map`)

| Field | Needed | Holds |
|---|---|---|
| `name` | yes | The level name a session asks for |
| `level` | yes | Its hash. MUST equal the name hash of `name` |
| `version` | yes | The maker's own version text |
| `title`, `author`, `made_with` | no | For people |
| `net_fingerprint` | yes | See below |
| `clients` | yes | One row per kind of client: `platform` (`pc` or `quest`), `level`, and `sublevels` (id of a level in `ids` to the hash this client uses for it) where a hash differs. `entries` (id of a level to a list like the one in `ids`, only `name` and `handles`) where this client's objects have other names |
| `check` | no | `symbol` and `module` of the event with which this map's clients report their version (section 12) |

**`clients[].level` is not free.** The `pc` row MUST equal `map.level`. The `quest` row MUST be the name hash of `<name>_lowspec`. Anything else is `wrong_hash`. So a file speaks only for its own map. An unknown id in `sublevels` is `bad_ref`; the map's own level, if named there, MUST have the row's `level` (`wrong_hash`).

**Network fingerprint.** SHA-256, in hex, over this ASCII text, each line ending with one `\n`:

```
echo-net 1
level <hash>                    for each level in ids.levels, in order
use <name>                      after its level line, if the level has "use"
id <name hash> <handle>         for each handle, in order
var <stream> <key> <type>       for each variable, in order; streams count from 0
client <platform>               for each client row that has "entries"
level <hash>                    for each of its lists, in the order of ids.levels; the hash this client uses
id <name hash> <handle>         for each handle of that list, in order
```

Starting places aren't in it.

It says whether two versions of a map speak the same network language, not whether they look the same. A reader MUST compute it and refuse the file if it differs. This finds damage and hand edits, not dishonesty: whoever changes the file can change the sum.

**PC and Quest.** The Quest game loads another level name: it adds `_lowspec` to the name the session asks for. A Quest client therefore asks for ids with a different level hash, for which the server has no list of its own. For each client the server:

1. waits for the **first id request whose level is in some `clients` row** (as `level` or in `sublevels`), and takes that row. A request that fits no row, such as one for the players' level, is answered from `ids.levels` but decides nothing.
2. writes that client's hashes at the front of its id answers and variable messages, and gives it the disc's id from its own hash (section 5).

If the players' level or a sublevel has another hash on Quest, the quest row MUST name it in `sublevels`.

**A client's own list.** A map's Quest version can keep the PC map's names and order. The game's own Quest levels don't: they have the same objects in the same places under other names. A level whose names differ has its Quest list in the row's `entries`, and the server answers that client from there. The rules:

- **An object has one number for everybody.** The list gives a Quest object the handle of the PC object it is. Everything else in the file (`targets`, variables, events) names objects by the PC list.
- An object that only this client has gets a handle no level uses. A handle of another level, or one given twice in the list, is `twice`. The id of a level that isn't in `ids.levels` is `bad_ref`.
- The Quest game's players' level (`r14_glb_global_mp_lowspec`) has 2 networked objects, not 27. A quest row names it in `sublevels` and lists the two: `4a137984af8ea0d1` with `0000`, `13983255ee1dbcbe` with `001a`.
- **For writers:** pair by equal names first. Pair the rest by what they are: the same components and scripts, then the same components, within 0.1 m of each other. Never by order alone.

Whether PC and Quest players can share a session at all is open (section 18).

## 5. Network ids (`ids`)

```json
"ids": {
 "levels": [
  {"id": "main", "name": "mpl_arena_a", "level": "576ed3f8428ebc4b", "entries": [
    {"name": "53ddc0e28407fa17", "handles": ["a01b"], "note": "disc effects"},
    {"name": "cf2ed75a700753d3", "handles": ["a01c"]}]},
  {"id": "players", "use": "r14_glb_global_mp", "level": "3f9915d3001dc28e"}],
 "targets": {"match": "main/20", "disc_fx": "main/0", "rules_panel": "main/19"},
 "disc": {"level": "main", "entry": 0}}
```

- `levels` has the map first (same hash as `map.level`), then every other level a client may ask ids for: sublevels that load at once or later, and the players' shared level. Fission's last stage is why: without an answer for its own level, clients wait forever. A level without networked objects is listed too, with empty `entries`. `level` is unique in the list (`twice`).
- `entries` are in the order of the level's network id table. `name` is the object's name after renaming, as the client looks it up. An object with several instances has one handle for each; the answer repeats its name.
- `use` names a level whose list the server has itself. Only `r14_glb_global_mp` is defined. Exactly one of `entries` and `use` is present.
- The answer on the wire is `level u64`, all names, all handles, exactly in this order.
- The lists of a file are used only in sessions that run on that file.

**Handles are part of the map.** A server MUST use the file's handles and MUST NOT renumber them. Some variable names contain the object's handle, so another number means another variable. (Echo-RS found this for barriers and stations: the name has the handle as four hex digits, 34 characters before its end.)

The game finds an object by the low 12 bits of its handle alone, so `a01b` and `001b` are the same number to it. These 12 bits MUST be unique over all levels of the file (`twice`) and MUST NOT be `fff`: `0fff` means everybody, `ffff` nobody. With `use` for the players' level, `0000` to `001a` are taken.

**Numbering, for writers:** objects that come from a stock map MUST keep the handle they have there. New objects take the next free numbers after the highest one in use (by the low 12 bits; the upper 4 are copied from it), wherever they stand in the list. A map with nothing from a stock map counts from `001b`. Echo-RS did the same for its christmas lobby: 38 extra objects on free handles. (Counting anew would shift the stock objects, and with them the variables that carry a handle in their name.)

**`targets`** gives names to entries for the rest of the file: `<level id>/<entry number from 0>`, plus `#<instance from 0>` for an entry with several handles. A list of such texts names several objects at once; events, breakables, stations, zones, solid objects and scripts need a single one. `global` is always defined and means `0fff`.

An object without a network id can carry a script too. Its target is `"actor/<16 hex>"`, the object's name hash, plus `/<level id>` if it isn't on the map's own level. Only `scripts.run`, `scripts.missing`, `zones`, `places.goals`, `objects.loose` and `collision.objects` may use this form (`bad_ref`).

**Names a built-in flow needs.** Echo-RS's own rules send to certain objects. On the game's own levels they know them by position or number, with a file by these names. One missing: `bad_ref`, naming it; `game_state` and `gear` may be missing, and nothing is sent to them then. All but `gear` MUST be a single object (`bad_ref`).

| `flow` | Targets | In the stock map |
|---|---|---|
| `arena`, `arena_private` | `match` (match script), `disc_fx` (disc light), `rules_panel` (private rules) | entries 20, 0, 19 |
| `combat_capture` | `match`, `game_state` (announcer and music), `capture` (the point), `gear` (list) | Dyson: last entry, `00af`, `00ae`, `00a5` to `00aa` |
| `combat_payload` | `match`, `game_state`, `payload`, `gear` (list) | Gauss: last entry, `015b`, track points + `001b`, `0159` and `015a` |
| `social` | none, but the 18 entries of the stock lobby MUST be there with their stock handles | |

A combat map needs no more than the match script, a table of shared variables and what decides the match: `places.capture` or `places.track`. Breakables, stations and reflexes are 0 to n of each. `ids.disc` of a combat map is a disc to play with, unless its `name` stands in `ids.others`: that is the pattern grenades are made from, which has no network number.

The `arena` flows also need `ids.disc`. They write fixed variables. If `vars` lacks one that the server's own list has for that flow, the server says so in the log and doesn't host the map. (Only a server that has these lists can check that and the 18 lobby entries.)

**`disc`** names the disc as the object message does: a level and its number among that level's moving objects (0 to 127). The disc and the loose objects MUST NOT share a level and number (`twice`). The message carries **the low 32 bits of the level's hash**, then the entry. The arena's disc in Echo-RS (`428ebc4b`) is exactly the low half of the arena's hash, and the lobby's object sets fit the same rule. So a custom arena's disc should have another id, and each kind of client its own. The server works the id out from the hash of the client's row. This follows from the numbers; it hasn't been seen with a custom map (section 18).

**`disc.name`** is the name hash of the disc's object, for scripts that ask about it. Missing: a server may take the target `disc` or `disc_fx`.

**Starting places.** Scripts ask where a door, a marker or their own object stands. A row in `entries` may say it:

| Field | Missing | Holds |
|---|---|---|
| `position` | not known; a server answers 0, 0, 0 and logs it once | Where the object is when its level loads, **in the world**, also if it hangs on another one |
| `rotation` | not turned | In the world too |
| `scale` | `[1, 1, 1]` | |
| `parent` | hangs on nothing | Name of the object it hangs on. MUST be in `entries` or `others`, and no object may hang on itself, directly or through others (`bad_ref`). At most 1,024 may hang on the disc, since they follow it in every frame |

An object with several handles has one place for all of them. **`others`** lists the objects without a network number that a script in the file stands on or names, and those that any listed object hangs on: `name`, `level` (id of a level in `ids`) and the fields above; at most 2048. A name in both `entries` and `others`, or twice in `others`, is `twice`. If the entries of two levels have the same name, the first counts, in the order of `levels`.

The file doesn't say which objects are switched off when the level loads: the writer doesn't know how the level stores that.

## 6. Replicated variables (`vars`)

`level` is the level id whose hash the messages carry. `streams` has one list for each row of the map level's `CR15NetVarCR` table, in that order, an empty list too: 0 to 8. A client waits without end for a list that never comes, and reads past its table when there are more. The arena has two (game, private rules screen), every other stock map one. Only the map's own level can have such rows; a sublevel's can't be written in this format, and a writer MUST tell the maker.

| Field | Holds |
|---|---|
| `key` | Hash of the variable's name. Unique over both streams |
| `type` | `int` and `real` (float) change the low 32 bits, `bool` the low 8, `hash` all 64, `raw` is never changed by scripts |
| `raw` or `start` | Exactly one. `raw`: the exact 64 bits, needed where the game put something in the upper half. `start`: the plain value, upper bits 0. A `raw` row needs `raw` |
| `writer` | `none`: stays as it is. `core`: the server's own game code writes it. `mode`: this map's scripts, reflexes or breakables write it |
| `part` | Only with `core`: the piece of the rules the variable belongs to, one of the words of `takes` (section 10.1): `clock`, `score`, `rounds`, `respawn`, `teams` |
| `versioned` | `true`: the upper 32 bits are a version, and a client ignores a lower one. The server keeps them and never sends a lower one. Stock lobby only, so far |
| `of` | For a variable that belongs to one object: `target`, a single object of `ids.targets`, and `var`, the hash of the variable's plain name. See below |
| `label` | For people |

**Variables of one object** (`instanced` in the game) have the level's hash and the object's handle in their name. So a Quest client, whose level has another hash, uses another key for the same variable. With `of` a server can work that key out. It is the name hash (section 1) of this text, all in lowercase hex with 16 digits each: `<level>|<handle>|<component>|<var>`. The component is the one that shares the variable: `6aea99eeb2bab6c4`, the name hash of `ncaScript`, which is the first script of every object. An object's further scripts are components with names of their own; for a variable of such a one `of` has that name's hash as `component`. So the disc of the lobby's court (`6daa00a6d33d44b7`, `002f`) shares `5ee32903db5a78ba` as `mp_arena_disc` (`38965d90a823f03f`), and its key is the recorded `a22d90ef70f6fa83`. Test value: `43e2da7914642604|00000000000000b8|6aea99eeb2bab6c4|165931392dc32f8b` gives `7503df8c72b9af22` (Dyson, first barrier). The level is the one the target's object stands in: an object of a sublevel takes the sublevel's hash, as the lobby's gear stations do (`mpl_lobby_b_combat`). The text was read in the game's program and fits the recorded keys of the lobby and the combat maps. That a Quest client uses its own level's hash here is inferred from the rule; no Quest recording has shown it. A server MUST work the other client's keys out once, when it loads the file, never while a match runs. A reader MUST refuse a row whose `key` fits neither (`wrong_hash`).

`start` by type: `int` a whole number of 32 bits with sign, `real` a number that fits a 32-bit float, `bool` true or false, `hash` 16 hex digits. Else `bad_value`.

**No client ever writes one.** The game sends these only from server to client; players act through events. The type isn't on the wire, so it is given here.

A new player gets every row at its current value, whoever writes it, then changes. A full set that is sent again has the current values too, never the start values. When unchanged rows are sent again is the server's business.

**One writer in every mode.** One file can have several modes, and who writes a row may differ between them:

- A `mode` row belongs to the scripts, reflexes and breakables in every mode. Except where a built-in flow writes it itself, as the payload's direction: from the flow's first value on the row is the flow's in that match. Scripts read its value, and what they write there does nothing.
- A `core` row belongs to the server's rules. In a mode where `takes` lists the row's `part`, or where `flow` is `scripts`, it belongs to the scripts instead, and the server's rules MUST NOT write it. A `core` row without `part` never changes hands with `takes`, only with `flow: "scripts"`.
- A script that writes a row it doesn't have in a mode in which it runs: refused (`twice`) if the key is fixed in the script, naming mode, script and step. If the key is worked out while the script runs, the write does nothing and is logged once.

Reflexes and breakables MUST NOT share a key (`twice`). Several reflexes may share one. If a reflex or breakable writes the same key as a script and the key is fixed in the script, the file is refused (`twice`). Every shared variable a script writes MUST have a row, since a late joiner gets it from there; a write to another key does nothing and is logged once.

There is one start value per variable and map. Echo-RS starts private arena matches with 43 other values than public ones; the built-in flow `arena_private` sets those itself.

## 7. Events (`events`)

An event is `symbol`, `module`, a target handle and a `filter`. Echo-RS sends server events with both filters. Coming from a client, `13` means "everybody" and `5` means "the server".

- **`send`**: events the server sends as an answer, each with an `id`. (Scripts name their events themselves.)
- **`lists`**: several symbols with the same module, target and filter. Nothing uses them in version 1.
- **`client`**: what to do with an event from a client.
- **`reflexes`**: "when this happens, this variable gets this value".

**In Echo-RS** only `reflexes` count so far, and only with its built-in combat rules on a custom map. Rows in `client` do nothing there: every client event is treated as one without a row.

**Client events.** Without a matching row: filter 13 is passed on byte for byte to every other joined player, filter 5 is looked at by the server's own code, and **both are handed to the map's scripts that listen to this symbol**, as the original server's scripts heard them. A row changes it for a `symbol` and `module` (and `target`, if given). The first match counts.

| `then` | The server |
|---|---|
| `relay` | Passes it on, whatever its filter. Scripts hear it too |
| `answer` | Sends the events in `answer` to everybody, the sender too. `answer` holds ids from `events.send`, not from `lists` (`bad_ref`) |
| `mode` | Hands it to scripts only. Doesn't pass it on |

`per_second` limits a row per player (default 5, at most 20). Events without a row that a script listens to: 20 per player, symbol and second. **All events of one player together: 40 a second to the scripts.** More than that doesn't reach the scripts and is counted. Events of several players that wait SHOULD be handed out in turn, one of each player at a time, so that one player's many don't take all threads of a frame. So a player can't make a script work more than its maker planned for by much.

**Events no client is believed.** Only the server raises them: a client's game never sends them in the original, and they decide score, rounds, the match, respawns, teams and awards. These 141: `nevt_increment_score_blue`, `nevt_increment_score_red`, `nevt_game_score`, `nevt_enable_scoring`, `nevt_update_initial_blue_score`, `nevt_update_initial_red_score`, `nevt_cbt_win_blue`, `nevt_cbt_win_orange`, `force_possession_blue`, `force_possession_orange`, `capture_point_activated`, `evt_cbt_obj_complete`, `evt_cbt_objective_element_complete`, `evt_cbt_net_set_incomplete`, `nevt_to_all_payload_progress_marker_passed`, `nevt_to_all_payload_progress_marker_updated`, `nevt_all_major_checkpoint_1_reached`, `nevt_all_major_checkpoint_2_reached`, `ext_major_checkpoint_1_reached`, `ext_major_checkpoint_1_passed`, `ext_major_checkpoint_2_reached`, `checkpoint_1_reached_load_immediate`, `checkpoint_2_reached_load_immediate`, `end_checkpoint_on_start`, `section02_largedoor_countdown_start`, `section02_largedoor_countdown_stop`, `section02_largedoor_countdown_completed`, `nevt_match_ready`, `nevt_match_not_ready`, `nevt_unready_teams`, `nevt_match_over`, `nevt_match_midgame_restart_request`, `nevt_game_restart_request`, `nevt_game_restart_confirmed`, `nevt_game_over`, `nevt_game_restart`, `nevt_game_paused`, `nevt_cbt_game_win_blue`, `nevt_cbt_game_win_orange`, `nevt_cbt_round_win_blue`, `nevt_cbt_round_win_orange`, `nevt_new_round_started`, `nevt_round_start`, `nevt_round_over`, `nevt_round_reset`, `nevt_round_restart`, `nevt_force_start_round`, `nevt_force_start_end`, `nevt_force_end_round`, `nevt_overtime_started`, `nevt_update_round_time`, `nevt_to_all_round_time_expired`, `nevt_to_all_team_room_wait_enter`, `nevt_to_all_pre_launch_enter`, `nevt_open_team_doors`, `nevt_close_team_doors`, `evt_cbt_round_time_expired`, `evt_new_round_started`, `evt_round_start`, `evt_restart_disc`, `nevt_restart_goals`, `nevt_disable_local_disc`, `evt_global_freeze_clock`, `evt_global_unfreeze_clock`, `evt_global_freeze_overtime`, `evt_global_unfreeze_overtime`, `evt_global_reset_overtime`, `ResetMatchVariables`, `event_choose_round_over`, `event_set_blue_to_winner`, `event_set_oranage_to_winner`, `event_play_match_winner`, `event_play_round_winner`, `event_play_overtime_round`, `nevt_return_to_lobby`, `nevt_force_respawn`, `nevt_to_all_respawn`, `evt_cbt_player_respawn`, `evt_teleport_player`, `evt_on_teleport_finished`, `nevt_teleport_to_celebration`, `nevt_post_match_celebration_personal_stats`, `evt_mpl_start_postmatch_celebration`, `evt_mpl_restart_postmatch_celebration`, `dbg_celebration`, `dbg_display_all_awards`, `nevt_player_save`, `nevt_player_punched`, `nevt_rampage`, `nevt_disc_stolen`, `nevt_disc_hit_post`, `nevt_blue_intercepted`, `nevt_orange_intercepted`, `nevt_generic_intercepted`, `nevt_blue_cleared_disc`, `nevt_orange_cleared_disc`, `nevt_blue_gains_possession`, `nevt_orange_gains_possession`, `delegate_OnFlagBaseEnter`, `delegate_OnFlagBaseScore`, `delegate_OnEnter`, `delegate_OnExit`, `delegate_PlayerEntered`, `delegate_PlayerExited`, `delegate_OnPossessionChanged`, `delegate_OnLocked`, `delegate_OnUnlocked`, `delegate_OnClaimCountsChanged`, `delegate_OnFurthestDistanceChanged`, `delegate_OnReturnedToCheckpoint`, `delegate_OnReachedFinalDestination`, `delegate_OnDamaged`, `delegate_OnShieldsDestroyed`, `delegate_OnDeath`, `delegate_OnRespawn`, `ondamaged`, `onkilled`, `delegate_PlayerHit`, `delegate_NothingHit`, `delegate_ongamespaceenabled`, `delegate_OnNetTouchGrab`, `delegate_OnNetTouchRelease`, `delegate_OnNetTouchOwnershipTransfer`, `delegate_onnetvarchanged`, `delegate_onuisettingschanged`, `delegate_onlobbymemberjoined`, `delegate_onlobbymemberleft`, `delegate_onlobbymemberteamchanged`, `delegate_onlobbymemberspawned`, `delegate_onlobbymemberactorchanged`, `delegate_OnBlackboardFlagChanged`, `delegate_OnBlackboardIntegerChanged`, `delegate_OnBlackboardRealChanged`, `delegate_OnBlackboardSymbolChanged`, `delegate_OnBlackboardActorChanged`, `delegate_OnBlackboardStringChanged`, `delegate_OnItemAdded`, `delegate_OnItemRemoved`, `delegate_OnClear`, `delegate_BitFieldEnabled`, `delegate_BitFieldDisabled`. On a map with a payload the same holds for the events of its track points. An event that one of the map's own zones raises (`says`) isn't believed from a client either. From a client they reach no script and are passed on to nobody, whatever a row says; the server's log names each once per match.

**On the game's own levels** scripts hear from a client only what a real client sends there: launch tubes and launchers, the lobby's things, his own gear, and in private matches the buttons of the terminals and the podium. This is so too if a host has switched on a changed file for one of these levels: a maker's own events from clients aren't heard there. On any other map the scripts hear every event that isn't in the list above, so a maker's own names work. Only the buttons of private matches count in private matches alone there, too: `nevt_blue_team_ready`, `nevt_red_team_ready`, `nevt_blue_team_request_restart`, `nevt_red_team_request_restart`, `nevt_pause_game_blue`, `nevt_pause_game_orange`, `nevt_match_restart_request`, `nevt_return_to_lobby_request`, and `nevt_increment_` or `nevt_decrement_` with `round_time_minutes`, `round_time_seconds`, `initial_blue_score` or `initial_red_score`. A private match is one of the game's private gametypes (`echo_arena_private`, `echo_combat_private` and so on); a gametype with a name of its own isn't.

**A player asks, the server decides.** For something that counts, the maker's script on a player's game sends an event with a name of its own to the server, and his script on the server checks it (who sent it: `R15NetPeerExpression.senderuserid`; is he there, is it time, hasn't he had it already) before it raises one of the events above.

A client's event is a claim, never proof. A writer SHOULD warn a maker who builds scores on client events when a zone or goal can tell the same.

**Reflexes** cover most of what a stock level script does behind its "is this the server" question: a door event sets the door's variable, a payload reaching a point starts an effect. They work without scripts.

```json
{"on": {"symbol": "fbc0427ac211919e", "module": "6aea99eeb2bab6c4", "target": "gear_stand_3"},
 "key": "24f0bb7de3992aee", "raw": "000001dd00000000"}
```

This is the first row of Echo-RS's Dyson file: a gun is taken from its stand. Those files write symbol and module as wire bytes (`9e9111c27a42c0fb`), so a writer that copies them turns both round. Variable and value are already highest digit first.

`on` is an event (from a client, or sent by the server itself) with a single `target`, or `{"track_point": n}`: the payload first reached the track point with that `n`, which MUST exist (`bad_ref`). `key` gets `raw`, all 64 bits. Reflexes run in file order and never set off other reflexes. A built-in flow puts reflex keys back to their start value when it begins a new round. A writer leaves a reflex out when the script that does the same work is in the file.

## 8. Balance and match rules (`balance`)

`docs` lists settings documents, each `name` (such as `mp_arena_rules`) and `json`: **only what the maker changed.** Each is laid over the server's own document of that name: objects merge field by field, anything else (arrays too) replaces. The host's own settings go on top, as with stock maps, and win. The server builds the packed block the client expects itself. A name the server doesn't know is a warning. Which standard block to begin with follows from the gametype, as today. Scripts read the result with `R15NetBalanceQueryExpression`.

```json
"balance": {"docs": [{"name": "mp_arena_rules", "json": {"mercy_win_point_spread": 20, "round_rules": {"round_time": 420.0}}}]}
```

A combat map has one document of timers and scores, `<level>_map_settings`. A file may name one of the game's four combat levels there to take that level's rules, with `{}` as `json` if nothing is changed, or use the map's own name. Scripts can ask for it by either name.

**What Echo-RS takes.** Only fields its own document has, with a value of the same kind; an array stays the server's. Numbers are brought within limits: a round lasts 10 s to 4 hours, sudden death 10 s to an hour, a mercy win needs 1 to 999 points, a capture map ends at 1 to 10,000 points. Whatever isn't taken as it stands is named in the log. In a private match the map's values are what the RULES screen starts with. `mp_equipment` isn't taken yet.

**What the built-in arena rules do with `round_rules`.** Where a map's value differs from the game's own, it counts: number of rounds and whether a majority ends the match, waits after goals, rounds and the match, replay, team rooms, sudden death. A value left as the game has it changes nothing against a match without a file. A private match begins with the map's `enable_sudden_death` as its overtime rule, unless the host set one. `zone_N_point_value` 0 means no points. Players told by `vars` hear the round's length and the winning margin from here. A public match takes nobody new in the last fifth of its last round, 60 seconds at most.

**Private capture matches.** The RULES screen counts whole seconds, and its capture time ends at 59. The match keeps the map's exact time until a player changes that row.

## 9. Places, collision, objects

### 9.1 Places

A shape is `{"box": {"centre", "rotation", "half"}}` or `{"sphere": {"centre", "radius"}}`. Missing `rotation` means none. Each `half` value and `radius` is above 0. Quaternions are normalised by the reader; one shorter than 0.5 is an error.

| Section | Fields (defaults in brackets) |
|---|---|
| `goals` | `id`, `defended_by` (`blue`, `orange` or `none`, always given), `box`, `zone_centre` (the box's centre), `zones_from_m` (missing: the server's own distances, 8 and 55 m; `[]`: every throw is zone 0; rises, else `bad_value`), `target` (optional, a single object, same form as on a zone) |
| `disc_spawns` | `value` (the number the disc spawn variable has), `at`. No row has the variable's value: in the arena flows, 0 (orange scored) and 1 (blue scored) are the row with value 2 (the centre) plus the offsets `handicapping_disc_respawn_left/up/towards_offset` of `mp_arena_rules`, `towards` along -z for 0 and +z for 1; in other flows the first row counts. No rows with `flow: "scripts"`: the disc begins where its object stands (`start` of its entry) |
| `zones` | `id`, `on` at start (true), `positions`, `target`, `says`, `component` (optional: the name hash of the object's trigger component; the zone's events carry it as their component. Missing: none), `notices` (whom: `players`, `discs`, both or neither, each once. Missing: `["players"]`) |
| `capture` | `shapes`, times, points. Its object is the target `capture` |
| `track` | `points`, speeds, `touch_entry`. Its object is the target `payload` |
| `breakables` | `id`, `slot`, `target`, `level` (the map), `health`, `box`, `offset_z` (0), `back_after_ms` (30,000), `key`, `up_raw` (1), `down_raw` (0) |
| `stations` | `target`, `kind` (`gear` or `ability`), `keys` (rows of `vars.streams`, else `bad_ref`) |

Spawn places and launch tubes aren't here: the clients choose their own spawn place from team and team slot. A door has two sides: its shared variable, which a script or a reflex sets, and its wall, which is a body in `collision.objects` (section 9.2).

**Goal.** Each frame the server takes the disc's path from last frame's place to this frame's. A goal happens in the first frame in which that path touches the box, turned into the box's own space (slab test, touching counts). The team that gets the points is the one that doesn't defend it; with `defended_by: "none"` it is the team of the last player to hold the disc. If the last holder's own team defends it, it is an own goal. The hit point is where the path enters the box, and the disc is held there. `zones_from_m` divides throws by the distance from release to `zone_centre`: `[8, 55]` means zone 0 below 8 m, zone 1 from 8 m, zone 2 from 55 m. A host's own point rules win over it, and a writer always writes the list. The writer moves `zone_centre` along with a moved goal. `target` is the goal's object (the stock arena's have no network id, so there it is `actor/<16 hex>`): scripts open a goal and hear its events by this object. A file written before this field has none; a server then takes the objects named `blue_goal` and `orange_goal` for the goals of those two teams.

**Zone.** A player is inside when alive and body centre is inside the active position (touching counts). An object or the disc is inside when its centre is. Dying, leaving the game and the zone being switched off count as going out. Zones with the same `target`, the same `component` and the same events are the shapes of **one zone**: whoever is in any of them is in it, and going from one into the next is neither leaving nor entering. A zone without `component` stands for itself. `on` is each component's own: a step that names the component switches its shapes only, and switching the object off and on again leaves a component that is off as it is.

**Whom a zone notices.** With `discs` in `notices` it tells of the main disc and of every loose object that is `seen_by_zones` (9.3), flying, lying or in a hand: once when its middle goes in and once when it goes out, each body for itself. Being put elsewhere or switched off and the zone being switched off count as going out. Its events have the disc's object as the sender; those about players still name nobody. A loose object without a `target` isn't noticed, since scripts couldn't tell which it was. The game itself knows no zone for discs alone: a writer writes `["players", "discs"]` for a trigger component with flag 0x40, leaves `notices` out for one with 0x10 or 0x20 (whom 0x20 stands for isn't known; no stock body is in its group), and writes `[]` for one with none of the three, which notices nobody. An older server leaves `notices` out with a warning and tells of players only. `target` is the zone's object in `ids`: scripts name a zone by its object, to switch, move or ask it. When a player goes in or out, scripts hear `delegate_OnEnter` or `delegate_OnExit`, then the zone's own event from `says` (`enter`, `leave`), if it has one. These events don't say who it was, as in the game: a script asks `R15NetUserInVolumeExpression` for each player. A zone whose own event is `delegate_PlayerEntered` or `delegate_PlayerExited` sends only that, with the player's actor as the sender. A step that moves the object switches position, or slides to it in a straight line when both are spheres, or boxes with the same rotation and size.

**Capture.** Defaults, from Echo-RS: `lock_ms` 45,000; `convert_ms` 4,000; `points_per_second` 1 (the owning team has a living player on the point and the other team has none); `points_per_second_empty` 0.5 (nobody is on it; the owner still earns, points never fall); nothing while an opponent is on it; `points_to_win` 75; `rounds_to_win` 2 (Echo-RS calls that one a guess).

**Track.** `points` have `n` (their number in the level, unique, else `twice`), `m` (metres along the track, never falling), `at`, and `kind`: `checkpoint`, `stop` (self-driving ends here) or `end` (exactly one, the last), and `says` (optional): the event scripts hear when the payload gets to this point for the first time in a round, about the point's object (a script that listens without naming an object hears it too). Players' games aren't told of it. A server from before this field leaves it out with a warning. With `flow: "scripts"` the server moves the payload while the shared variable `game_state` is `main_loop_update`, by who holds it, and the scripts do the rest: a checkpoint doesn't stop it, add time or end the match by itself, and a `stop` only ends a roll back. Defaults: `speed_mps` 1.25; `attacker_factor` [1, 1.2, 1.3, 1.35]; `accel_mps2` 1; `back_after_ms` 6,000; `back_factor` 0.2; `back_per_defender` 0.1; `auto_mps` 0.15; `checkpoint_adds_ms` 120,000. `touch_entry` (105) is the payload's number in touch messages: in Echo-RS a player claims the payload by holding it with a hand, not by being near. Rolling back runs at `speed_mps` × `back_factor` × (1 + `back_per_defender` × defenders), after `back_after_ms` with nobody on it, or at once when a defender holds it.

**These values and the settings.** With the built-in combat rules a value of `capture` or `track` that differs from the default above wins over the same one in `<level>_map_settings`; one at its default leaves it to the settings. `points_per_second` and `auto_mps` aren't read by them yet. `back_factor` 0: the payload never rolls back.

**Breakable.** `slot` is its number in the damage messages, `target` its object. `offset_z`: the box's middle lies this many metres along the box's own z axis from `centre` (Echo-RS's barrier files have it as their last column). It begins whole. `back_after_ms: 0` means it comes back only between rounds. `level` says which sublevel's space it is in.

**More than one disc.** `ids.disc` is the main disc: the one the built-in rules, `disc_spawns` and the "who has the disc" variable are about. A loose object with `"disc": true` (9.3) is a disc too. It keeps its last holder, throw and goals by itself, and flies on when its player has left.

**`scored_by`** of a goal says which discs score there: `"any"`, or a list of 1 to 128 objects (targets or `actor/<hash>`) that MUST name the main disc as well if it is to score. Missing: the main disc alone, as in every file made before. The events of a goal (section 7) have the disc's object as their sender. A goal of another disc that the match counts goes to the score like any other; that disc flies on, the main disc stays in play, and only a script puts either back.

**`team_size`** of a mode (10.1): a server uses it up to what its host allows for a team.

### 9.2 Collision

A blob (section 1). `layout` is `tri-cm16/1`, the layout of Echo-RS's own collision files. Little-endian:

```
u32 bodies
per body:  u32 vertices (at most 65,535), u32 triangles
           vertices  x 3 x i16   centimetres
           triangles x 3 x u16   vertex numbers within this body
```

The reader builds nothing before all of this has passed. Parts 3 and 4 may be mixed, the codes are the same:

1. `size`, `bodies` and `triangles` are within their limits. Else `bad_collision`.
2. Unpack into at most `size` bytes. More, fewer, bytes after the frame, or a larger window: `bad_collision`. A wrong `sha256`: `wrong_hash`.
3. Walk through the bodies. Before each body: its counts fit the bytes that are left, and the running number of triangles isn't over the stated one. Every vertex number exists. At the end no bytes are left, and `bodies` and `triangles` are the real totals.
4. **Count the grid.** A cell is 2 m: cell number = `floor(centimetres / 200)` for each axis, rounding down also below zero. A triangle covers every cell of the box around its three points, `(x1-x0+1) × (y1-y0+1) × (z1-z0+1)`, as in Echo-RS. Over 4,096 cells for one triangle: refused. Add to the running total first; over 1,500,000: refused. Only then count the cells themselves; over 8,192 triangles in one: refused. Bodies of objects count like all others, where they stand at the start; only the 4,096 cells for one triangle don't hold for them.

A writer splits a triangle that covers too many cells, a plain large wall for example.

- The space is the level's own; all sublevels share the same origin.
- Surfaces count from both sides. Triangles without area are allowed and never hit.
- `objects_pass` lists bodies the disc and loose objects fly through, while shots and blasts are still stopped.

**Walls that come and go: `objects`.** A door's wall is a body of its own that belongs to an object:

```json
"objects": [{"body": 3, "target": "door_left", "on": true}]
```

- `body` is a body's number from 0 and MUST exist (`bad_collision`); it stands in the list once (`twice`). `target` names a single object of `ids` (`bad_ref`); one object may have several bodies. `on` at start: true if missing.
- **Switched** by the same steps that switch a zone: the object, its component or its collision on or off (`EnableActorNode`, `EnableComponentNode` and `EnableCollisionNode` on that object). A body that is off stops nothing. `EnablePlatformNode` switches none of this: it starts a motion (9.4).
- **Moved** by the same steps that move a zone, and by motions (9.4). The body moves with the object as one piece; its place in the file is where the object stands at the start.
- **Templates:** a body may belong to an object that `R15NetPooledActorCreateNode` names in `createnodeid`. Write `"on": false`, since a template itself doesn't stand in the level. On a create the server puts a copy where the object is created, switched on, and takes it away with the object. The limits of the file count the template once. In the match each copy counts; when there is no room for its walls, the object isn't created, and the log says so once.
- A player's game may remove at most 20 created objects a second.
- Each of these bodies has a grid of its own, since it moves. The server keeps them in a list and tests a shot in the body's own space, first against the box around it. That is why their number and size have limits of their own.
- A body whose object no step ever switches or moves belongs into the grid. Leaving it in the list isn't an error.

Without `objects` a door's wall in the collision would stand there for ever, also when the door is open. A writer that knows of a door but not of its body leaves the wall out and tells the maker.

**All searches of a match** may look at so many triangles and cells in one server frame: 262,144 for shots and blasts of the server's own rules, 131,072 for the disc, 131,072 for what scripts cause. The three are apart, so that none uses up what another needs. A server MUST count every search in one place, and the disc also pays for its tests against the triangles it found. Once a count is used up, what a search hasn't found counts as "nothing in the way", with one line in the log, and the disc waits for the next frame instead of flying on. A script then still pays for each search it asks for. A search SHOULD walk only the cells along its line. What scripts cause also costs them units (10.6). The number is chosen, not measured.

No `collision`: shots aren't blocked, and objects the server moves pass through walls. The game stays playable.

### 9.3 Loose objects (`objects/1`)

Optional, on its own. The disc isn't here: it is in `ids`.

`loose` lists objects the players can carry: `id` (not `disc`), `level` and `entry` as for the disc, `touch_entry` (optional, below), `target` (optional: the object scripts know it by, a target or `actor/<hash>`; each object once, else `twice`), `places` (each `at` and `rotation`; the first is home), `hull` (points of a convex shape around the object; without it the object rests where it was let go), `home_after_ms` (300,000; in nobody's hand for this long: back home, though the last player's game still has it; 0 = never).

**`touch_entry` (0 to 65,535), here and in `ids.disc`.** The game has two numbers for one object: its states name it by its place among the level's moving objects (`entry`), a request to take it or let it go by its place among the level's touchable ones (`CR15NetTouchInteract`, patterns for copies count 15). Write `touch_entry` where the second number is another one; without it both are `entry`. No two objects of a level have the same one (`twice`). A server takes requests by it and answers with the number it was asked by; one from before this field leaves it out with a warning.

**`entry` is the same on PC and Quest, the level's hash isn't.** The numbers count the level's moving objects in the order of its own table, and that order is the same in the game's lobby, its arena room and the arena on both. A Quest client names a loose object by the low half of its own hash of the level, so a server MUST translate it for each level of the file, not only for the map's own.

**What `target` is for.** It lets scripts reach the object: its place and rotation are where it is now, not where it stood at the start; a step that moves, stops or pushes it acts on the flying object, takes it from its owner and raises the touch counter; a step that switches it off takes it from its owner and out of the messages. All of this belongs to `objects/1`. There is no version 2: a file that asks for it is refused, or has no loose objects if it stands in `uses`.

What the object message can carry, as Echo-RS decodes it: the entry number has 7 bits and each coordinate 19 bits in millimetres from -250 m. So the disc, its spawns and loose objects MUST stay within ±250 m of the level's origin.

Ownership as in Echo-RS: whoever asks gets the object if his game knows whose it is now (nobody's, or which player's), held or not; of two who ask at once the first has it. A spectator gets none. The new owner's game moves it and goes on after letting go. The server passes its states on, and takes it back when the owner leaves, when it goes home, or when a script says so. It then raises the touch counter so that all clients follow. What nobody has the server sends 45 times a second, moving or not.

`seen_by_zones` (missing: true for a disc, false for anything else): zones that notice discs notice it. A writer takes it from the object's physics file; among the game's own objects only discs and the toy disc have it.

`disc` (false if missing): the object is a disc. It scores where a goal's `scored_by` lets it, scripts hear who takes it, lets it go and owns it, and can place, throw and take it back by its `target`. Without a `hull` it has the shape of the game's disc.

### 9.4 Ways objects go by themselves (`motions/1`)

Doors, lifts and boxes on a path move by a part of the object (`CPlatformCR`) that a script switches on: `EnablePlatformNode`, or `EnableComponentNode` with that part. Every player's game then works out by itself where the object is. No server ever sends it, and there is no shared clock: the motion runs from the moment the script switches it on. So a server runs the same script and the same rule.

```json
"motions": [{"target": "box", "part": "<16 hex>", "from": [0, 1, 0], "to": [4, 1, 0], "speed_mps": 2}]
```

- `target`: a single object, as in `collision.objects` (`bad_ref`). `part`: the name scripts switch it by; one object has each name once (`twice`). At most 1,024 motions, 64 of one object (`too_big`). Everything that hangs on an object, at any depth, moves with it: for each motion count its object and all that hangs on it; the sum is at most 131,072 (`too_big`). If scripts hang more on moving objects while the map runs, the server moves so many in a frame, lets the rest stand still and says so in its log once.
- `from`, `to`: places in the level, at least 0.1 mm apart. `speed_mps`: above 0, at most 10,000. Both `bad_value`.
- `repeat`: `once` (if missing) stops at `to`, switches the motion off and has it ready to go from `from` again. `back_and_forth` turns round at each end. `again` jumps back to `from`.
- `wait_ms`: before it starts, and before each new round.
- `spin`: degrees a second about the object's own x, y and z, while the motion is on; up to 36,000.
- `says` (optional, `repeat` `once` only): the name hash of an event the motion sends when it is at its end, from `target` and `part`, right after `delegate_OneWayEnd`.
- `on`: true if it runs from the start.
- `with_parent`: true if the way goes along with what the object hangs on. `from` and `to` are then places in the level as the map stands at its start.
- `turns_only`: true if the object only spins and stays where it is. `from`, `to` and `speed_mps` are then only there for older servers.
- `stays_on`: true if a way gone `once` isn't switched off at its end and doesn't send the usual event there.
- `begins_at`: how much of a repeated way is behind it at first, 0 to 1. Later rounds take the whole way.
- These last four are optional. A server that doesn't know them warns once and runs the motion without them.

**The rule:** in each script frame, a wait that isn't over gets shorter. Else the part of the way behind it grows by `speed_mps` x the frame's time / the length of the way. Past the end it is set to the end, or to the start with `again`; what was too much is lost. There is no easing. Switched off, the object stays where it is, and goes on from there when the motion is switched on again. A path of several points is one motion for each leg, and a script that switches them on in turn.

What belongs to the object goes with it: its walls (9.2), its zones, what hangs on it. **The disc** meets a moving wall with the speed the two have together, and a wall that catches it pushes it on. A wall that a script puts somewhere else at once pushes nothing.

A server without `motions/1` leaves the object and its wall where they stand at the start. That is how it was before, so a writer lists it in `uses`.

**Not in it:** ways along a curve, and repeated ways that run backwards. The object stays where it is, and the maker is told. A server's place can differ from a player's by up to a frame for each leg, since each game ends a leg with a whole frame of its own. The players' games differ from each other in the same way, and over many legs it adds up. So a script that repeats a path SHOULD wait for the match's shared clock (`R15NetServerTimeMod`) before each round: then it starts from zero in every round, and a player who joins late sees the same as the others.

## 10. Modes and scripts

### 10.1 Modes (`modes`)

A session starts with a gametype. The first entry whose `gametypes` has its name is used; a gametype stands in one entry only. No match: the session is refused.

- `flow`: who runs the match.

| `flow` | |
|---|---|
| `arena`, `arena_private`, `combat_capture`, `combat_payload`, `social` | The server's own built-in rules, with this file's ids, variables, balance and places. Scripts run beside them |
| `scripts` | The map's scripts alone. The server does ids, messages, players, detection and damage |
| `relay` | Nobody. The server only passes messages on and answers ids. No scripts run. Good for a map to walk around in |

- `start`: variables that begin with another value in this kind of match than in `vars`: a list of `{"key", "raw"}`. Each key MUST be a row of `vars.streams` (`bad_ref`). A private arena match begins with 43 other values than a public one.
- Kinds of match the map can't be played as stand in the top-level list `not_for`: `[{"gametypes": [...], "text": "why, for people"}]`. A server refuses such a session with that text. A gametype MUST NOT stand in both `modes` and `not_for` (`twice`).
- `team_size`, optional: players in a team, as the maker set it. Left out when the map doesn't say.
- `takes`: pieces the built-in rules leave to the scripts. `clock` (counting the round's time and ending it), `score` (adding points, ending by points), `rounds` (start, end, number, overtime), `respawn` (answering a dead player's request), `teams` (players can't change team themselves). With `flow: "scripts"` the scripts have the first four anyway; `teams` can be listed there too. **Echo-RS's own rules can't leave pieces to scripts yet:** it refuses a file with `takes` beside a built-in flow. Such a mode needs `flow: "scripts"` there.
- `instead`: the flow to use when the server lacks `scripts/1` or a step the scripts need. It can't be `scripts`. Without it, a mode with `flow: "scripts"` or `takes` needs `scripts/1` in `requires` (`bad_ref`). With or without `instead`, such a mode needs a `scripts` section with at least one `run` row (`bad_ref`).
- `parts`, for `scripts` and `relay`: server features to switch on: `disc`, `goals`, `gear` (weapons, damage, gear stations), `breakables`, `loose_objects`. The matching data must be there; `gear` needs none. Built-in flows have their own.
  With `scripts`, a program that comes `from` the arena's rules script (`08317e89cc3ae611`), changed or not, is told what the game's own program tells it: each goal, as `nevt_increment_score_blue` or `nevt_increment_score_red`, and in a private match each change on the RULES screen. Score, clock, rounds, cease fire and the match's end are then read from what it writes.

  With `scripts` the server does what the game's engine does in every mode, and the scripts decide the rest:

  | Part | The server | The scripts |
  |---|---|---|
  | `gear` | writes a station's variables when a gun or an ability is taken or comes back, also when its player leaves; heat, venting, damage; answers `gear` targets, 64 at most | who may fight and when: a cease-fire variable a script has written is the script's from then on |
  | `breakables` | damage, breaking, return after `back_after_ms`, the variable `key`, events to everyone | hear `OnDamaged`, `OnDeath`, `OnRespawn` of the object; read and set its health, bring it back or keep it away |
  | `loose_objects` | who has one, its flight, its way home | reach one by its `target` (9.3): where it is, move, stop, push, switch off |

  With `places.capture` the server sees who stands on the capture point and which team has taken it (`convert_ms` until a script says otherwise), and tells the scripts (`delegate_OnPossessionChanged`, `delegate_OnUnlocked`, `delegate_OnLocked`). It starts locked; when it opens, points and who wins are the scripts' business. With `places.track` the server moves the payload and tells the scripts about it (9.1, Track). Data whose part isn't listed does nothing, and the server says so in its log. With `relay` this server refuses breakables and stations.
- **The disc doesn't depend on the flow.** If the file has `ids.disc`, the server follows that disc: holder, throws, flight after the thrower is gone, last holder, `goals` and `disc_spawns`. That goes for the arena, combat and `scripts` flows, whatever `parts` says. `relay` does it only with `disc` in `parts`. `social` never does: the lobby's discs are its own. Only the arena flows count a goal, stop the clock and put the disc back. In the others a goal is an event for the scripts (`delegate_OnFlagBaseEnter`, `delegate_OnFlagBaseScore`) and nothing else happens: the disc flies on, and that goal scores again only after a script opened it with `R15NetFlagBaseEnableScoring`. A map has one disc the server follows; a second one is a loose object.

**Nobody counts twice.** The game's own rules are scripts too: `08317e89cc3ae611` (arena), `6fa8cc9cd721a563` (combat), `38965d90ab25e230` (lobby). A built-in flow does their work. If one of them, unchanged or changed, stands in `scripts.run` for a mode with a built-in flow, every goal would count twice: the file is refused (`twice`), naming the mode. The reader knows them by `from.script`. A maker who changed the arena's rules therefore gets `flow: "scripts"`, and his version of the rules runs alone. The writer leaves the unchanged rules script out of `run` by itself.

**Other scripts of the game beside a built-in flow.** A server MAY leave out an unchanged one (`from` with `changed: false`) if its own rules already do that script's work. It keeps a list of such script numbers. It MUST NOT leave out one whose variables or functions another running script uses, and it MUST send the events the left-out script would have sent to others. A changed script is never left out.

**Requests.** With a built-in flow, scripts ask the rules by sending the events the game's own rules listen to. A server with `scripts/1` MUST answer these when a script on the server sends them:

| Flow | Events (name hash of the text) | The rules |
|---|---|---|
| arena | `nevt_force_end_round`, `nevt_force_start_round`, `nevt_round_restart`, `nevt_match_midgame_restart_request`, `nevt_match_restart_request` | End, start or restart the round or match |
| arena | `nevt_increment_score_blue`, `nevt_increment_score_red`, `nevt_update_initial_blue_score`, `nevt_update_initial_red_score` | Change the score |
| arena | `nevt_update_round_time` | Change the clock |
| combat | `nevt_cbt_round_win_blue`, `nevt_cbt_round_win_orange`, `nevt_cbt_game_win_blue`, `nevt_cbt_game_win_orange`, `nevt_force_start_end`, `nevt_force_start_round`, `nevt_round_restart`, `nevt_match_midgame_restart_request`, `nevt_match_restart_request` | The same for combat |
| combat | `nevt_increment_initial_blue_score`, `nevt_increment_initial_red_score`, `nevt_decrement_initial_blue_score`, `nevt_decrement_initial_red_score` | Change the score |
| combat | `nevt_increment_round_time_minutes`, `nevt_increment_round_time_seconds`, `nevt_decrement_round_time_minutes`, `nevt_decrement_round_time_seconds` | Change the clock |

What the game's rules do for each was read in their graphs; in Echo-RS it stands in `requests.rs` (arena) and in `request` in `combat.rs`. A request for a piece in `takes` does nothing.

**A match must be able to end.** With `flow: "scripts"`, or `takes` with `clock` or `rounds`, nobody but the scripts ends the match, and a script with a mistake never does. A server therefore has a longest match, in Echo-RS 60 minutes for every map. After that such a match ends without a winner and the players go to the lobby. The time runs from the first frame of the scripts and begins again with a restart. Such a map is allowed. If none of its scripts has the step `R15NetReturnToLobbyNode` or sends the event `65742a4203576093`, a server SHOULD say so once in its log.

**Restart and rematch.** Scripts live as long as the level the players have loaded. If the players' games load the level anew, all scripts begin anew. If they keep it, as they do in Echo-RS's combat rematch, the scripts run on, as they did on the original server, and hear the restart as an event.

### 10.2 The section `scripts`

```json
"scripts": {
 "programs": [
  {"id": "koth", "packing": "zstd+base64", "size": 3642, "sha256": "...", "data": "..."},
  {"id": "doors", "from": {"script": "<16 hex>", "changed": true}, "packing": "zstd+base64", "size": 9120, "sha256": "...", "data": "..."}],
 "run": [{"program": "koth", "module": "31fc9e406810c825", "target": "rules"}],
 "missing": [{"script": "<16 hex>", "targets": ["lamp_2"], "why": "unread_step", "steps": ["49fec514"], "text": "..."}]}
```

- **`programs`**: every script the server needs, each **once per file**, however many objects carry it. `language` is `graph` if missing, the only one defined. The unpacked bytes are the JSON of section 10.3, with the rules of section 1. `from` stands on a script of the game: its number, and whether the maker changed it. A changed and an unchanged version of the same script are two programs.
- **`run`**: one row for each script on an object, in the order in which they run; empty if all scripts are missing. `program`: an `id`. `module`: the script's own hash, which its events carry. `target`: the object it sits on (its "own actor"). `gametypes`: only in these (missing: all). `optional`: true if the map can do without it, even where it seems to hold the rules (10.5). `set`: start values for this object, variable name to value, written as an input (10.3): `{"points": {"i": 5}, "team": {"s": "<16 hex>"}, "door": {"a": "<16 hex>"}, "up": {"v": [0, 1, 0, 0]}, "title": {"t": "Hill"}}`. An unknown name or a form that doesn't fit the variable's type is `bad_script`.
  `component` (optional): the name of the script's own part of its object, for objects with more than one script. Missing: `6aea99eeb2bab6c4`, the name of an object's first script.
- **`missing`**: scripts of the map that a server would need and that aren't in the file (10.8).
- **`parts`** (optional): what `ComponentExistsExpression` needs to know. One row for each object a script asks about: `{"object": "<16 hex>", "has": [{"type": "<16 hex>", "name": "<16 hex>"}]}`, with every part of the object, `type` as the script asks for it and `name` the part's own. An empty `has`: the object has none. For an object without a row a server answers no and says so in the log. At most 1,024 objects with 256 parts each.
- **`locals`** (optional): start values of variables that belong to one object's own variable part (`localvars` in the game): `{"object": "<16 hex>", "name": "<16 hex>", "start": {"i": 5}}`, `start` written as in `set`. A writer that can't find a value leaves the row out and never writes 0 for it. A server then takes its own setting of that name (the settings of a private arena match), else 0 with a line in the log. A setting changed on the server wins over the file. At most 1,024.
- **`lists`** (optional): the lists of the map's objects as the level has them: `{"object": "<16 hex>", "component": "<16 hex>", "type": "<16 hex>", "most": 16, "start": [{"i": 5}]}`. `component`: the list's own name. `type`: the name hash of `FLAG`, `INT`, `REAL`, `SYMBOL`, `ACTOR`, `REAL2` or `REAL3`; every value in `start`, written as in `set`, has it (`bad_value`). A list holds at most `most` values; a step that adds to a full one does nothing. A step that names no list means the object's first row. Without a row the first value a script adds sets the type, and a server can't answer `maxsize`. At most 1,024 rows with 1,024 values each, 4,096 values in all.
- **`bits`** (optional): the bit fields of the map's objects: `{"object": "<16 hex>", "component": "<16 hex>", "names": ["<16 hex>"]}`, the name hashes of the bits from the lowest on, at most 32. All named bits begin as not set. A bit that changes is told to the scripts as an event about the object, its name with `_bit_enabled` or `_bit_disabled` added; the last one that gets set as `delegate_BitFieldEnabled` before that, the first one to go as `delegate_BitFieldDisabled`. Without a row `BitFieldSetBitNode` does nothing. At most 1,024.
- **`blackboards`** (optional): what the level writes on its objects' blackboards: `{"object": "<16 hex>", "component": "<16 hex>", "values": [{"name": "<16 hex>", "type": "<16 hex>", "start": {"r": 2.5}}]}`. `type`: the name hash of `INT`, `SYMBOL`, `FLAG`, `REAL`, `REAL2`, `REAL3`, `REAL4`, `STRING`, `ROTATION` or `ACTOR`; `start`, written as in `set`, has it. `fixed`: true if no step can change the value. Written only if a script uses a blackboard. At most 1,024.

### 10.3 A program

A readable example: `examples/programs/koth.json`.

| Field | Holds |
|---|---|
| `program` | `1` |
| `name` | For messages |
| `threads` | How many threads the script has |
| `vars` | `name`, `hash`, `type` (`int`, `real`, `flag`, `symbol`, `actor`, `string`, `real2`, `real3`, `real4`, `rotation`), `start`: the bits in hex, zero if missing; for a `string` the text. For the last four `starts`: words of 16 hex digits, each with two 32-bit floats, the first in the low half |
| `starts` | `on`: `init`, `start` or `event`; `step`. For an event: `event` (symbol), and optional `actor` and `component` (only if this one sent it), `limit` (`{"i": n}`: so many of its threads at once, those it forked too; none if missing, never with 0), `once` (`{"b": true}`: `limit` counts every thread it ever began, ended ones too, but not forks), `shouldexecute`. **"Nobody" is all bits set**, as in the game: an event about nobody has it as its actor, one that no script or part of an object sent as its component, and `SendEvent` sends it for each of the two that isn't given. A filter compares strictly. So a filter on a variable that isn't set lets only events about nobody through. Written as a set value, all bits mean "no filter" |
| `functions` | `name`, `hash`, `alias` (its other hash, for calls from other scripts), `step` (-1: does nothing here), `params`: types of inputs and outputs, at most 12 |
| `steps` | See below |
| `values` | See below |
| `needs` | The engine steps used, for people. The reader finds them itself |

**A step** is `{"id", "do", "in", "next"}` plus `var`, `fn`, `param`, `cases` or `clips` where its kind needs it. `id` is the node's number in the maker's graph, for messages, and unique in the program. `do` is the game's name for the node. `next` lists the step each exit leads to, -1 for "the thread ends"; an exit that isn't in the list is -1.

**An input** is one of `{"i": 5}`, `{"r": 1.5}`, `{"b": true}`, `{"s": "<16 hex>"}` (symbol), `{"a": "<16 hex>"}` (actor), `{"t": "text"}` (at most 63 bytes), `{"v": [x, y, z, w]}` (2 to 4 numbers), or `{"x": n}`: value number n. An engine step takes a vector whole or by its numbers, as `position.x`, `position.y`, `position.z`.

**A value** is a list:

| Form | Gives |
|---|---|
| `["var", n]` | Variable n |
| `["param", k]` | Input or output k of the function the thread runs in |
| `["out", "<step id>", k]` | Output k of that call, as of its last end |
| `["lane", n, k]` | Number k (0 to 3) of the vector value n |
| `["op", name, inputs]` | Arithmetic, comparison, text, time (10.7) |
| `["ask", name, output, inputs]` | An engine step that only answers |

Values are in an order in which each uses only earlier ones; everything else is refused (`bad_script`). A value is worked out when a step first needs it, at most once per look. The inputs of a step, and those of an `ask`, are worked out in the order in which the file lists them; a writer lists them in the order in which the player's game asks for them. `And`, `Or` and the Select operators look at the later inputs only if they matter.

### 10.4 How it runs

**Threads.** A thread is: its step, since when it is there, who sent the event that began it, and the *body* it is part of. A body is one round of a loop or one call of a function; it holds the function's inputs and outputs. A script has `threads` threads. A new thread takes the lowest free number. A thread runs from step to step in one frame until a step waits. No free thread: a start or fork is dropped. A loop body, function call or clip then takes a spare one, so that a script whose threads all want to begin something goes on; only one thread at a time, with those it waits for, may have spare ones, and the others try again next frame. There are as many spare ones as the script has such steps, at most 64. **Bodies go at most 64 deep.** A loop or call that would go deeper waits like one without a free thread.

| Step | |
|---|---|
| `Branch` (`condition`) | Exit 0 true, exit 1 false |
| `SetVariable` (`var`, `value`) | Turned into the variable's type. For a vector `value`, or its numbers `value.x` to `value.w`, 0 where one is missing |
| `DelayNode` (`time`), `RandomDelayNode` (`time.l`, `time.h`), `WaitAFrameNode` | Wait since arriving at the step, in seconds; a length drawn once on arriving, in whole milliseconds; one frame |
| `WaitUntil` (`condition`), `WaitForEvent` (`event`, `actor`) | Looks again each frame; waits for the next such event |
| `While` (`condition`) | Looks at the condition, runs exit 0 as a body on its own thread, looks again **next frame** when the body has ended. False: exit 1. No condition: for ever |
| `ForLoop` (`count`) | Body `count` times, in the same frame if it doesn't wait. `ForLoopIndex` counts from 0. Then exit 1 |
| `Repeat` (`value`) | Like it, one round a frame. A round's first thread waits for its turn like any other: if its number is below that of the thread at the `Repeat`, it begins a frame later, as in the game. No count: until the thread ends |
| `Fork` | Exit 1 on a new thread, exit 0 on this one. **The new thread is part of the same body**: it sees the same function inputs, and writes the same outputs. Its `ForLoopIndex` is 0, as in the game. The loop or call goes on only when all threads of the body have ended. It also counts for the `limit` of its start |
| `Join` (`count`) | The arrival that makes it `count` goes on by exit 0, the others by exit 1 |
| `Toggle`, `Random`, `Shuffle` | Exits in turn; one by chance; all once in random order, then anew (at most 30 exits) |
| `Switch` (`value`, `cases`: `[symbol, exit]`) | The case, else the one for `ffffffffffffffff`, else exit 0 |
| `CallFunction` (`fn`, `p0`...) | Runs it as a body on its own thread and goes on when all of the body has ended |
| `SetFunctionOutput...` (`param`, `value`) | Writes an output of the function the thread runs in |
| `CallExternalFunction` (`actor`, `function`, `wait`, `p0`...) | The function with this `hash` or `alias` in the scripts on that actor. Delivered at the end of the frame. `wait`: goes on when all of its threads have ended. Nobody has it: goes on |
| `SendEvent`, `SendEventNode`, `SendEventGlobalNode` | To the starts of this script at once; to one actor or all scripts of this server in the next frame |
| `PlayTimeline` (`clips`: `[start ms, end ms, step]`) | Begins each clip on its own thread, part of the same body, when its start comes. Goes on by exit 0 when the last end is reached. Clips lie within an hour |
| `CustomStep` | Isn't in a program: the exporter writes the steps it is made of |

**Between scripts.** `SetExternalScript...` and `ExternalScript...Expression` write and read a variable of a script on another object, by the variable's `hash`. The interpreter does this itself, it isn't an engine step: it has all variables. A write is seen at once by scripts that run later in the same frame. Nobody has the variable: a read gives 0, a write does nothing. **A text** that goes from one script to another by a call or variable is copied.

**Shared variables** have one value on the server. A script that writes one and reads it in the same frame gets the new value, and so does every script after it. The players get it at the end of the frame.

**One frame:**

1. In the first frame, threads for every `init` start, in file order. Each runs at once until it waits, and no `DelayNode`, `RandomDelayNode` or `WaitAFrameNode` holds it up. Then threads for every `start`; an `init` thread that has ended has given its number back.
2. Events collected since the last frame, each script's in file order, and all scripts' before the first one goes on in step 3: to threads that wait for one, then to `event` starts in order. Events that players' games sent come first, then those of the server (zones, players joining, leaving and dying, goals, other scripts), each in order of arrival.
3. Each script in file order, each thread by its number, until it waits.
4. Calls between scripts and their answers.
5. Changed shared variables go out, then network events.

Time is in microseconds from the start of the session and grows by `(rest + 1,000,000) / rate`, whole part, with the rest carried on. After a stall the server catches up by at most one second. Chance: xorshift64* (`x ^= x >> 12; x ^= x << 25; x ^= x >> 27;` result `x * 0x2545F4914F6CDD1D`, wrapping), one per script, seeded by the server with a number other than 0 that it logs.

**"Am I the server"**: `isserver` and `isdedicatedserver` are true, there is no local player. Everything else a program asks is an engine step.

### 10.5 Engine steps, and what a writer cuts out

A server has a table: step name, output name, inputs it understands, price (10.6). Steps that only show something or need a local player stand in it too: they do nothing, and such a question gets 0. Names are exact; upper and lower case count.

At load the reader looks up every `do` and `ask`. It MUST refuse with `needs_step`, **naming script, node number and step, all of them at once**, if

- the table has no such name and output, or
- an input is set that the table doesn't list, unless it has the value that means "nothing": `false`, or `ffffffffffffffff`.

All missing steps of one script are one problem with one long sentence, so the limit of 20 problems (section 13) doesn't hide any.

A script that needs what the server lacks is left out as a whole and named in the log, once; the rest of the map runs. Whoever calls its functions or reads its variables gets nothing, as for an object without that script. This is different only for a script that isn't `optional`, in a mode with `flow: "scripts"` or `takes`, and that **holds the rules**: then, if the mode has `instead`, that flow runs without scripts and the log says why; else the map isn't hosted. A script holds the rules if

- it is one of the game's three rules scripts (10.1), changed or not,
- it ends the match: with `R15NetReturnToLobbyNode`, or with the event `65742a4203576093` to everybody,
- it writes a `core` variable, or a variable that a row of `match` names as state, clock, score, rounds or in `waits`, `plays` or `over`, or sends an event that a row of `match` names as `won_by`, `over` or `restart` (10.9),
- a script that holds the rules reads one of its variables, reads a shared variable it writes, starts by an event it sends, or uses a result of one of its functions,
- no script that the server can run is left in the mode, or
- the mode has `flow: "scripts"`, isn't a lobby (`social...`), and none of its scripts holds the rules by the points above: then nobody can say which one was to end the match.

A server SHOULD print its table (`--script-steps`), one line per step and output, so that an editor can check a map before anybody plays it. An input `*` in a line means that the step takes any input: it does nothing on this server, and the script runs all the same.

**What a writer cuts out.** The game's scripts and the maker's are cut together, by the same rules. A step stays in the server half unless it is certain that the server has nothing to do with it. It is certain when the step

1. only shows something: text, sound, light, material, animation, a line in the log;
2. only moves the player's own body in his own game (`R15SetPlayerVelocityNode`, `R15TeleportPlayerNode`), or is meant for the local player. A server has none;
3. is reached only with the answer "no" to "am I the server". `isserver and x` is no such answer: its "no" can also come from x;
4. switches or moves an object of which the map says that it is no zone, has no network id and no collision, and that no server half asks about;
5. sends an event, calls a function or writes a variable, list or blackboard that no server half listens to, has or reads. **All scripts of the map count**, again and again until nothing new comes in: a button that only arms another script's trap stays.

Whatever leads to a step that stays, stays too: conditions, waits, variables. Around a step that went, the thread goes on by exit 0. A script of which nothing stays isn't in the file.

**Where the writer can't decide, the step stays and the maker is told**, by script, node and reason. That is so when an object, an event, a function or a variable is named by something worked out while the script runs, when nothing is known about the object, and when the writer doesn't know the kind of step. The maker can answer "only for show" or "for the server". He is also told when a step that went takes time or leads to different places by its exits, when a kept step uses a result only a player's game has, and when something behind "am I the server" can only happen in a player's game, so that it will never happen. A raw node nobody can read puts its script into `missing` (10.8). Nothing is left out silently.

An act that can't work right now (player gone, team full) does nothing and goes on by exit 0, or by the exit the game has for failure. That is no fault.

**Exits of engine steps go by name.** The game leaves a step by an exit's name, and scripts number the names in any order. In a program the numbers are fixed: the writer MUST put each exit at the number the server's step expects for its name. The writer needs a table of them, a server none. `R15NetLocalPlayerNode` is always 0 `local`, 1 `notlocal`; a server always answers 1. "Am I the server" leaves by `server`, whatever its number in the script.

**The mark `"unasked": {"b": true}`** is an extra input of `R15NetPooledActorCreateNode`. The writer MUST set it when some way to the step passes neither "am I the server" with the answer yes nor `R15NetLocalPlayerNode` by the exit `local`. Then the server and the players' games would each make the object, so a server that knows the mark leaves the create out, logs one line and goes on by exit 0. **A reader that doesn't know the mark MUST NOT run the step**; the rule above for inputs the table doesn't list refuses it already. A function begins where its own script calls it. One its own script never calls counts as unasked, even if the caller in another script asks. A function called from both is judged by its own script's calls only.

**Messages behind some steps:**

| Step | Message the game knows | Where in Echo-RS |
|---|---|---|
| `R15NetChangeTeamNode` | `SNSLobbyEntrantTeamChanged` `[slot u64][new team u16][old u16][0 u32]` to everybody; `SR15NetUserAssignTeamResponse` to the player; `SNSLobbyOwnerState`. 0 blue, 1 orange, 2 spectator | `session.rs` `move_team`. Without the player asking: `restore_rejoiner`, `swap_teams`. A team has a size: 5 in Echo-RS, 8 if switched on |
| `R15DamageableRespawnNode` | (Breakables: scripts break them or bring them back 128 times a second at most, the rest is dropped.) `SR15NetDamageablePlayerRespawn` `[damageable u64][slot u32][0 u32]`, then `SR15NetDamageableHealthBroadcast`. Only for a dead player | `gear.rs` `due`. The player stands where he died until his own game moves him about 2 s later |
| Adding a player's points | `SR15NetReliableStatUpdate` `[slot, generation][JSON]`, entry `Points`. Arena only | `session.rs` `send_stats`, `stats.rs` |
| Placing an object | `SR15NetPhysicsSimStateEvent`; bits 4 to 7 of the object's record count up, and clients place it there at once | `props.rs` head, `go_home` |
| Taking an object away | The same; bits 0 to 3, the touch counter, go up by one | `props.rs` head |
| Holding the disc | The same for the disc, with its reset count moved past every client's | `session.rs` `bump_resets` |
| Score record, end of the match | `SR15NetReliablePostScoreUpdate`; `SR15NetTopAwardsMsg` | `session.rs` |
| `TeleportNode` on a player | `SR15NetGameplayTeleportPlayer`: `[user id u32][turn 4 f32][place 3 f32][size f32]` | `steps_players.rs` `place` |
| Giving one player a weapon | The player's equipment message, 56 bytes. His game writes it into his profile, so the server gives him his own back when the match is over. For everybody weapons go through `balance` | `steps_weapons.rs` |
| Holding back a respawn | None: `R15DamageableRespawnNode` with `hold` set leaves the player's own request unanswered until the step runs without it | `gear.rs` `script_hold` |

The last three are read in the game's program. No real game has been seen obeying them yet, so a maker shouldn't count on them.

### 10.6 Limits while running

**Units of work** follow the time things take, about 4 ns each on a PC of today. So a limit in units is a limit in time, and still gives the same result on every computer.

| | Units |
|---|---|
| A step looked at; a thread started | 5 each |
| An event handed to a script, and each start of it for this event, also when its `limit`, `actor` or `shouldexecute` says no | 2 each |
| Each 2 threads, or 4 cases, looked through | 1 |
| A value worked out | 1, and 2 more if it can't be worked out in a row with the step's other values |
| Operators that go through a text, `realtostring`; sine, arc cosine, arc tangent, power, rounding, inverse square root | 24 more, 60 more; 4 more |
| A question to the server | 4 more |
| An engine step: each 16 players or objects it looks through | 4 |
| What the map makes big, by what was really done: a triangle or cell of the walls looked at / an object that moves with another / a zone looked at | 2 / 10 / 1 |
| Finding a variable or function of another script | 30 |
| Calling a function: each 2 of its inputs and outputs | 1; to another script 12 |
| Sending an event, also by an engine step: each script that listens | 1 |

**Once the units are used up, nothing goes on**: not the step, not the value, not the next event. A step whose values were cut off does nothing and is looked at again next frame. So that the units mean time, a reader MUST NOT search anything whose length the file decides without counting it: the inputs of a function, a free thread, the starts for an event and the threads of a start are found directly.

| | Most | Then |
|---|---|---|
| Units per script and frame | 200,000 | The rest of its frame is dropped: one fault |
| Units per map and frame | 300,000 | The scripts after it wait for the next frame; one fault for the script that used most |
| **Units per map and second** | 18,000,000 | A map that has used up its second may do in a frame only what has grown since the last one; the rest as above. What isn't used is kept, up to one second's worth, so short peaks are free |
| Units per map and frame for handing out players' events | 25,000, of their own | The rest of these events is dropped and counted. No fault |
| Units per map and frame for queueing the server's own events: 2 each, and 1 for each script that listens | 300,000. They count for the second | The rest is dropped and counted. No fault |
| **Time on the host's clock per map and frame** | The host's choice, for example 4 ms | See below |
| Events waiting per script, from players and from the server each / calls out per script and frame | 256 / 16 | More are dropped and counted / the caller waits |
| Shared variables written per map and frame | 1,024 | The rest is dropped. No fault |
| **Events to each player per second** | 256, and 64 more for events sent at most 4 times in that second | The rest is dropped. No fault |
| The same event to the same players per second | 60, and 16 more at once | Not sent again. No fault: a player's game has just got it |

**Change few shared variables in a frame.** Up to the 1,024 above, each change goes to every player. A script that changed 900 of them in every frame cost each player about 720 KB a second, measured at 48 frames a second.

**A step that one of the server's limits drops is no fault.** It goes on by exit 0, and the log names script, step and node once. The game's own scripts repeat steps in every frame: the arena's rules send three events in each frame of the countdown before a launch, and the game's server runs them 60 times a second. Only too much work is a fault.

**But a script whose steps are dropped for 10 seconds without a pause of a quarter of a second is stopped**, as after ten faults. Events to players never count there, however many are dropped, so an honest map with many events in every frame goes on.

**Ten faults of one script within 60 seconds**: the server stops it and writes map, script, step and node to the log. If it isn't `optional`, the match ends without a winner and the players go to the lobby. Only that session is affected. A fault is forgotten after 60 seconds.

**The host's clock** is the second guard, for the case that an engine step costs more than its price says. The units stay the main one, since they give the same result on every computer. The interpreter has no clock of its own; every 64 steps, or after about 1,024 units of engine steps, it asks the host "is the time up?". If so, the scripts' work for this frame ends and goes on in the next. No script gets a fault, since the computer may just be busy. However often that happens, it never ends a match: only units do. The next frame goes on at the script where the time ran out, and events wait until every script has had its turn. The clock doesn't cut off the handing out of events. Between two questions up to 64 cheap engine steps can run, or one dear one, so a frame can go over by that much. A step whose length the map decides MUST tell the interpreter what it did (`Host::extra_work`).

**Players can't cause faults by sending much**, and they can't protect a script either. Handing out their events has its own units, and the number they can send is limited (section 7). But a thread such an event starts is the script's own work, and its faults count like all others, whatever players send at the same time. A maker whose script does so much for one event that a few of them stop it has written a script that is too slow; the log says where.

**Stack.** Loops and calls inside each other are the only thing for which the interpreter calls itself, at most 64 deep. A server SHOULD have 1 MB free where it runs scripts.

Everything a script needs is reserved when the session starts. An engine step MUST NOT wait for a file or the network. A reader has no unsafe code and never panics, since Echo-RS ends the whole server on a panic.

The stock arena's busiest second, the launch, has 180 events.

A stopped script hears no more events and costs nothing.

### 10.7 Operators

`OPERATORS.md` lists them with their inputs and results. An operator or an input of it that isn't there is `bad_script`. The game's palette has a few more names for the same operators; a writer uses those of the list.

- `int` has 32 bits with sign and wraps. `real` is a 32-bit float; the sums are done in 32 bits. Text has at most 63 bytes of UTF-8 and is cut there.
- `MinNumber` gives a if a < b, else b; `MaxNumber` a if a > b, else b. So with "not a number" in a, the result is b.
- `NumberToInteger` cuts. What doesn't fit, and "not a number", gives -2147483648, as the PC's processor does it.
- `SafeDivideNumbers` by zero gives a. `DivideNumbers` by zero gives infinity or "not a number".
- `realtostring`: `precision` digits after the point (6 if missing or negative, at most 9), filled up with spaces in front to `minimumcharacters`.

Sine, square root and arc cosine are the game's own, with tables, so that two hosts and the players get the same bits. All in 32-bit floats:

- **`InverseSqrtNumber`**: |x| at most 2^-23 gives the largest float. Else `y` = the float whose bits are `0x5f3759df - (bits(x) >> 1)` (shift with sign), then four times `y = y * (1.5 - x*0.5 * y * y)`.
- **`SineNumber`**: table `S[k]` = sin(k π / 199) for k = 0 to 199, rounded to six decimals. "Not a number" gives 0. `sign` = 1 if x > 0, else -1. `a` = the part of |x| / 2π after the point, times 2π. `half` = -1 if a > π, else 1. `a` = the part of a / π after the point, times π. `i` = whole part of a * 200 / π, at most 199; `step` has the bits `3c815386`; `f` = (a - i * step) / step. Result: (f * S[min(i+1, 199)] + (1 - f) * S[i]) * (half * sign).
- **`AcosExpression`**: below -1 the smallest float, above 1 the largest, "not a number" gives 0. Else `t` = atan(1 / InverseSqrt(1 - x²) / |x|); the result is t, or π - t for x below 0. `atan(z)`: table `A[k]` = atan((6k / 199)²), k = 0 to 199, six decimals; `s` = 1 / InverseSqrt(|z|); `i` = whole part of s * 200 / 6, at most 199. For i = 199: q = s² / 494, kept within 0 to 1, result (1 - q) * A[199] + q * π/2. Else `step` has the bits `3cf6feb7`, f = (s - i * step) / step, result (1 - f) * A[i] + f * A[i+1]. Negative z: the result negated.
- **Very large numbers**: "whole part" in these two means cut to 64 bits, of which the low 32 count, without sign; what doesn't fit into 64 bits gives 0. See `row_number` in `echo-script/src/ops.rs`.
- **`PowerNumber`**, `RoundNumber`: by repeated squaring, see `power` and `round` in the same file. An exponent or number of digits of -2147483648 counts as -1.

### 10.8 The game's own scripts, and scripts that are missing

A map made from a stock level has scripts of the game on it, some changed by the maker. Echo-RS doesn't have them. **So the file carries them, as graphs, in `programs`, like the maker's own.** There is no way that asks a host for a copy of the game, and none that hands compiled code to a server.

- The writer takes the map with everything that loads with it, the players' level too, cuts all scripts together (10.5) and writes each program once. The server half is what goes in; steps that only show something stay in the map.
- `from` says which script of the game a program is and whether the maker changed it. A reader needs it for "Nobody counts twice" (10.1) and for nothing else.
- Same map, same editor version: same bytes.

**`missing`.** Some scripts have no graph yet, or a graph with a node that can't be read. A script is in the file whole or not at all; half a script would do something nobody wrote. For each one that a server might need, the file has a row:

| Field | Holds |
|---|---|
| `script` | Its number |
| `targets` | The objects it sits on, at most 1,024 |
| `why` | `no_graph`: nothing of it can be read. `unread_step`: single nodes can't |
| `steps` | With `unread_step`: the nodes' numbers, at most 64 |
| `text` | One sentence for people: what won't work on a server. At most 1,000 characters |

**A writer tells the maker** before it writes the file: which script, on which objects, and what won't work. It never stops for this reason. If a rules script of a mode with `flow: "scripts"` is missing, it says that this mode can't be played on a server.

**The server** hosts the map, writes a warning with each row's `text` when it reads the file, and runs the rest. A call to a missing script goes on at once, its variables read 0. A row never names a script that is also in `run` for the same object (`twice`).

### 10.9 What a server may know of a match (`match/1`)

When a map's scripts run the match, they alone decide everything in it. A server still wants to know a few things: whose
win it is, for the awards; the score and the clock, for lists of running matches; and which objects nobody may take just
now. The section `match` tells it by the map's own variables and events. **All of it is optional, also the section.** A map
without it is played just the same: no score of it is listed, nobody gets awards for it, and every grab is granted.

A list with one row for each set of game types. The first field says for which; a mode can be in one row only.

| Field | Meaning |
|---|---|
| `gametypes` | the game types of `modes` this row is for; without it: all |
| `plays` | condition: goals count, and the time played runs. Without it: whenever `waits` doesn't hold |
| `waits` | condition: the match hasn't begun; players can still be moved between the teams |
| `over` | condition: the match is decided. The awards go out when it begins to hold |
| `score` | `{"blue": key, "orange": key}`: whole numbers. **With it the server treats the match as one with goals and points** |
| `clock` | key of the time left, in seconds (`real`) |
| `state` | key of a state that is passed on as it is |
| `rounds`, `rounds_played` | rounds won, `{"blue", "orange"}`, and played |
| `own_goals` | condition: a goal in one's own goal counts for the others |
| `rules_screen` | condition: whenever it begins to hold in a private match, the scripts hear the host's changes on the RULES screen again |
| `events.goal_for` | `{"blue", "orange"}`: events the server sends the scripts when that team scored. The scripts give the points |
| `events.won_by`, `events.over`, `events.restart` | events of the scripts: this team won, the match is decided, a new one begins |
| `locks` | objects that nobody may take for a while, see below |

A **condition** is a list of 1 to 8 tests, and all of them have to hold. A test compares one variable of `vars.streams`:

```json
{"key": "<variable>", "is": [2, 5]}          its value is one of these
{"key": "<variable>", "is_not": [0]}         its value is none of these
{"key": "<variable>", "unlike": "<other>"}   its value differs from another variable of the same type
```

Values are whole numbers, `true`/`false`, or 16 hex digits for a name. A variable that isn't the scripts' in this mode
counts as 0. For either-or, write the opposite with `is_not`, or let the script set one variable for it.

**Locking an object.** There are two ways, and either is enough.

1. *The game's own step.* `SetPhysicsPriorityNode` with a priority above 5 keeps every player from taking the disc or a
   loose object, 5 or less frees it. A player's hand has 5. The players' games keep to it by themselves, so this is the best
   way: nobody even sees himself grab it. It needs nothing in the file.
2. *A row in `locks`*: `{"object": "disc", "when": [tests]}`. `object` is `disc` or the `id` of a loose object. While `when`
   holds, the server grants nobody the object; letting go always works. For a lock of your own, let your script write a
   shared variable, for example `my_door_shut`, and name it here. `loose_after`, for the disc only: if this condition held just before the lock
   began, players may still take the disc until a script puts it somewhere or it is in a goal.

If the map can't be played right without its locks, put `match/1` in `requires`, else in `uses`. Files from before this
section keep working: for a match by the game's own rules scripts the server knows the answers.

```json
"match": [{
  "gametypes": ["echo_arena"],
  "locks": [{"object": "disc", "when": [{"key": "5c0f3a7be2d41960", "is_not": [2]}]}]
}]
```

## 11. Who decides what

| Thing | Decides | Late joiner gets | When the player leaves |
|---|---|---|---|
| Ids, handles | File, through the server | The whole answer | |
| Replicated variables | Server | All current values | |
| Match state, timers, score, winner | Built-in rules or scripts (`takes`), on the server | Through the variables | Goes on; scripts hear it |
| Variables inside a script | Each side its own | **Nothing**: his copy of the script begins anew | |
| Team | Player, or scripts with `takes: ["teams"]` | The roster | Slot is free again |
| Balance | Server | The block, before entering | |
| Goal | Server, from the disc's path | Score | Thrower gone: no player |
| Disc flying or held | The holder's client; server takes over | Current state | Server takes it, it flies on |
| Loose object | Last toucher's client, then the server | Current states | Server takes it |
| Zone, capture, payload presence | Server: zone and capture from body places the clients send, payload from their touch messages | Current values | Counts as out |
| Breakable | Server | Its variable | |
| Door: wall for shots | Server (`collision.objects`) | Its variable | |
| Shots, punches | Shooter's client claims; server checks shots and gives damage (as Echo-RS does) | | |
| Body movement, spawn place | Each client | Next states | Removed |
| Script parts for show | Each client | Nothing, unless a variable says it | |
| Client event, filter 13 | Relay | **Nothing: past events aren't repeated** | |

Two rules for makers follow. Whatever a late joiner must see belongs in a shared variable, not an event. Whatever decides a point belongs in a zone, goal or timer, not in a client event.

## 12. Finding the file, other versions

**Finding.** The host has a folder of `*.server.json`. At start, the server reads each and indexes it by its `clients[].level` hashes, never by the file name. Two files for one level: neither is used, and both are named in the log. A reload affects new sessions only; a running one keeps what it started with.

**Stock levels are protected.** Stock means every level the server has data of its own for, under its name and under `<name>_lowspec`. A file for one of them is refused with `stock_level`, unless the host switched on **this very file for this level**: by the file's SHA-256 in the host's own settings, for example `--stock-map mpl_arena_a=<sha256>`. A changed file needs switching on again. So a downloaded map can't take over the host's normal matches.

A session asks for a level: file found, it is used. Not found, but a stock level: as today. Neither: the server SHOULD refuse the session. Echo-RS goes on as before it knew these files: an unknown combat level runs on Dyson's data, an unknown arena on the stock arena's. That is meant for copies with the same networked objects.

A CDN can offer the files in a list with their SHA-256: Echo-RS loads them from the one the players' games use (`CDN.md`). There the list's SHA-256 is what `--stock-map` is for a host's own file.

**Players with another version of the map.** The stock game asks for ids with nothing but the level hash and tells no version. There is no way to see it from an unchanged client alone. What is possible: the writer puts a small script in the map that, once the level runs, sends one filter-5 event with `check.module` and `check.symbol`. The symbol is the name hash of the text `<net_fingerprint>/<map.version>`, so another version sends another symbol; a reader refuses a file where it isn't (`wrong_hash`). The server waits 20 s after the player joined: right symbol, fine; other symbol, "other version"; nothing, "unknown". The Quest game can't run a map's own scripts, so Quest players stay "unknown".

A writer MUST change `map.version` when a script changes: the fingerprint doesn't cover scripts.

The host chooses `warn` (default) or `remove` for "other version". "Unknown" is never removed. All this is against mix-ups, not cheating. For makers: a published change to the ids SHOULD get a new level name. Then the problem can't arise.

**Echo-RS doesn't do this yet.** It reads `check` and asks nobody. Its log names a player whose game doesn't finish loading the map, and `--loading-limit` removes him.

## 13. Refusals

A reader reports `<file>: <code> at <JSON pointer>: <sentence>`, up to 20 of them, and never crashes or partly loads a file. Check in this order: size, nesting and commas, JSON, `format`, `version`, `requires`, the 4 MiB of section 2, shape, references, fingerprint, collision, programs. A later group is checked only if the earlier ones are clean. Problems inside a program point to its row in `scripts.programs` and name script, step and node in the sentence.

| Code | When |
|---|---|
| `too_big` | Over a limit in section 2 that isn't about nesting or the numbers of `collision`. A list that is too long too |
| `not_json` | Broken JSON, bad UTF-8, a key twice, `NaN`, nested too deep |
| `not_this_format`, `newer_version` | `format`, `version` |
| `needs` | A capability in `requires` is missing; names it |
| `needs_step` | An engine step or input the server lacks (section 10.5) |
| `bad_value` | Missing field, wrong type, unknown word, out of range |
| `bad_ref` | A name, target or key that doesn't exist |
| `twice` | Handle, key, id or writer more than once; a rules script beside a built-in flow (section 10.1); a script both in `run` and `missing` for one object |
| `wrong_hash` | `level` isn't the hash of `name`, a `clients` row isn't this map's; fingerprint, `check` or a blob's sum differs |
| `stock_level` | A stock level, and the host hasn't switched this file on (section 12) |
| `bad_collision` | Section 9.2, and its counts out of range |
| `bad_script` | A program that breaks section 10.3: broken blob, a jump or value that doesn't exist, unknown operator, wrong input |

Warnings, not errors: unknown fields, a balance document the server doesn't know, an unknown `flow` with `instead`, a script left out, each row of `missing`.

## 14. Performance and trials

**Sizes**: the files of the game's six levels, with all their scripts and walls, have 1.1 to 2.8 MB.

**Loading** SHOULD happen once for all sessions of a map, and never in the way of a running match. Echo-RS checks each file when it finds it, and opens it again when the first session on it begins.

**The worst a script can do**: one script may use 200,000 units in a frame, by the 4 ns of a unit about 0.8 ms, and a whole map 300,000, about 1.2 ms. A script that goes over is stopped after ten such frames, and the match ends if it isn't `optional`. What takes longer than its units say ends at the host's clock and goes on in the next frame; that alone never ends a match. Goals and zones cost one test per disc or player: 12 players and 64 zones are 768 tiny tests, a few µs.

**Network**: nothing new.

**Trials**: the tests of `echo-script`: `hostile` (programs made to do harm), `damaged`, `replay` (recorded input and expected output, in `tests/data`).

## 15. Stock maps, field by field

### 15.1 Arena (`mpl_arena_a`), example `stock_arena.server.json`

| In Echo-RS's own data | Here |
|---|---|
| `ids_response_arena_4bbc.hex`: 21 ids, `a01b` to `a02f`, not in number order | `ids.levels[0]`. All in the example |
| Players' level: 27 handles from `0000` | `ids.levels[1]`, listed in full in the example |
| Entries 0, 19, 20 as disc effects, rules panel, match | `ids.targets` |
| `DISC_OBJECT_ID` | `ids.disc` |
| Start values: 56 and 23 variables | `vars.streams`, exact bits, all in the example |
| `goal.rs` boxes; `ZONE_CENTRE_MM`, 8 m and 55 m | `places.goals`, exact |
| `spawn_place` | `places.disc_spawns` |
| `arena_collision.bin`, `arena_solid_collision.bin` | One `collision` with `objects_pass` for the two bodies the disc flies through. Left out of the example for size |
| The match itself | `flow: "arena"`: the server's own rules |

The example asks only for ids and variables. Goals and disc spawns are in `uses`, since the built-in rules know the stock ones.

**Stays in the server:** throwing, catching, holding and flight of the disc; punches, stuns, blocks; names of goals and assists; stats, awards, XP; the announcer's timing; the private rules screen.

**Private arena:** Echo-RS sends the same 21 names with other handles (`001b` to `002f`) and the same variables with 43 other start values. A file has one list of handles, so with this example a private match uses the public ones, and `flow: "arena_private"` sets the 43 values.

### 15.2 Capture map: Dyson

| In Echo-RS's own data | Here |
|---|---|
| `combat_dyson_ids.hex`: 173 ids, `001b` to `00c7`; `_rep_s0.hex`: 316 variables | `ids`, `vars` (one stream) |
| `combat_dyson_reflex.txt`: 25 rows | `events.reflexes`, one to one |
| `combat_dyson_barriers.txt`, `_barrier_vars.txt`: 13 barriers | `places.breakables` with `slot`, `target`, `health`, `box`, `offset_z`, `key` |
| `combat_dyson_capture.txt`: sphere at (0, -0.0281, -0.4959), radius 5.8858; lock, convert, points | `places.capture` |
| Capture handle `ae`, game state `af`, gear `a5` to `aa`, match script | `ids.targets` `capture`, `game_state`, `gear`, `match` |
| 120 gear stations with 2 variables each, ability station `94` | `places.stations` |
| Waiting, pre-match, round, end | `flow: "combat_capture"` |

**Stays in the server:** weapons, damage, abilities; the layout of the capture messages and about 20 HUD variables; the lock on new players at 75 percent. Barrier boxes are carried as they are, but Echo-RS worked out their size from recorded hits. Combustion works the same way: 153 ids, 302 variables, no barriers, 14 reflexes.

### 15.3 Payload map: Gauss, with Fission's extras

| In Echo-RS's own data | Here |
|---|---|
| Gauss: 352 ids, `001b` to `017a`; 316 variables | `ids`, `vars` |
| Fission: 229 ids plus 8 for its last stage from `0100` | Two `ids.levels` |
| `combat_gauss_track.txt`, 181 points; flags `60`, `20`, `10` | `places.track.points`; `checkpoint`, `stop`, `end` |
| `_track_vars.txt`: variables at track points | `events.reflexes` with `{"track_point": n}`; the value before is the start value |
| `combat_gauss_reflex.txt`, 52 rows; 9 barriers | `events.reflexes`, `places.breakables` |
| Speed, attackers, roll-back, checkpoint time | `places.track` |
| Phases, 45 s round start, overtime | `flow: "combat_payload"` |

**Not in the file:** Gauss's doors and Fission's rising pillars are fixed handles in the server's built-in rules. On a custom map a script does such things, with their walls in `collision.objects`.

### 15.4 Social lobby

Ids (18, plus 38 for the christmas variant), its two sublevels (13 and 155 ids), 270 variables (some `versioned`), 11 barriers in a sublevel's space, about 27 loose objects with hulls, collision: all fit. Use `flow: "social"`. **Doesn't fit:** two variants of one level at the same time, the Fury, the basketball ring, the storm, orb teleports, the test range, the private terminal.

## 16. What makers can build

| Mode | Flow | Scripts |
|---|---|---|
| Moved goals | `arena` | none |
| Zone points | `arena` | `examples/programs/zone_counter.json` and `zone_wins.json`, once per team |
| Changed arena rules | `scripts` | the maker's version of the game's rules script |
| Infection | `scripts` | `examples/programs/infection.json` |
| King of the hill | `scripts` | `examples/koth_yard.server.json` |
| Capture the flag, races, damage zones, survival, elimination | `scripts` | the maker's |
| Gun game | `scripts` | `gun_game.json` in the examples of `echo-script` |

What a mode needs from the players' games and nobody has seen yet stands in section 18.

**What still can't be done:** more than two teams (scripts can switch on damage within a team, though); computer players; new weapons or movement rules, since those are the game itself; on Quest anything that needs the map's own script to show it.

## 17. What comes from game files

| Part | Origin | Contains |
|---|---|---|
| `ids` | Worked out from the level's network id table; for a changed stock map partly the game's own objects | Name hashes and numbers |
| `vars` | Echo-RS's stock ones are recorded traffic; for a custom map from its scripts | Hashes and start values |
| `places` | The maker's own, or positions from the stock level the map began from | Numbers |
| `collision` | **Triangles of the level's collision shapes.** For a map built on a stock level these are the game's shapes, rounded to centimetres | Geometry |
| `balance` | The maker's changes | Settings |
| `events` | Hashes from the game and from recordings | Hashes |
| `scripts.programs` without `from` | The maker's graphs | His rules |
| `scripts.programs` with `from` | **Graphs of the game's own scripts, server half, as the map's editor read them back**, with the maker's changes if he made any | The game's logic |

No textures, models, sounds or program code. Echo-RS already ships ids, recorded variables, balance blocks and collision of the stock maps in its repository. The graphs of the game's scripts are a new kind: whoever hosts or passes on such a file passes on a part of the game's logic. A host should know that. A map made from nothing but own parts has none of the game's geometry, but still the scripts of the players' level, unless the server leaves them out itself.

## 18. Not known yet

Needs a real client (C), a recording from the original server (R), a look into the game (G) or a decision (D).

| # | Question | How | Blocks |
|---|---|---|---|
| 1 | Does a client accept our ids and variables on a level it has never seen online, with **new objects on new handles**? Echo-RS's own rename for such levels is marked unconfirmed | C | Everything. **First test** |
| 2 | What else is in the names of variables that contain a handle? Echo-RS can work out one from another on the same level. For a new level or script the full name is needed | G, C | Breakables, stations and shared variables that belong to one object |
| 3 | Is a custom level's disc id really the low half of its hash? | C | Disc on custom arenas |
| 4 | Same ids on Quest, and does a Quest client take a PC list that has more names? | Compare exports, C | Quest |
| 5 | Can PC and Quest share a session, given different level hashes and object ids? | C, D | Shared play |
| 6 | Do the players' games show a payload on a path of a maker's own? | C | New payload paths |
| 7 | Does a client that runs its half of the script agree with the server's half? The game asks "am I the server"; a client should say no | C | Step C |
| 8 | From which stream does a custom script expect its variables? | C | Own variables |
| 9 | Do dead or phased players count in the original capture? Rounds to win, barrier sizes | R | Exactness |
| 10 | Does the check-in event arrive before 20 s on slow machines? | C | Version check |
| 11 | Does a game take a team change it didn't ask for, also to spectator and back, in the middle of a round? | C | Modes that change teams |
| 12 | What does a dead player's game do when its respawn isn't answered? | C | Elimination |
| 13 | Does a game obey the teleport message unasked, and outside the lobby? | C | Placing a player |
| 14 | Does a game take a weapon from the server in play? | C | Gun game |
| 15 | What do the missing scripts do for a match, and which unchanged ones do the built-in rules already cover? | G | What the maker is told; the list of 10.1 |

## 19. Decisions

| Decision | Why |
|---|---|
| JSON, not binary | A stranger's file must be readable by people. Size is fine |
| Handles fixed by the file, stock objects keep theirs | Variable names depend on them |
| **Real scripts, no state machines** | Whatever a maker can script today must run. A list of conditions and actions always ends somewhere |
| **The graph as a program, not WebAssembly** | Same reach, one small crate, errors that name the node, readable for a host. WebAssembly would still need every engine step. `language` leaves room for it |
| Only the server half travels | Smaller, fewer steps needed, and nobody needs the show part there |
| **In doubt a step stays, and the maker is told** | Leaving out server work breaks a mode without a word; a step too many costs a line in the log that names it |
| Steps by the game's names, checked one by one | No second table to keep, and a server can grow step by step |
| A script with a missing step is left out whole. The map runs on, unless that script held the rules | A script that runs in part is worse than one that doesn't run |
| Built-in flows stay, and answer the game's own requests | Stock play keeps its quality, and most modes only change a part |
| Whole pieces in `takes`, `part` on the variables | Two owners of one clock would fight |
| **The game's own scripts are in the file as graphs** | Echo-RS doesn't have them and needs everything it runs. The graph is interpreted, never compiled code, because that is safer |
| **A script we can't read is named, and the map still runs** | Makers aren't to be restricted |
| One blob for each program | An error points to one script, and the reader never holds everything unpacked |
| Only known messages behind steps | A step nobody has seen working would be a promise |
| **Units bound time: nothing is searched for free** | Else a file finds the search that isn't counted |
| The host's clock as a second guard, without faults | Prices of engine steps can be wrong; a busy computer isn't the script's mistake |
| Faults end one session, not the server; players can neither cause nor prevent them by sending | A bad map must not hurt others, a bad player not the match |
| No signature | Without a trusted list of makers it would promise too much. A map service can add it |
