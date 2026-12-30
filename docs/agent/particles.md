# Particle effects

Particle emitters: their fields, placing one, and editable copies of game effects.

## Particle effects

Every particle emitter is a `particle` entity, `fx:<object>.<card index>`, at its world position (object, attach
point and offset together). Its fields:

- `effect`: the game effect it plays, a label or a stem `0x<hex>` from `{"k":"catalog","domain":"effects"}`
  (each row: `effect`, `placed`, `levels`, `inputs`, `colour`, `draw`, `quest`). `effect_name` is its label.
- `offset`, `rot` (deg), `scale` (0.01..100), `ignore_attach_rot`, `keep_updating`. The attach point is the
  object's Particle effect card ("Attach to", kind `component`).
- `colour` (linear begin colour): a write solves the effect's ColorScale input (target / (base x SpawnColor),
  clamped to 0..8). `colour_from` says where it comes from (`override`, `effect`, `unknown`); `colour_end` is
  the effect's own. An effect with no base colour or no ColorScale input lists its emitters under `unreachable`
  with the code; a zero channel refuses `PARTICLE.COLOUR_CHANNEL_ZERO`.
- `tint`/`tint_alpha` (ColorScale), `rate_scale`, `life_scale`, `particle_scale`, `emitter_scale`: editable when
  the effect takes that input, else read-only `PARTICLE.NO_INPUT`.
- `param.<input>`: each input the effect takes or the emitter overrides, typed. `param.<input>: null` removes the
  override, back to the effect's own value (the card's "Reset to effect default").
- `draw`, `quest`, `preview` (`running`, or `fallback`: the viewport marks it with a glyph) are read-only.

Several fields in one set_fields are one undo step. Place one with the `particle_effect` create source,
`create {from:{particle_effect:{effect, on?}}, at}`, dropping it from the Library: a new object at `at`,
or with `on` a card on that object. `{"k":"catalog","domain":"effect_parts","effect"?}` lists the graphs,
textures and meshes the effects use, with `used_by`.

A game effect is shared by every emitter that plays it. `{"op":"effect.fork","from":"fx:<object>.<card>","apply_to":"one"}`
makes an editable copy under a new key and points emitters at it, one History step; `apply_to` is `"one"`, `"all"`
(every emitter of that effect) or a list of `fx:` ids, and `from` may be an effect stem `0x<hex>`. It returns
`{effect, id}`: edit the copy with set_fields on kind `effect_recipe` (fields `texture.<n>`, `graph.<n>`,
`default.<input>`).
