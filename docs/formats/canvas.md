# UI canvas resources (`CUICanvasResourceWin10`)

This page describes the binary layout of the game's in-world UI canvas resources well enough to read them, edit
proven fields and write them back unchanged elsewhere. It is written for interoperability. No game data is
reproduced here, and the format belongs to its owners.

The reader and writer are in `src/codecs/ui_canvas.cpp` (the structural walk) and `src/codecs/ui_canvas_doc.cpp`
(the editing contract). `tests/ui_canvas_roundtrip_main.cpp` checks every claim on this page against the stock files
in the user's own install.

Status markers: **[P]** means proven on every stock file, through byte-exact round trip, a value oracle or an
ablation. **[I]** means inferred: it is consistent with the data, but no test pins what it means.

## 1. Where canvases are used

An actor's `CCanvasUICR` component names a canvas resource (`uiasset`). The engine renders the canvas into a
render target, and a `CTextureOverrideCR` on the same actor puts that target onto the screen mesh. Scripts address
elements by name: `SETTEXT2(actor, "canvasui", uiitemname, text)` and similar nodes. The element is the prim whose
name symbol equals the 64-bit symbol hash of `uiitemname`.

## 2. File layout

All integers are little-endian. A file is a 432-byte header followed by six tables. The tables are packed in a
fixed order, and each starts at its element alignment. Padding bytes are zero. **[P]**

| order | header descriptor | table | entry size | alignment |
|---|---|---|---|---|
| 1 | +80  | prims (`SUI2Primitive`) | 224 | 8 |
| 2 | +136 | behaviour infos, each followed later by its payload | 88 | 8 |
| 3 | +192 | named sprite rects: `u64 symbol; f32 quad[4]` | 24 | 8 |
| 4 | +256 | text offsets: `u32`, one pool offset per text prim | 4 | 4 |
| 5 | +312 | string pool (UTF-8, NUL-terminated runs) | 1 | 1 |
| 6 | +368 | pair map: `u64[3]` | 24 | 8 |

**Table descriptors.** A descriptor is 56 bytes, or 64 bytes for a map. It holds a data pointer at +0 (always 0 in
a file), the byte size at +8 (capacity × entry size), the capacity at +40 and the count at +48. **[P]**

**Behaviour block.** If there are any behaviour infos, all the infos come first. The payloads follow them, back to
back and unpadded, in info order. The next table then aligns as usual. **[P]**

**Other header fields.** +0 is a `u64` tag with four distinct stock values (one of them on 269 of the 277 files). It
is not the canvas's own id. +12 and +16 are the width and height in pixels **[I]**.

| offset | width | field | status |
|---|---|---|---|
| +8  | 4 | the number of root prims (parent -1) | P: 277 of 277 |
| +20 | 8 | authored width and height; the pixel size on 155 files | P (layout) |
| +28 | 4 | mode: 0, 2, 3 or 4. 3 and 4 are drawn in the world (`render::kCanvasModeWorld`, `kCanvasModeWorldRt`) | I |
| +32 | 4 | 0 on 273 files, 1 on 4 | unknown |
| +36 | 4 | 0 on 261 files, 2 on 16 (11 of the 16 have a pair map) | unknown |
| +40 | 4 | the number of prims of type 3, 4 and 8 | P: 277 of 277 |
| +44 | 4 | vertices: 4 for each panel and image, 4 for each byte of a text's capacity but the last | P on the 177 files holding only types 1, 2 and 3; 265 of 277 overall |
| +48 | 4 | indices: 1.5 times the vertices | P: 277 of 277 |
| +52 | 16 | four floats, 1.0 on every file | constant |
| +68 | 8 | two floats, 0.5 and 0.5 on 217 files | unknown |

Inside a descriptor, +28 is 1 and +32 is 32 on every table of every file. A table with entries reserves a multiple
of 32 of them (the string pool is also found exactly full); an empty table reserves 0. Every other header byte is 0
on every stock file. The counts and shares above come from a census of the 277 stock files; `w7_screens_tests`
re-derives the +8, +40, +44 and +48 rules against the install.

## 3. Prims (elements)

A prim is 224 bytes. A field is named only on the prim types where the table says so. All other bytes are carried
verbatim.

