# Playbook: visibility zones

Visibility zones decide what the game skips drawing from where the player stands. Play and Export build the level's
culling from them. Everything the Culling zones panel and Details' Visibility section do is reachable here.

## What is there
- `ec_read {"reads":[{"k":"visibility"}]}` lists every zone: `id` (`vz:<hex>` for a user zone, `vz:stock:<volume>` for
  one the level shipped), `name`, `stock`, `mode`, `pos`, `half`. It also lists each object whose rule is not auto, and
  the sees overrides. Add `"zone":"vz:stock:0"` to get what that zone sees and why (`source`: stock, user, adjacent, default).
- `ec_read {"reads":[{"k":"visibility_from","point":[x,y,z]}]}` (or `"zone":"vz:..."`) says what the game draws from
  there, read from the culling the export ships: `in` (the zones), `drawn` of `of` objects, `culled` (first 100), `culled_hash`.
  `outside:true` means no zone holds the point, so the game draws nothing there.
- `zone.preview {display?, from?}` sets the viewport preview the user sees: `display` off, ghost or hide; `from` camera or a
  zone id. With no arguments it returns the setting. It is not an edit.
- `find {kinds:["vis_zone"]}` and `describe` show user zones and the stock zones that were edited. Any stock zone id from
  `visibility` works in `set_fields`.

## Zones
- `zone.add {box:{pos, half}}` adds a Rules zone over a box (metres, `half` is the half size). `zone.add {around, pad_m?}`
  fits the box around objects, 4 m padding by default, like Add zone with objects selected. `tie:true` also ties those
  objects to the new zone (Add area as zone and tie). `name` names it. It returns the new `vz:<hex>` in `added`.
- `set_fields {id:"vz:...", kind:"vis_zone", fields:{...}}` edits a zone. `name`, `mode` (`baked` for stock zones only,
  `rules`, `all_visible`), `pos`, `half`, and `sees`: `"<zone id>=see|hide|derived"`, comma separated (`derived` drops the
  override).
- `zone.pair {pairs:[[a, b], ...], state}` sets pairs both ways in one undo step: `hide`, `see` or `derived`. Hiding a zone the user
  drew hides the still objects wholly inside it, imports and shapes included, no tying needed. Where zones overlap, the one that
  sees wins. `zone.reset {id}` drops every choice made from one zone.
- `ec_job {"op":"start","kind":"vis_suggest"}` looks for walls between the zones the user drew. `result.hideable` lists pairs to pass to
  `zone.pair`; `result.open` lists hidden pairs where one zone looks into the other. Tell the user about those and keep their choice.
- `zone.delete {id}` deletes a zone. Objects tied only to it become always visible. A deleted stock zone comes back with
  undo.

## Object rules
`set_fields {id:"$crates", kind:"actor", fields:{visibility:"..."}}` takes:
- `auto`: unchanged stock objects keep the level's culling. New, changed and moving objects are always visible. A still object wholly
  inside a zone the user drew also goes when that zone is hidden. Objects a script may move, show or hide never do.
- `always`: never hidden, from anywhere.
- zone ids, comma separated (`"vz:00000000000000ab,vz:stock:3"`): drawn only from those zones and the zones that see them.

## Checks and fixes
- `ec_job {"op":"start","kind":"vis_check"}` plans the culling and runs the checks on a worker. `status` until `done`.
  The `result` has `shipped` (built, all_visible, stock) and `findings` (code, message, suggestion, fix, zones, actors,
  witness).
- Until the next edit, the findings also appear in `ec_read {"reads":[{"k":"validate","intent":"export"}]}` with their fix ids.
  `validate.fix {code, id?, intent?, fix?}` applies one as one undo step, exactly like the button in Check map.
- Codes: VIS.DYNAMIC_ESCAPES (a moving object tied to zones it can leave: fixes `vis_make_always`, `vis_tie_new_zone`;
  reachable space no zone covers: `vis_add_zone`), VIS.TIE_WITNESS (a tied object can be seen from outside its zones:
  `vis_see_zone`), VIS.HIDE_WITNESS (a hide override hides something visible: `vis_reset_sees`), VIS.HIDE_OPEN (a hidden pair with
  an open doorway between them, found without a check run; cracks are not: `vis_see_zone`), VIS.VACATED (a stock
  zone's culling was opened up: `vis_switch_to_rules`), VIS.ALL_VISIBLE (the level ships with no culling, and why).

## Example
Tie a new side room's props to a zone around them, check, apply the first fix:
1. `ec_edit {"label":"Side room zone","ops":[{"op":"zone.add","around":{"where":{"name":"room_*"}},"tie":true,"name":"Side room"}]}`
2. `ec_job {"op":"start","kind":"vis_check"}`, then `status` until `done`.
3. `validate.fix` with a finding's `code` and `fix`, if the result lists any. `undo` takes back any step.
