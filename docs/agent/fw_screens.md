# Screens: shapes, placed screens and own pictures

New screen's shapes, the screens a level's start-up script places, and the pictures a map carries for its screens. The rest of the screens playbook: `ec_docs {"topics":["screens"]}`.

## Shapes
- `{"k":"screen_shapes"}` lists New screen's shapes as the page draws them: `shape` (what `screen.new`'s `shape` takes), `label`, `buttons` (buttons can be added), `new_shape` (a new shape, not tested in game yet), `offered` and, when not offered, `why`. `ready` is false until the stock-screen survey has finished.
- `screen.new {at, shape?, blank?, facing?}` takes a `shape` from that list. A shape whose name is not offered refuses `SCREEN.SHAPE` and lists the offered shapes and the ones not yet offered. Check map lists a screen made from a new shape as information.

## Screens a script places
- `{"k":"screen_places"}` lists each screen the file leaves unplaced that its start-up script places: `state` (`placed`, `reading`, `gate_off`, `follows_player`, `parent_missing`), the Screen page's `note` and, when `placed`, `at`, where the viewport draws it. On `reading`, read it again.

## Own pictures
- `{"k":"screen_pictures"}` lists the map's own pictures: `name` (what `screen.picture_remove` takes), `in_use` and `shown_on` (`{screen, element, row}`). An own picture is gated `screens.own_pictures`, so a map holding one is a use until it is checked in game.
- `screen.picture_remove {name}` (or `name:[...]`, or `unused:true`) removes pictures in one undo step. A picture a material or an object also uses is refused `SCREEN.PICTURE.IN_USE`, naming them, so no material is left without its texture. A picture still shown is taken off every screen showing it first; `SCREEN.PICTURE.NONE` when `unused:true` finds none.
