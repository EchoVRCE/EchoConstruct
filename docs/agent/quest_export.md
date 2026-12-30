# Quest export: targets, report, fixes

Exporting a map for the Quest headset as well as PC, as the Quest report's settings and buttons do. The Quest data folder and opening Quest levels are documented with `quest.source.set`.

## Export targets and the Quest report: `quest.targets.set`, `quest_report`, `quest.fix`
- `{"op":"quest.targets.set","targets":["pc","quest"],"headset_level":"<stock Quest level>"}` sets which levels Export writes and the stock level the headset pack replaces (empty: the map's own name), as the Quest report's settings do; saved with the project.
- Every Quest export also writes `content-<map>.zip`, checked before it takes its name, with `INSTALL.txt` beside it. With no `headset_level` an Arena map replaces `mpl_arena_a_lowspec` and a lobby `mpl_lobby_b2_lowspec`; a map with another game mode is its own level.
- The same settings are fields of the `quest` entity, next to its texture cap, world and keep_full_size: `{"op":"set_fields","kind":"quest","id":"quest","fields":{"pc_level":true,"quest_level":true,"headset_level":""}}` writes them and `find {kinds:["quest"]}` reads them. One of pc_level and quest_level stays on.
- `{"k":"quest_report"}`: the last Quest export's report (summary, counts, hard_stops, entries with their `fixes`).
- `{"op":"quest.fix","entry":3,"choice":"hide"}` applies one of an entry's fixes (`entry` is the entry's number in `quest_report`), as its button does (`asset` for replace_model, `cap` for texture_cap); one undo step; export again for a new report.

## Sounds, preflight, budget, probes, scripts
- Project sounds go to Quest as PCM in the map's own bank, one `QS.AUDIO.PROJECT_SOUND` entry each (unverified on a headset).
- A project sound id that clashes with a Quest game sound stops the Quest level (`QUEST.EMIT.SOUND_ID`). Fix: `sounds.regenerate_ids`, then export again.
- `quest_report`'s `preflight` lists what the next Quest export would stop on or warn about, before exporting.
- Does the map fit a headset? `{"k":"map_cost"}`: in `cost`, `quest.fit` says it in words, `quest.busiest_spot_triangles` is the heaviest place.
- The Quest budget column adds draws, instances, live lights, audio and probe bytes; these only warn. Textures over budget are fitted: plain surface textures are compressed more, then made smaller (never under 512 pixels), one `QS.BUDGET.TEXTURE_CAP` entry each and one `QS.BUDGET.FITTED` summary. Lightmaps, signs, screens and text are left alone. `keep_full_size` true turns this off.
- Reflection probes are written as in stock Quest levels: ASTC 8x8, light up to 6 (brighter lamps are cut there, `QS.F8.PROBE_CLIPPED`). The Quest game's shaders never read them, so nothing reflects on the headset. A texture override row naming the probe set forces its footprint; raw is `QS.F8.PROBE_RAW`. Opened back on PC, a non-8x8 probe set stays as exported.
- The map's own scripts and game mode rules graph go into the headset pack when Google's Android tools are installed (`w7_ndk`). A combat map exports for Quest with one warning: combat maps on Quest are not finished, and none has been tried on a headset yet. A script of the map whose build ran out of time stops the Quest export (`SCR.BUILD.TIMED_OUT`): export again. A game script in that case is reported as `QS.F4.SCRIPT_TIMED_OUT`.
- `quest.headset {action, level?}` asks the user to do what the Quest headset window does: `install` the open map, `restore` the original game or `get_game_data`. `{"k":"asked"}` tells how it went.
- No map from this version has run on a headset. Tell the user so when they export for Quest.
