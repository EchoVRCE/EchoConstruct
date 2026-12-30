# Playbook: screens and UI

Screens are stock canvases placed in the world, on any map. The agent can list them, add new ones, add and lay out elements, give buttons actions, show live values and link screens into menus.

## What exists
- There are no new widget types: text, panel, image and copies of stock buttons, on copies of stock canvases.
- Element names matter: scripts and parts find elements by name.
- A button's event is a real event: listen to it in a graph with an `OnEvent` node (`ec_docs {"topics":["scripting"]}`).

## Read
- A placed screen is an ordinary object: `place`, `pose`, `mirror`, `copy_of` and `set_fields` on its card work.
- `{"k":"screens"}` lists every screen object and its scripts. A script reads `editable` only once its lift was proven; otherwise "script not editable" with the reason (or `pending`). Don't offer to change a script that is not editable.
- `{"k":"catalog","domain":"screens"}` lists the screen kinds the templates place.
- `{"k":"screen_elements","id":"a:<screen>"}` lists each element's text, cap and colour, and `bound_by`: the mode parts bound to it.

## Edit
- `screen.new {at, shape?, blank?, facing?}` copies a stock screen of that shape (`"<width>x<height>"`, from `screen_shapes`); with no shape, the widest offered one. `blank:true` empties it. `E_BUSY` while the stock-screen survey runs: retry. Shapes, screens a script places and the map's own pictures: `ec_docs {"topics":["fw_screens"]}`.
- `screen.add_library {canvas:"0x<16 hex>", at:[x,y,z]}` is the Screen page's Add to this level, for a library screen this map lacks: it copies an actor that shows `canvas`, with its model and scripts, from a stock level (this one first, else any roster level) to `at` in one undo step; export ships what it needs from that level. `E_BUSY {retry_after}` while it finds the level: retry then.
- `screen.add {id, kind:text|panel|image, rect, name?, text?, colour?, texture?, donor?, stock_button?}` or `{id, elements:[...]}` adds elements in one undo step; rect is canvas px `[x0,y0,x1,y1]`; returns the names. Added texts hold 128 bytes. `stock_button:true` copies a stock button no script of this level answers.
- `screen.set_field {id, element, field:"text"|"colour"|"opacity", value, row?}` edits one element; text past its cap is `E_RANGE`.
- `screen.layout {id, element, rect}` moves an element (children follow); outside the canvas is `E_RANGE`.
- `screen.button {id, element, action}`: `default`, `disable`, `redirect` (`from`, `event`), `replace` (`like`: another button), `copy`, `unique`, `share`.
- The same through the generic ops: `create {"from":{"canvas_element":{"screen":"a:12","kind":"text","rect":[40,20,600,90],"name":"score","text":"0"}}}` adds one element (no `at`); its result's `value.sub` is the element's `screen_element` sub. A button's When pressed is the `screen_element` field `when_pressed` (`default`, `disable`, `redirect`, `replace`), with `redirect_from` / `redirect_to` (events `0x<16 hex>`) and `like`: `{"op":"set_fields","id":"a:12","sub":"0/btn_start","fields":{"when_pressed":"redirect","redirect_from":"0x...","redirect_to":"0x..."}}`.
- `screen.reset {id, element, row?, remove?}` is Reset to stock for that element's edits; `remove:true` is Remove element.

## Live values
- `{"k":"gamemode"}` `values` lists what a screen may show on the family (published values the stock rules write, plus the mode's own values) and the pattern for each.
- Bind one: `mode.part.add {pattern:"value_text"|"value_clock", args:{value:"<key>"|"own:<name>", screen:"<screens[].elements item>"}}`, then `mode.build`. The part writes only when the value changes (and every 8th tick). `value_clock` writes m:ss.
- Refusals: GM.PART.VALUE_UNKNOWN (not offered), `_CLASS`, `_FAMILY`, GM.PART.VALUE_CAP (the element's cap is too short: 11 for an int, 6 for a clock). GM.PART.VALUE_OWN_UNWRITTEN warns for an own value nothing writes.
- Listed but not offered until settled in game: countdown, round_number, overtime.

## Scoreboards and menus
- `mode.scoreboard {screen}` (Make scoreboard) adds score and clock texts bound to the mode's score and clock parts; a page it can't fit, or one several screens share, is refused with nothing changed. It survives save and reopen.
- `mode.menu {screens, next?, back?}` (Make menu) turns two or more pressable screens into pages, in order, linked by Next and Back buttons and `button_show_screen` parts; one undo step, a re-run adds nothing. Build the mode afterwards. Presses run on the pressing player's headset only.

## Limits
- Stock screens that are built by the game at runtime are not drawn in the editor.
- Two same-named elements on one canvas: unverified in game.

## Worked example: a new screen with a live score, 4 calls
```json
ec_edit {"label":"Score screen","ops":[{"op":"screen.new","at":[0,2,6],"blank":true}]}
ec_read {"reads":[{"k":"screens"}]}
ec_edit {"ops":[{"op":"screen.add","id":"a:<new screen>","kind":"text","rect":[40,40,400,120],"name":"blue_val","text":"0"}]}
ec_read {"reads":[{"k":"gamemode"}]}
ec_edit {"ops":[{"op":"mode.part.add","pattern":"value_text","args":{"value":"blue_score","screen":"<screens[].elements item for blue_val>"}},{"op":"mode.build"}],"guard":{"max_new_errors":0}}
```
