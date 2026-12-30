# Use simpler models far away

You get: a map that runs faster. An object far away is drawn with fewer triangles, and up close it looks the same as before.

## Make the simpler models

1. Click the object.
2. In **Details**, open **Detail and Quest**.
3. Click **Make lower levels**. The bar now shows up to four levels, with the number of triangles in each.
4. Click a level to look at it up close.
5. To change where a level starts, drag the border in the bar or type a distance.

This changes every object in the map that uses the same model. One Undo takes it all back.

You can do this before or after you finish the lighting.

To go back, click **Use the game's levels**. On a model you imported, the button is **Remove lower levels**.

## Where it helps most

Choose **Window**, then **Check map**, and click **Size**. **The heaviest objects** shows where to start. Big models that you see
from far away gain the most.

## What can go wrong

- **There is only one level.** The model is already simple. The editor leaves out levels that would save almost nothing.
- **You see it change as you walk away.** Move the borders further out.
- **It has no effect on something that moves.** Things that move or belong to a script keep the game's own levels.
- **A game prop you place later has the old levels.** Click **Make lower levels** on it too.
- **The levels are gone after I imported the model again.** Make them again.

Nobody has watched an imported model change levels in a real match yet. Walk away from yours in the game and look for holes
or a jump in brightness.
