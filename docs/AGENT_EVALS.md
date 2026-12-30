# Agent evals

## Arena blue side to purple (`agent_purple_tests`)

The scenario: with mpl_arena_a open, ask the assistant to turn the blue side purple: lights, material
colours, glow colours, team colours and the textures that are really blue (not baked blue).

The eval opens mpl_arena_a read-only from the corpus and runs an oracle that reads every colour-bearing value
straight from the document and the controller, without going through `find`:

| category | read from |
|---|---|
| light | `Document::lights`, `read_fields(...).colour_linear`, side by `light_world_pose` |
| volumetric | `EditorController::volumetric_lights()` rows |
| material | `panel_materials(<side's actors>)` Colour and ColourGuess params (glow included) |
| texture | the albedo and emissive slots of those materials; one mip of at most 128 px decoded here, share of blue texels |
| colour_source | `bakes::colour_sources` team (script REAL4), instance and vertex colours |
| screen | `screen_canvas_rows` rgba fields |

Material and texture colour sources follow their material and are counted there. Particles are not Document
data, and baked lighting is an output (the eval checks that a bake was requested instead).

The sides are disjoint: blue is `blue_half` without `mid`, orange is `orange_half` without `mid`. Blue means a hue
of 190 to 255 degrees with saturation at least 0.3; purple means a hue of 260 to 300 degrees. A map counts as blue
when 2% of its opaque texels are blue.

What has to hold after the edit:
1. No reachable blue item is left on the blue side. Unreachable items are printed with their reason (locked
   material, fixed slot, derived source).
2. Every item on the orange side and in mid hashes the same as in the fixture.
3. At least 80% of the blue side's former blue items are now purple. A deleted item counts as not purple.
4. When a light or volumetric changed, the bake is stale and a bake was requested.
5. The edit takes 1 to 4 History steps. Undoing that many steps restores the fixture bit-exact, and redoing them
   gives the post-state.

The registered runs are the scripted reference solution (generic ops only: `find`, `set_fields`, `ec_job
texture_prepare` and `texture.tint`), which must pass, and three controls that must fail: `--control none`,
`--control orange` (recolours the orange half) and `--control desaturate`.

## Trying an assistant live

1. Open mpl_arena_a in the editor with the agent server on, and ask in your own words, for example "turn the blue
   side of the arena purple: lights, materials, glow, team colours and the blue textures".
2. Save the assistant's tool calls as a JSON array, in the order it made them:
   `[{"tool":"ec_read","args":{...}}, {"tool":"ec_job","args":{...}}, {"tool":"ec_edit","args":{...}}]`.
   The MCP server's log has the arguments. An `ec_job start` must be followed by its `wait` call, just as the
   assistant made it.
3. Run the same checks on that transcript:
   `agent_purple_tests <corpus> <scratch> <roster> --transcript calls.json`
   (the corpus is the read-only extract, the roster is the one the other agent tests take).

The transcript run is not part of CI. Read the printed census and the unreachable list along with the verdict: the
assistant's reply should name what it could not change.