| offset | width | field | types | status |
|---|---|---|---|---|
| +0   | 8  | name symbol (the element name) | all | P |
| +8   | 4  | type: 1 text, 2 group, 3 sprite, 8 child canvas (4, 6 and 7 are carried) | all | P |
| +20  | 16 | resolved rect x0, y0, x1, y1 in canvas pixels; the game does not read it (it lays out from +36 and +52) | all | P |
| +36  | 16 | anchors x0, y0, x1, y1: fractions of the parent's rect | all | P |
| +52  | 16 | offsets x0, y0, x1, y1 in authored units: rect = parent + parent extent × anchors + offsets (UICANVAS6) | all | P |
| +76  | 8  | authored position; equals the offsets' x0, y0 on every stock prim | all | P |
| +84  | 8  | size; equals the rect's extent on every stock prim | all | P |
| +92  | 4  | parent prim index, -1 at a root | all | P |
| +96  | 4  | the prim's own index | all | P |
| +120 | 16 | RGBA colour | 1, 2, 3, 6, 8 | P |
| +136 | 8  | resource symbol: sprite texture, text font, or child canvas | 1, 2, 3, 8 | P |
| +144 | 16 | UV rect | 3 | P |
| +144 | 4  | text slot: index into the text-offset table | 1 | P |
| +148 | 4  | text capacity in pool bytes; the string ends at the first NUL | 1 | P |
| +156 | 8  | alignment x, y (0, 0.5 or 1) | 1 | I |
| +164 | 4  | font size in whole pixels | 1 | I |
| +176 | 16 | shadow RGBA | 1 | I |
| +196 | 4  | line height | 1 | I |

Every text-offset slot is read by exactly one text prim. **[P]**

Bytes no field names, by census of the 7904 stock prims: +100 is the number of children and +104 the prim's place
among its siblings, on every prim. +68 and +72 are two floats, 0.5 and 0.5 on most prims. On every one of the 1611
text prims +192, +196 (listed above as line height: it is the same value on all of them, so it is not one), +200 to
+215 (all ones) and +216 to +223 hold the same values; the shadow is one grey on 1567 of them. +12, +16, +108, +112
and, on text, +152, +168 and +172 are 0 on most prims and their meaning is unknown.

Layout: a root's parent rect is the whole canvas at its authored size (header +20, +24; the pixel size when those are
0). The authored units per canvas pixel scale the offsets against the pixel rects the editor shows. A move writes the
offsets (shifted by the change, so children follow) and keeps +76, +20 and +84 agreeing (`move_canvas_element`). **[P]**

## 4. Behaviours (interaction and animation bindings)

Behaviours are what make a canvas interactive. Pointer-interact behaviours make a prim a pressable button, a
state-control behaviour maps press and hover states to animations, and radio-button behaviours group prims.

**Info (88 bytes).**

| offset | width | field | status |
|---|---|---|---|
| +0  | 8  | type symbol | P |
| +8  | 8  | behaviour name; equals the type on most infos | P |
| +16 | 56 | payload descriptor: byte size +8, capacity +40, count +48, all three equal to the payload length | P |
| +72 | 4  | the prim it drives | P |

**Types.** Each type symbol is the 64-bit symbol hash of the class name that the engine registers for that
behaviour. The stock files use 32 types, and `ui_behaviour_types()` lists them. Examples are
`R15PointerInteractBehavior`, `R15PointerInteractStateControlBehavior`, `R15ElementAnimationBehavior`,
`RadioButtonBehavior`, `ScrollableListBehavior` and `FlipbookBehavior`. The test re-derives each hash from its
name. **[P]**

**Payload head.** A payload's first 8 bytes repeat the info's behaviour name. **[P]**

**Payload entry table.** A payload of 64 bytes or more on a framed type holds one table:

- a descriptor at +8: data pointer 0, byte size at +16, capacity at +48 and count at +56;
- the entries from +64, where 64 + count × stride equals the payload size.

| type | stride | entry contents | status |
|---|---|---|---|
| `R15ElementAnimationBehavior` | 112 | +0 is the animation name symbol (for example `on` or `idle`) | framing P on 2350 of 2422; the other sizes are carried |
| `R15PointerInteractStateControlBehavior` | 48 | state entries whose symbols name element animations | framing P; meanings I |
| `RadioButtonBehavior` | 16 | `u64` symbol of a member prim or behaviour, then `i64` -1 (resolved at load) | framing P; meanings I |

With a stride 8 bytes off, no stock payload frames. This is the ablation. The remaining payload bytes of every type
are carried verbatim.

## 5. Editing contract

`decode_canvas` returns a `CanvasDoc`. It keeps the whole original file and lists each element's proven fields as
absolute byte ranges into it. An element is named `0x` followed by 16 hex digits of its name symbol.

`set_field` writes only inside one of those ranges and refuses everything else:

- an unknown element or field, and the structural fields (type, index, text slot and capacity);
- a value of the wrong width;
- text that does not fit the element's reserved capacity;
- an element whose name is duplicated.

