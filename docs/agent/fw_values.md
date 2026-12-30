# Values a screen can show

- `ec_read {"reads":[{"k":"values"}]}`: every value a screen may show on the mode's family. Published rows come first,
  offered or not; a row that is not offered carries `why`. Own values follow as `own:<name>`. Each row has `key`, `label`, `origin`, `class`, `format`, `hash`,
  `offered` and `pattern`, the part that shows it (`value_text`, `value_clock` m:ss or `value_seconds` whole seconds).
- `mode.own_value.add {name, kind:"int"|"real"}` declares an own value, as Gamemode > Match flow & UI > Own values >
  Add value... does. Refusals: `GM.OWN.NAME` (not 1 to 40 lower-case letters, digits or _, or the game's own name for a
  published value), `GM.OWN.DUPLICATE`.
- `mode.own_value.remove {name}` removes one. `GM.OWN.IN_USE` names the parts that still use it.
- Show a value with `mode.part.add {pattern:<the row's pattern>, args:{value:<key>, screen:<element>}}`. A row that is
  not offered is refused at build (`GM.PART.VALUE_UNKNOWN`).
