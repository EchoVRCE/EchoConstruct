# Find: locating anything, by any field

One read finds things of every kind the editor shows, filtered by any field the editor shows for them. There are
no per-kind find reads: lights, glow volumes, materials, texture maps, cards in Details, screens, colour sources,
sound zones and visibility zones are all kinds of one registry. `describe` tells you which fields each kind has.

## describe

- `{"k":"describe"}` lists the kinds and `not_covered` (things the registry cannot enumerate yet, and why).
- `{"k":"describe","kind":"light"}` gives the field descriptors: `label`, `type` (number, bool, enum, colour,
  vec3, ref, text), `units`, `range`, `items` (enum labels), `editable`, `why_readonly`, `computed`.
  `fields_vary` means each entity carries more fields of its own (component cards, materials).
- `{"k":"describe","id":"a:12","sub":"Point Light"}` gives one entity's fields with their current values.

## find

`{"k":"find","kinds":[...],"where":{...},"filters":[...],"fields":[...],"max":100}`

- `kinds`: any of actor, component, light, particle, volumetric, material, texture_slot, screen_element,
  colour_source, sound_zone, vis_zone, collision. Omitted: all.
- `collision`: what the collision view lists and lets you select: the invisible collision slabs ("Collision slab 12") and the
  boxes and panels added, as `col:<n>`. `set_fields` takes pos, half_extents and blocks; `delete {ids:[...], confirm:true}` removes
  many in one undo step, and the export leaves them out.
- `where`: the scene selector (`region`, `box`, `within`, `intersects_box` (triangles), `names`, `kinds`, `material`, `ids` for given objects...). `material` searches every slot of an object. Kinds placed in the
  world without an object (lights, volumetric rows, zones) match only its `region`, `box` and `within`; other terms
  leave them out (`scope_note` says so). Objects' cards, materials, texture slots, screens and colour sources are in
  scope when their object is.
- `filters`: all must pass. `field` is a label (case-insensitive), a glob (`"glow*"`), or a typed wildcard:
  `"*colour*"` is every colour-typed field, `"*number*"` every number. A filter passes when any matching field
  passes. Ops: `eq`, `ne` (numbers, true/false, text, [x,y,z]), `lt`, `gt`, `between` [lo,hi], `contains` and
  `glob` (text; `*` and `?`, any case), and on colour fields `hue_between` [lo,hi] (degrees, lo > hi wraps through red), `near_colour` [r,g,b] sRGB or
  {srgb, tol_deg}, `sat_gt`. Colour terms on the same field test the same colour. Glow brighter than 1 is scaled to
  its peak first, so bright blue reads as blue.
- Texture slots carry computed fields: `pixels` (a colour field: a colour filter passes when at least
  `min_coverage`, default 0.02, of the real texels pass), `pixels.coverage` (the share passing this find's colour
  filter) and `pixels.mean_hue`. Pixels are the slot's current texture (imported or tinted included), decoded
  from a mip of at most 256 a side, only when a pixels field is
  filtered or asked for, after the cheaper filters; decodes run in parallel and are cached by the texture's content
  hash.
- `pixels`: `"budget"` (the default) decodes for at most 8 s, so an interactive find stays quick and a map not
  reached is `undecided`. `"wait"` decodes for up to 25 s: use it when the answer must be complete, as before
  recolouring the texture slots found. Either way the answer's `pixels` {mode, decoded, failed, left} says what
  this find decoded; `left` > 0 means the budget ran out, and repeating the find continues from the cache.
- `fields`: labels or patterns whose values each result should carry (`["*"]` for all). Filtered fields that
  passed are always included.

The answer: `results` [{kind, id, sub?, region?, pos?, values}], `unreachable` (matches nothing in the editor can
change, with `reason_code` and `why`; `hue_unknown` when its colour could not be read), `undecided` (a value that
could not be read, so the filter could not decide; reported rather than dropped), `counts` per kind,
`timing_ms` per kind, `pixels` when texture pixels were read, `total` (every match), `truncated` and `next_cursor` when `max` cut the page, `unmatched_fields` (a filter field no entity had:
usually a typo; check `describe`), and `bake_stale` (true after a light or volumetric change until a rebake; null
while unknown).

What an object is (`name`, `label`, `model`, `source`), its `shape`, physics and collision: the `shape` topic.

## Editing what you found

`set_fields {id|ids, sub?, fields:{label: value}}` edits any kind with `describe`'s labels and units; read-only
fields refuse with their reason. All values are checked first, and the edit is one undo step. A material with
`scope: "only_selected", props` gives those props their own copy. Texture pixels change by exporting the map,
editing the file, and reimporting it.

Particle emitters (kind `particle`): `ec_docs {"topics":["particles"]}`.

Paging, `summary`, `group_by` (`"source"`: mesh), `to_file`, `except`/`and`/`or`, set_fields by query and colour transforms
(`{"hue_to":deg}` and others): see the `bulk_edit` topic.

Colour units, shader labels and colour sources: `bulk_edit`. Task recipes for any map: `recipes`.
