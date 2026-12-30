# Bulk edit: queries, colour transforms, big answers

These forms work on any map and any kind. Region names differ per map: `{"k":"describe"}` lists them in `regions`.

## Scopes

`where` takes `region`, `box` {center, half}, `within` {center|around:"<id>", radius}, `inside:"<zone or object id>"`
(its box), `in_selection:true`, `component:"<card glob>"` (objects with that card), `id`, `name`, `kind`,
`material`, `not`, `any`. A region the map lacks refuses E_TARGET_UNKNOWN and names those it has.

Set operations compare whole entities (kind, id, sub). Each scope is `{kinds?, where?, filters?}`; `kinds` defaults
to the outer find's, the rest is its own:
- `except: scope`: drop what it matches.
- `and: [scope, ...]`: keep what every one matches.
- `or: [scope, ...]`: keep what any one matches.

`{"k":"find","where":{"within":{"around":"a:12","radius":15}},"filters":[{"field":"*colour*","op":"hue_between","value":[190,250]}],"except":{"filters":[{"field":"*colour*","op":"sat_gt","value":0.8}]}}`

## Big answers

`find` walks every match: `total` and `counts` are the whole answer even when `max` cuts the page.
- Paging: `truncated:true` comes with `next_cursor`; send it back as `cursor` with the same query.
- `summary:true`: no rows; `summary` {fields, hue_buckets (30 degree, `grey` below sat 0.1), regions,
  samples (3 per kind)}.
- `group_by:"value"` (or `"kind"`, `"region"`): `groups` [{field, value, count, kinds, ids (first 20)}], largest
  first; `groups_total`. Colours group by their exact linear value.
- `to_file:true`: the whole uncapped answer is written to the agent work folder; the reply gives `file`, `total`
  and `counts`. Read it instead of paging when you need every row.
- A level-wide find asking `fields:["*colour*"]` can run to hundreds of KB: size it with `summary` first, edit by
  query, and keep rows for the few you must inspect.

## set_fields by query

Instead of `ids`, give find's `where`, `filters`, `kinds`, `except`, `and`, `or`. Every match across kinds is
edited, in one op and one undo step:

`{"op":"set_fields","kinds":["light","volumetric","colour_source","material"],"where":{"box":{"center":[0,0,0],"half":[20,10,20]}},"filters":[{"field":"*colour*","op":"hue_between","value":[190,250]}],"fields":{"*colour*":{"hue_to":120,"only_hue":[190,250],"feather":12}},"dry_run":true}`

- `fields` keys may be patterns (`"*colour*"`, `"glow*"`): each entity gets its editable fields that match; a
  label it lacks is skipped, not refused.
- `dry_run:true` writes nothing and answers {would_change, counts per kind, skipped {reason: n}, samples
  [{kind, id, sub, before, after}]}. Without it the answer has `changed` and the same report.
- Each kind keeps its rules. Colour sources are edited at the `sub` find returned. A `shared_outside`
  material is skipped under scope `everywhere` (it would reach props outside the where) unless
  `include_shared:true`; scope `only_selected` with `props` works as with ids; with `where:{ids}` the ids are the props, so one call gives
  just those objects their own materials and shifts them: `{"op":"set_fields","kinds":["material"],"where":{"ids":["a:3","a:4"]},"scope":"only_selected","fields":{"*colour*":{"hue_shift":90}}}`. Unreachable and undecided matches
  are counted in `skipped`.

## Colour transforms

Any colour field takes, instead of `[r,g,b]`, an object computed per colour, so no colour maths is needed:
- `hue_to: deg`: set the hue, keep each colour's saturation and value.
- `hue_shift: deg`, `sat_scale: k`, `val_scale: k` (above 1 the extra brightness goes into the HDR peak).
- `multiply: [r,g,b]`: linear factors.
- `only_hue: [lo, hi]` (lo > hi wraps through red): only colours with that hue change; `feather: deg` fades the
  change out past the edges; `min_sat` (default 0.05) leaves greys alone.

Hue, saturation and value are the ones find reports. The result is stored in the field's own units, and an HDR
colour keeps its peak. Transforms work with `ids` too, and on cards in Details (`component`).

## Colour facts

- Colour fields hold linear RGB; light and glow colours may exceed 1 (HDR). find's `hue`, `sat`, `val` and `srgb`
  are sRGB HSV of the colour scaled to its peak.
- Colour labels vary by shader (`Glow colour`, `Glow color 2`, `Rim color`, `Tint`, ...): `*colour*` matches every
  colour-typed field whatever its label.
- Team colours set by scripts are `colour_source` rows (`sub` like `0:script_team`); their `note` says which props
  the change reaches. Their `colour` is stored as exactly the numbers you send (the game applies them as linear
  light; Details' swatch shows their sRGB, find's `srgb`). Writing back
  the `linear` numbers find or describe returned changes nothing. A channel above 1 is stored as given; a negative
  channel is refused. `alpha` is read-only.
- After a real run, a sample's `after` is the stored value read back; `requested` appears beside it only when
  that is not what you asked for.
- A colour found both inside and outside what you are changing (a shared material or texture) is usually
  neutral trim: `except` the untouched area. On two-sided maps (e.g. arena) the same colour on both halves is
  neutral; a team colour mirrors to the other team's hue.
