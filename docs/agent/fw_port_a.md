# Blockout shapes, grabbable surfaces, Play and Export without ray tracing

## Blockout shapes
GUI: Library > Shapes: Box, Ramp, Stairs, Cylinder, Wedge, Floor or Arch; Details' Blockout section
edits the selected shape (Shape, Size, Steps, Segments, Opening, Snap to grid, Reset size).
Agent: `create {"from":{"blockout":{"shape":"box","size":[4,1,4]}},"at":[x,y,z]}` places one;
`blockout.set {"id":"a:12","size":[8,1,4]}` regenerates it. Each change is one undo step, as in Details.
A shape is an editor-made mesh: it carries no game data, so it exports as your own content.

## Grabbable surfaces
GUI: View > Grabbable surfaces tints the level's collision: green can be grabbed, amber can only be pushed off,
red lets hands and players through. Details' Collision card shows Hands and offers Make grabbable or
Make not grabbable.
Agent: `surface.grab {"ids":"$walls","grabbable":true}` switches each object's collision to the stock setting that
differs only in grabbing, as one undo step; `describe` reports each object's `grab`.

## Play and Export without ray tracing
On a machine without ray tracing, or when a bake fails, Play and Export still run: the map ships with simple, even
lighting and the warning `BAKE.FALLBACK`. Finish lighting again (in Check map) retries the full bake;
the agent's equivalent is the `bake_final` job.
