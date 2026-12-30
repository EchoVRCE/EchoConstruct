# Find and replace, batch rename

Search names, then replace or rename in bulk, one undo step each. Changing a field on many objects is `set_fields` with a selector (example below).

## Search, replace, rename
- `{"k":"find.query","text":"crate","scope":"names"}` (ec_read): plain-text, any-case search over object, model, material and event names (`scope` all, names, models, materials or events; `max`). Each hit has the object's id and label, the field, whether find.replace can change it (else `why_not`), and hidden and locked tags: hidden and locked objects are included.
- `{"op":"find.replace","text":"crate","with":"box","scope":"names"}` replaces plain text (any case, no wildcards) in every object name, model name or material name find.query lists for `scope` (names, models or materials), hidden and locked objects included. Models and materials must already be in the level; a hit whose new name is not is skipped with a warning. Event names are find only.
- `{"op":"find.rename","ids":["$a","$b"],"name":"crate_##","start":1}` names `ids` in Scene list order, `##` replaced by the number from `start` (default 1), zero-padded to the number of #s; a name with no # gets the number after a space.

## Worked example: change a field on every crate, 2 calls
Call 1: `ec_read {"reads":[{"k":"scene","op":"find","where":{"name":"*crate*"},"count_only":true}]}` gives the count N.
Call 2: one `set_fields` op with a selector, `"ids":{"where":{"name":"*crate*"},"max":50}`, and `"guard":{"expect":{"changed":"<=N"}}`.
`where` also takes `"near"` and find's terms.

