# Project: open, new map, templates, versions, Quest levels

Versions keep the project as it stands. Quest levels open the Quest build's maps.

## Open, new map, save as template: `ec_job` with the user's Approve
Each waits for the user's Approve on the agent card, as Play does; nothing happens before it. `start` answers `{"job":"approval:<n>","state":"awaiting_approval"}`; poll
`ec_job {"op":"status","job":"approval:<n>"}` until it names the started job, then poll that. One request waits per session:
a second gets `E_BUSY` naming the open question.
- Open a map: `ec_job {"op":"start","kind":"open_project","project":"<full path to Arena Two.emk2>"}`. Approve asks
  about unsaved changes first; Cancel there ends the job `cancelled`.
- A map that will not open (cut short or damaged) fails with an `error` that names the autosave beside it, when there
  is one. Ask for that with `"from":"autosave"` added to the same call.
  The autosave opens under the map's own path; the map file stays as it is until the user saves. No autosave beside
  the map: `E_PATH`.
- New map: `ec_job {"op":"start","kind":"new_project","name":"my_arena","from":"level:mpl_arena_a"}`. `from` is
  `starter:starter_arena` (goals, tubes, lights, first to 5), `starter:course`, `mine:<template name>`, `level:<game
  level>` or `blank:<key>`: `true_blank_arena` (the default, an open floor), `true_blank_combat`, `true_blank_social`,
  `true_blank_capture_point`, `true_blank_payload`, or `blank_arena` with walls and tubes. A game level's name is accepted, with a `notice`. At the first start the
  editor makes its blank and starter maps for a few minutes: until then those two answer `E_BUSY`; ask again in 30 s
  or start from a level.
- Save the open map as a template: `ec_job {"op":"start","kind":"save_template","name":"arena_base"}` (`name` defaults to
  the map's name). It writes a copy of the map as it is on screen; the open map is unchanged. A taken name gets a
  suffix: the done job's `result.template` is the name written, for `"from":"mine:<name>"`.

## When the open map changes
Every answer's `ver` is `{gen, ver, map}`: `map` is the open level's name and `gen` changes whenever a map is opened,
even the same one again. The first answer to a session after a change carries `map_changed`: ids and versions from
earlier answers may name other objects, so read again. Pass `if_gen` on `ec_read` or `ec_edit` to refuse instead
(`E_MAP_CHANGED`, nothing applied).

## Versions
- `{"op":"version.save","label":"before lights"}` keeps the project as it stands, unsaved edits included, as a version in the project folder's `.versions` (File > Versions). It needs a saved project; not an undo step, the document is unchanged.
- `{"k":"version.list"}` lists the versions newest first: file, label, kind (manual, export, before_restore), UTC time and bytes, with the space they use; `why_not` when versions are unavailable (an unsaved project). The user is asked first (`E_NEEDS_USER`: read again when `{"k":"asked"}` says done).
- `{"op":"version.restore","file":"<file from version.list>"}` opens that version as the project. The work as it stands is kept first as the version "Before restore"; the restored project reads unsaved until a Save. It is the only op in its call, without a `guard`.

## Quest levels: `quest.source.set`, `quest_levels`, `quest.level.open`

`{"op":"quest.source.set","path":"<Quest data folder>"}` sets the folder File > Open Quest Level opens levels from (the Quest game's Android packages; `corpus` defaults to the session's PC game files) and answers with the `quest_levels` read: each level with `pc_twin`, `pc_parent`, `mode`, `opens`, and the `reason` when it cannot open. `{"op":"quest.level.open","level":"<level>"}` opens one as the menu does: its files are converted on first use, then it opens like a game level. It answers `"state":"pending"`: the editor opens it on the next frame, asking first when the open map has unsaved changes. Then the `quest_levels` read's `open` gives `{level, state, message}` with state `opened`, `refused` (message says why) or `cancelled`, and `ec_status` shows the new map. Both run alone (not in a batch).

EVR-Runtime status and install: `ec_docs {"topics":["runtime"]}`.
`{"op":"quest.level.cancel"}` stops the Quest open converting in the background, as its progress window's Cancel does; the open map stays. It returns the `quest_levels` read, whose `open` then says cancelled; with no Quest open running it is `E_UNAVAILABLE`. While a level converts, the `quest_levels` read's `opening` shows the progress (textures done).

## Game mode setup progress: `game_hub`

The Game page walks a game mode through 8 steps: what to make, basics, teams and spawns, goals and objectives,
score and time, match flow and UI, logic, and a last "to check" list. `find {"kind":"game_hub"}` returns one entity,
`game_hub`, with two read-only numbers, the same ones the page header shows: `steps_done` (of 8) and `to_fix`, the
mode findings that are Blocking or Warning. Each finding counts in one step only. Nothing is edited through this
kind: make the fixes with `create`, the `mode.*` ops and `rules.set`, then read it again.

