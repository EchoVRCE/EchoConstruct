# Scripting: reading, checking, editable scripts

How to read a graph back, check and tidy it, and which scripts you may edit. The authoring ops: `ec_docs {"topics":["scripting"]}`.

## Reading and checking
- `{"k":"script","op":"list_graphs"}`: your graphs and every stock script with its verdict and whether it is editable.
- `{"k":"script","op":"get_graph","graph":"<name>"}`: nodes, wires, variables and the compile verdict, paged by tokens.
- `{"k":"script","op":"check","graph":"<name>"}`: refusals and warnings. Refusals block Play and Export: fix them before you finish.
- Comment boxes are entities of kind `comment` (id `gc:<n>@<graph>`): `find {"kinds":["comment"]}` lists them; `set_fields {"id":"gc:4@round_timer","fields":{"Text":"Score","Collapsed":true}}` edits Text, X, Y, Width, Height and Collapsed in one undo step; `delete {"id":"gc:4@round_timer"}` removes one. Add with `graph.add_comment`.
- Nodes are entities of kind `node` (id `n:<graph>/<n>`, as graph ops return them): fields Graph, Type, X, Y. Align nodes with one `set_fields` over their ids, the agent choosing the value: `{"op":"set_fields","ids":["n:round_timer/3","n:round_timer/7"],"fields":{"Y":120}}` (one undo step).
- Duplicate nodes as the Script page's Duplicate does (wires among them come along, wires to other nodes do not): `{"op":"create","from":{"copy_of":["n:round_timer/3","n:round_timer/7"]},"at":[400,300]}`; `at` is the copy's top-left on the canvas, and without it the copy lands 40 right and down. The result's `added` holds the new node ids.
- A timeline clip node also has `Clip start` and `Clip end` (seconds) and `Keys <port>` for each curve: a list of `{frame, value, in, out}`. Set it whole (Linear and Ease are whole-list sets of `in`/`out`), or edit it in place: `{"op":"set_fields","id":"n:intro/12","fields":{"Keys alpha":{"append":[{"frame":15,"value":0.5}]}}}`, `{"Keys alpha":{"remove_at":[0]}}`. `in` and `out` default to the value; keys stay in frame order and a curve keeps one key at least.
- A game step a Play Timeline plays has `Clip`: `{"op":"set_fields","id":"n:intro/12","fields":{"Clip":true}}` is Make clip (a 0-1 s window at 30 fps, no curves) and `false` is Not a clip. On a step nothing plays yet, `Clip` is read-only until a Play Timeline's `Plays` lists it. A clip has `Animate <port>` for each number input: `{"Animate alpha":true}` is Animate, a flat two-key curve over the window at the port's literal, which the curve replaces; edit it after with `Keys alpha`. A wired port, or one reading a variable, is read-only there; `false` on an animated port is refused (Clip false drops every curve).
- A Play Timeline node has `Plays` and `Skip on fast-forward`, lists of node numbers on its graph (the wires to the clips it starts, and the ones skipped when the timeline is fast-forwarded): `{"op":"set_fields","id":"n:intro/2","fields":{"Plays":[12,14],"Skip on fast-forward":[14]}}`. A new wire is appended, as dragging one is; a node left out of `Plays` loses its wire.
- `script.refs` finds references across every graph of the level, as the Script page's Find references and Search scripts do: `{"op":"script.refs","event":"door_open"}` (an event's senders and listeners, stock components and shipped scripts marked `stock`), `{"op":"script.refs","graph":"g","variable":"score"}` (a variable's uses), `{"op":"script.refs","text":"respawn"}` (nodes whose title, event or text holds it). Each row is `{kind, graph, node, title, host, stock, detail}`; `host` names the object the graph runs on. Read it before renaming an event or variable. It changes nothing.

## Proof tiers and unchecked parts
- Every verdict carries `proof:{tier, unchecked:[[node, type, why, keys]], proven:[node]}`: a proven node's code matches the game's own scripts; an unchecked one has no proof.
- Unchecked parts export; Play and Export list them to the user; name them too.
- catalog rows have a `proof` column and catalog filters on proof proven or unchecked; `node_type` adds `proof` and `proven_forms`.
- `"guard":{"require_proof":"proven"}` rolls the edit back with `E_PROOF_GAP` and the gaps when any graph entry has an unchecked node.
- ec_edit `"proof":"summary"`: `tier`, `counts`, and only nodes it added or changed.
- A same-value set, or `graph.disconnect_port` on no wire, is a no-op: `warnings:["unchanged: ..."]`.
- `does not generate` or `has N accessors`: it names the node and ports.

## Which scripts are editable
- Your graphs: fully.
- Stock scripts: never edited in place. One opens as a graph (`graph.open_stock`) only when its lift is complete and the rebuilt script matches the game's; an edit or open on any other is refused with `E_SCRIPT_NOT_EDITABLE`. Asked why a script is read-only: `ec_read {"reads":[{"k":"script","op":"list_graphs"}]}` (1 call), then quote its row's verdict and reason.

## Check and tidy one graph
- `{"k":"graph_check","graph":"<graph id>"}` (ec_read) is the Script page's Check: issues that block the compile, warnings, and proof gaps (unchecked nodes) of one open graph.
- `{"op":"graph.auto_layout","graph":"<graph id>"}` arranges the graph as its Auto-arrange button does, one undo step. With `"nodes"` naming two or more nodes, only those move and every other node stays.
