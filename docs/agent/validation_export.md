# Playbook: validation and export

How to know a map is done, and how export and Play work over MCP.

## Validation
- Severities: Blocking (errors), Warning, Info. Any Blocking issue stops Export and Play.
- Every `ec_edit` returns `validate` (default `auto`: new errors and warnings for what you touched); `"validate":"full"` checks the whole level, `"none"` skips it.
- `"guard":{"max_new_errors":0}` rolls back a batch that adds errors, in the same call.
- `{"k":"validate","intent":"play"}` (or `export`) lists what Play or Export would stop on: each finding's severity, code, objects and `fix` id, and `green` when nothing blocks.
- `validate.fix {code, id?, intent?, fix?}` applies a finding's fix (`add_spawns`, `restore_kit`, `add_components`, `prop_collision`, `audio_distance`, `send_event`: a free trigger's Enter event sends a part's unsent event; `make_movable`: VAL.SCRIPT.TARGET's imported Static model that a script moves becomes movable, as `model.movable`, ids kept; its `alt_fix` `remove_script_node` deletes the node) as an ordinary edit: one undo step, and a dry run works. Visibility findings: `vis_make_always` (VIS.DYNAMIC_ESCAPES; its `alt_fix` `vis_tie_new_zone` adds the reachable area as a zone and ties the object to it) and `vis_switch_to_rules` (VIS.VACATED: its stock zones switch to Rules). A row with an `alt_fix` takes `fix: "<alt id>"` to apply that one instead.

| Code | Meaning | Fix |
|---|---|---|
| `VAL.SPAWN.TOO_FEW` | each team needs at least 5 spawns | create spawns |
| `VAL.COMPONENT.NEEDED` | an object lacks a component the game needs | `add_component` |
| `VAL.GOAL.MISSING`, `VAL.DISC.MISSING` | a mode object is gone | Undo |
| `VAL.CARRIED.STALE` (warning) | lighting is the original level's | a `bake_final` job |
| `SCR.*` | graph refusals | fix the graph |
| `LIGHT.*` | light setup | `light.set` |
| `AUDIO.*` (warning) | an ambient sound that is silent in game | `ambient_sound.set` |
- Not every code has a page; read the issue's sentence.
- Done means: no Blocking issues, and you name the warnings that remain.

## Export and Play (`ec_job`)
| Job | Writes | Needs |
|---|---|---|
| `export` | `<name>.kfclvl` in the project's output folder | the `jobs` scope |
| `export_into_game` | also copies into the game's maps folder | `jobs`, the Settings opt-in and the user's Approve click |
| `play`, `play_stage_only` | export, stage and launch (stage only: no launch) | the same |
- `bake_preview` and `bake_final` jobs run the editor's own bake; `import_model` imports a model file (`ec_docs {"topics":["materials_models"]}`).
- Installs return at once with `awaiting_approval`. Tell the user to click Approve in Agent Activity, then check `status` once. Never ask for an install the user didn't request.
- Unchecked script parts (nodes with no proof they run as the game's own scripts do) still export and play. `ec_job start` for `export`, `export_into_game`, `play` and `play_stage_only` returns `warnings:[{"code":"SCR.UNCHECKED_PARTS","unchecked":[[graph,node,type,why]]}]` (empty when none), the user's approval prompt lists the same parts, and a finished export or play has `result.unchecked`. Name them to the user every time.
- Export bakes Final first (out-of-date objects only). A failed bake writes nothing.
- A bake waits while another program holds the GPU: a running play or export's `status` then carries `gpu_wait` (who holds it). With `can_play_without_bake` set, `ec_job {"op":"play_without_bake","job":"j:<n>"}` ships the last bake without waiting.
- Name rule: lower case, starts with a letter, letters, digits and `_`, at most 63. A stock name replaces that level (the reply warns `PLAY.EXPORT.REPLACES_STOCK`; tell the user). `"stock":"copy"` gives the map a name of its own first (`map`, `copy_of` in the reply); the user saves the project. `"map":"<name>"` exports under another name; a map with scripts refuses that.
- Export writes PC Echo VR, plus Quest when the Quest level is on (topic `quest_export`), then the file for game servers. `result.server` has its `file`, or `why` there is none, and `notes` on what a server does differently: tell the user. With `file` in a running export's `status` only the server's file is still being made. Players need EVR-Runtime.

## Worked example: export for testing, 2 calls
1. `ec_job {"op":"start","kind":"export"}` gives a job id; it writes to the project folder only.
2. `ec_job {"op":"wait","job":"j:<n>"}` returns when done and streams progress (or start with `"wait":true`); its `result` names the file. Its `warnings` are every warning the user was shown (tell the user each one) and `log` is the last 40 of the job's `log_total` lines. `ec_job {"op":"log","job":"j:<n>","since":0}` shows all of them.
Only if the user asked to play it: `ec_job {"op":"start","kind":"play"}` returns `awaiting_approval`; say "Click Approve in Agent Activity to launch."
A play job's `script_trace` (`errors`, `lines` of `kind` error/context/load) is the game log's script lines, e.g. "Scriptnode can't find actor/component".

Mode requirements without a stock part: `ec_docs {"topics":["gamemode_parts"]}`.

