# Play setup, post-process, map picture, problems, map cost

Where Play starts the player, what changed since the last Play, the problems Check map lists, the level's post-process values, the map's picture and the map's size numbers.

## Play and problems
- `{"op":"play.start","from":"camera"}` sets where the next Play starts the player: `"default"` (the level's spawn points), `"camera"` (the viewport camera) or `"spawn"` with `"spawn":"<spawn point id>"`. Only that Play's copy of the level moves; the project and Export never change.
- `{"op":"play.changes"}`: what changed since the last Play that reached the game: objects added, removed, moved or changed (by name), the edits done and undone since, and what to check in game. `nothing_to_compare` before the first Play, and when the next Play would start the same map again.
- `{"k":"problems","intent":"play"}` (ec_read): the problems as Check map shows them: every preflight finding plus the import, export and bake reports, grouped blocking, warning, note, each with its objects and fix id (validate.fix applies it); `stops_start` says whether Play or Export would stop to ask.

## Post-process
- `{"op":"post.get"}` reads `state` (own, game_defaults, unreadable, no_level) and each exposure, tone-curve and bloom value with its range.
- A level on the game's defaults needs `{"op":"post.customize"}` first: it gets its own copy of those values (the picture does not change until one is edited). Refused when the level already has its own.
- `{"op":"post.set","field":"bloom_strength","value":<n>}` sets one value, one undo step: exposure, exposure_offset, tone_type (1 Custom, 2 Low contrast, 3 High contrast), curve_a..curve_w (Custom only), bloom_strength, bloom_exposure, bloom_spread, bloom_passes, exposure_gate (raw). A value outside its range is refused.

## Map picture and map cost
- Map info (title, author, version, description, tags) is kept beside the project, not in the level, so its edits make no undo step; save the project first (`E_UNAVAILABLE` until then). `find {"kind":"publish"}` returns one entity, `publish`: those fields, `auto_bump`, and read-only `last_exported`, `thumbnail` and `notes`. `{"op":"set_fields","id":"publish","fields":{"title":"Gauss Duel","version":"1.2.0","tags":"duel, small"}}` writes title, author, version, description, tags (comma separated) and `auto_bump` (true or false); a value over its limit (a title over 64 characters, more than 8 tags) is `E_FIELD_RANGE`.
- `{"op":"publish.thumbnail","from":"view"}` uses the viewport's camera as the game draws it; `{"op":"publish.thumbnail","file":"<full path to a .png>"}` copies a PNG (at most 2048 x 2048, 4 MB) beside the project. Every Export ships it as thumbnail.png.
- `{"k":"map_cost"}` (ec_read): the Map cost window's numbers: triangles and texture memory for PC and for Quest, each against the heaviest stock level of that platform, objects, draw calls, lights, scripts, the top objects by triangles, and `basis` (when and from what it was measured). A column with measured false says why in `missing`; `"refresh":true` measures again, and `measuring` is true until the new numbers land.