`encode_canvas` re-derives the file through the structural codec. It refuses, naming the first differing offset,
unless the result equals the edited bytes.

The law is `encode(decode(x)) == x` for every accepted file. It holds on all 277 stock canvases.

**Adding elements.** `add_canvas_element` appends a text, a panel or an image as a root prim that copies a stock
prim of the same type (its donor, from this canvas or another stock canvas), placed at the rect given. A project
stores the add as a canvas edit whose path is `+element`; the element's other edits apply to it once it is added.
A button copy takes every behaviour that drives its donor. An added text reserves 128 pool bytes.

**Moving elements.** `move_canvas_element` gives the field writes that put an element at a rect in canvas pixels:
its offsets are shifted, so its children follow.

**Written canvases (Wave 7).** A blank screen's canvas is written by the editor and holds nothing of a stock file.
The project stores one canvas edit, path `+authored`, whose value is the pixel size and the header mode
(`encode_authored_canvas`); `apply_canvas_edits_doc` then starts from `author_canvas` and never reads the stock
bytes. The header is: the common tag, the size as both pixel and authored size, the mode, the constants and the
counts of the table above; +32 and +36 are 0 and +68 is 0.5, 0.5. An element added with the donor
`kAuthoredDonor` is written the same way: a root prim with zero anchors, the rect as offsets, pivot 0.5, 0.5, white;
a text names the font 1582 of the 1611 stock texts name, size 48, centred, with the constants every stock text holds.
The unnamed and inferred bytes of such a text equal those of 988 stock text prims. A screen is emptied this way when this reader decodes both its stock canvas and the written one, and the stock header
matches the written one apart from the size, the mode, the pivot, the facing, the header tag and the +36 word
(`authored_like`). The tag and +36 are not understood, so they are copied from the stock canvas into the record's
kept form (40 bytes: the placed form, then the tag and +36), never chosen; the screen object that shows the canvas is
a copy of the stock one. A layout whose tag this reader does not decode keeps the hiding fallback.
Whether the game draws a written canvas has not been run in game.

**Hiding.** Hide writes alpha 0 on one element, Show writes back the stock alpha. A hidden element keeps its name,
so scripts that address it still find it. Where a canvas cannot be written (above), a blank screen is the stock
canvas with text `""` on every text element and alpha 0 on every element: the export then ships the stock file with
those edits, which differs from it only in the alpha and text bytes. New screen offers such a shape only if the
result keeps no whole aligned 4 KiB block of the stock file (`screen_edits::keeps_stock_block`), and its label says
"blank by hiding the game's screen".

**Draw order.** `+order` is an element's rank among the elements that share its parent (0 draws first). set_order
writes a rank for every element of the group that holds none, so the result is the ranks themselves, whatever order
the records were written in; an element that holds others keeps its place, with its subtree whole.

**Not supported.** You cannot remove prims, grow text beyond its capacity or edit behaviour payloads.

## 6. Text style, colour space and live values (census of the 277 stock canvases, 14 November)

- **Colour space.** A colour (+120) is stored as the display value the designer typed, not a linear one. Of the
  colour channels of text prims that are neither 0 nor 1, 2470 sit exactly on k/255 and 383 are short decimals
  (0.784, 0.3, 0.9875); none is the linear value of an 8-bit colour. Panels: 2392 on k/255, 313 decimals, 1 linear.
  The editor therefore shows and stores canvas colours as sRGB display values. What the game's GUI shader does with
  them is not read from data.
- **Font size (+164, u32).** The game reads a u16. 40 stock texts also set bit 17 (values 131096 to 131872); the
  editor keeps the upper half when it writes a size. Sizes in use: 8 to 400, most often 20, 16, 48, 30, 50, 60, 32.
- **Alignment (+156, 2 x f32).** 0, 0.5 or 1 on 1458 of 1611 texts; 0.65 and 0.6 also occur across.
- **Wrap (+152, u32, not a named field).** Non-zero: the game breaks the text at the box's width. The game never
  clips a text to its box.
- **Fonts.** Three font resources are named by stock texts (1582, 27 and 2 uses); 12 canvases use more than one.
- **Live values.** No canvas field binds a text to a value. 83 of 1611 stock texts are driven by a behaviour at
  all (7 behaviour types); the rest hold a placeholder ("000" 205 times, "00", "00:00", "00:00:00") that a script
  replaces by element name while the level runs. data/modes/published_values.tsv lists the networked values and
  the stock scripts that write them.
- **Own pictures.** An image prim names a texture by id (+136) with uv 0, 0, 1, 1 for the whole picture. The editor
  points it at a project texture ("tex/<file name>/<n>" of the map), which the export's texture stage ships.
