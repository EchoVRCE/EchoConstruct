# Playbook: scripting

Script graphs: reading, authoring with graph ops in `ec_edit`, and why a stock script may be read-only.

## Graph basics
- A graph holds nodes, exec wires (exit k runs the next node), data wires (output to input port) and variables.
- Entry nodes: `OnStart`, `OnInitialize`, `OnEvent`.
- A graph runs only when attached to an object; attach match rules to the level host (the mode's networked rules actor).
- `DebugPrintNode` and value variants log `[DEBUGPRINT] <message>` at level `1 << loglevel`. Placed ones start at `loglevel` 1 (info): nevr drops debug (0). Lines land in `%LOCALAPPDATA%\nevr\echovr\logs\nevr-*.jsonl`, not `_local\r14logs`.
- Find node types and ports first: `ec_read {"reads":[{"k":"script","op":"catalog","query":"delay"},{"k":"script","op":"node_type","type":"DelayNode"}]}`. Never spell one from memory.

## Events
- An event's identity is its hash; most stock events have no name. Find them with `ec_read {"reads":[{"k":"script","op":"events","query":"score"}]}` (rows: hash, any name, raiser, listener count). An event port refuses a hash no row has (`E_EVENT_UNKNOWN`).
- Roles: request (`nevt_*`, asks the mode host to act: `nevt_force_end_round`), notify (sent by the mode), trigger/button/screen (sent by an object), project (minted in this map).
- `event.mint {name}` makes a project event (a taken name: `E_EXISTS`, with a free one). `{"k":"script","op":"event","event":"<name|0xhash>"}` lists its senders and listeners.
- A listened event needs a name, shipped or the project's (`event.mint`, a new trigger event name); a bare hash blocks Export (`SCR.EVENT.UNNAMED`). Saving under a new map name moves the attached graphs (one undo step).
- A graph-sent request's score effect is unmeasured: tell the user to test with Play.

## Authoring: the graph ops
In `ec_edit`, `"graphs":[{"graph":"<name>","create":true,"ops":[...]}]`; inside one the `graph.` prefix is optional (`ops` takes full names).
| Op | Does |
|---|---|
| `graph.create {graph}` | a new, empty graph |
| `graph.add_node {graph, type, at, lit, as}` | a node, with literal inputs |
| `graph.remove_nodes {graph, nodes}` / `graph.move_node {graph, node, at}` | remove or move nodes |
| `graph.connect_exec {graph, from, exit, to}` / `graph.disconnect_exec {graph, from, exit}` | exec wires |
| `graph.connect_data {graph, from, out, to, in}` / `graph.disconnect_port {graph, node, port}` | data wires; type-checked |
| `graph.set_literal {graph, node, port, value}` | an input's literal; symbol and event inputs take a name (events from `script events`) or `"0x<hash>"` |
| `graph.add_variable {graph, name, kind}` / `graph.remove_variable {graph, name}` | variables |
| `graph.set_node_variable {graph, node, variable}` / `graph.connect_variable {graph, variable, node, port}` | use a variable |
| `graph.add_event {graph, node}` / `graph.add_case {graph, node}` | another On Event listener row / Switch case exit |
| `graph.switch_exit {graph, node, index?, exit}` | the exit a Switch case (index) or the default (none) leaves by |
| `graph.remove_event {graph, node, index}` / `graph.remove_case {graph, node, index}` | remove a listener row / a Switch case (index from 0) |
| `graph.connect_play {graph, from, to, skip_on_fast_forward}` / `graph.disconnect_play {graph, from, to}` | a Play Timeline's link to a step (starting a thread there) |
| `graph.set_clip {graph, node, clip}` | a played step's whole timeline clip, in `script get_graph`'s full-detail shape (with curve keys); `null`: not a clip |
| `graph.set_delayinit {graph, node, wait}` | the node's Wait for delayed init checkbox |
| `graph.attach {graph, actor}` / `graph.detach {graph, actor}` | run it on an object |
| `graph.set_mode_rules {graph}` | an attached graph becomes the Custom mode's rules graph (not in a Stock mode) |
| `graph.open_stock {asset, graph}` | open a verified stock script as a graph |
| `graph.add_pattern {graph, pattern, params, at, as}` | a gamemode pattern in one step; proof status in `return:"full"` |
- `script patterns` lists patterns with params and proof; `$as.<k>` is a pattern's node k. Params: event a `script events` name or `"0x<hash>"`, team `blue|orange`, player `local|host`, item a catalogue id (`"rwd_..."` or `"0x<hash>"`), actor an object handle (unset is refused).
- Starter form (`graph.from_starter`), spec form (a whole graph by node keys) and a worked example: `ec_docs {"topics":["scripting_forms"]}`.

## Files and My patterns
| op | does |
|---|---|
| `graph.save_pattern {graph, title, nodes?}` | saves nodes (default: all) to My patterns; `graph.add_pattern` then takes `my:<title>` |
| `graph.export_file {graph, path, replace?}` | writes an `.ecgraph`, objects by name; refused for a graph holding or made from game script data (derived mark); `E_BUSY`, with how far it is, while the editor reads the game's files (up to minutes the first time on a PC) |
| `graph.import_file {graph, path, at?}` | inserts an `.ecgraph` with fresh ids; `unresolved` lists object names this map has none or several of |

Pasting game script nodes is never refused: the graph takes their mark in the same undo step, so Export and Save as my pattern refuse it.
