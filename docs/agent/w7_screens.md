# Screens: a screen from a blank one

A map maker's own screen starts blank: the object is a copy of one of the game's screens, and its canvas is one the
editor writes by itself, of the same size, holding none of the game's screen data. It is then filled with text,
panels and images. Everything here is also on the Screen page.

## Make the screen

- `{"op":"create","at":[0,2,5],"from":{"screen":{"shape":"1024x512"}}}` is Library > Screens, Blank screen: a blank screen, with
  none of the game's screen content. Leave `shape` out for the widest. The Add menu makes its screen the same way.
- `{"op":"screen.new","at":[0,2,5],"blank":true,"shape":"1024x512"}` places a blank screen. `shape` is a canvas size
  in pixels, `"<width>x<height>"`. Ask for a shape that is not offered and the refusal `SCREEN.SHAPE` lists the ones
  that are; leave `shape` out and a blank screen takes the widest. `blank:false` keeps the game's content.
  `E_BUSY` with `retry_after` means the editor is still reading the game's levels: retry.
- The shapes offered are the sizes of the game's screens that stand in a level by themselves. Some take button
  presses (buttons can be added), the others are for text, panels and images. A shape whose label ends "blank by
  hiding the game's screen" could not be written by the editor: its blank screen is the game's canvas with every
  element hidden, and still carries that canvas's layout.

## Fill it

Elements are entities of kind `screen_element`: id the screen object, sub `"<canvas row>/<element>"`.

- Add: `{"op":"create","from":{"canvas_element":{"screen":"a:12","kind":"text","rect":[40,20,600,90],"name":"score","text":"0"}}}`.
  `kind` is `text`, `panel` or `image`; `rect` is x0, y0, x1, y1 in canvas pixels from the top left. The reply's
  `value.sub` addresses the new element.
- Edit: `{"op":"set_fields","id":"a:12","sub":"0/0x...","fields":{"text":"Round 2","colour":[1,0.6,0.1],"alpha":1,"x":40,"y":120,"w":560,"h":70}}`.
  `x`, `y` move the element, `w`, `h` resize it from its top left corner; a rect that leaves the canvas is moved or cut
  to fit. A text longer than the element's room is cut to fit, which is how the game would show it; `describe`
  returns what was stored.
- Hide and show: `"fields":{"hidden":true}`. A hidden element draws at alpha 0, keeps its name, place and text, and
  is still listed by `find`. `hidden:false` gives a game element back the game's alpha (1 for an added element).
  The game's own elements can only be hidden; elements you added can also be removed with `screen.reset`.
- `order` (read-only) is the element's place in the draw order: the file's order, added elements last.
- `from_game` (read-only) is true when the element's data was copied from the game's screen files: a stock element,
  a copied button, a game image. Text, panels and own images added to a blank screen are written by the editor
  and read false.
- `in_game` (read-only) is set only on an element of a screen made from Blank, and says such screens are new and not
  yet confirmed in the game. `screen.new` and `create {from:{screen}}` give the same note in `warnings` for a blank screen.
- `screen.layout {id, element, rect}` takes the name given at create or the stored `0x...` form.

## Text size, alignment and font

On a text element: `"fields":{"font_size":72,"align_x":0,"align_y":0.5,"font":"Game font 1"}`.

- `font_size` is in canvas pixels, 8 to 400 (the sizes the game's own texts use).
- `align_x`, `align_y` say where the text sits in its box: 0 left or top, 0.5 the middle, 1 right or bottom.
- `font` is one of the game's fonts, named "Game font 1" (the usual one) onwards; describe lists the choices.
- The game does not cut a text to its box: a text wider than its box runs past its edges.

## Your own picture

- Add: `{"op":"create","from":{"canvas_element":{"screen":"a:12","kind":"image","rect":[40,20,296,148],"file":"<full path to logo.png>"}}}`.
  `file` is a png, jpg, bmp, tga, tif, gif, hdr or dds on this computer. The picture is stored in the map as a
  project texture, so exported and published maps carry it; the same picture is stored once however often it is used.
- Replace: `"fields":{"image":"<full path to logo2.png>"}` on an image element. Its name, place, size, colour and alpha stay.
- `image` reads "Game image N" for one of the game's pictures and "Your own picture" for one the map holds.
- Tint and opacity are the element's `colour` and `alpha`.

## Show a live value

- An element you add keeps the name you gave it: `given_name` on its `screen_element` reads it back. A script's
  screen argument takes that name or the element's key, `actor:<nodeid>|<component>|score`; a name that is not on
  the screen is refused `GM.SCREEN.NO_TEXT`.
`{"k":"gamemode"}` lists each screen's `elements` (literals to pass) with `element_names` beside them, same order:
the name typed, the game's own name, or the key marked "(a key: this element has no name)".
A text element can show the blue score, the orange score or the round clock: add the value part with
`mode.part.add` and name the screen and the element, as the Screen page's "Show live value..." does.
