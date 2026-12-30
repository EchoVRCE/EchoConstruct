# Place and arrange things

You get: a map filled with objects, lined up the way you want and sorted into folders.

## Place something

1. In the **Library**, choose a kind: **Props**, **Shapes**, **Lights**, **Gameplay** and so on.
2. Drag a tile into the map. Or click the tile, then click in the map.
3. To place more of the same, hold Shift while you click in the map.
4. Press Esc to stop placing.

The search box in the Library finds a tile by its name. The star on a prop puts it first. Drag the Library's top edge up to see more tiles.

## Select

- Click an object to select it. Ctrl+click adds one or takes one away.
- Drag from an empty spot, or from an object that isn't selected, to draw a box around several.
- **Select all 3**, under the name in **Details**, selects every object like this one.
- Press Esc to select nothing.

## Move, turn and resize

1. Select one or more objects.
2. Choose **Move**, **Rotate** or **Scale** in the bar, or press W, E or R.
3. Drag the handles.

For exact numbers, open **Position and size** in **Details**:

- Type a number and press Enter. Sums work: `1.5+2`.
- `+2` adds to what is there. `*2` doubles it. To take 2 away, type `-=2`.
- Type `3 m` in a **Scale** box to make that side 3 metres long.
- With several objects selected, one number changes them all. "Mixed" means they have different values now.

**Snap** makes things move in even steps. Its button shows the step. The keys `[` and `]` make the step smaller or bigger.

## Copy

- **Duplicate**, or Ctrl+D, puts a copy in the same place. Drag it away. Press Ctrl+D again and the next copy goes the
  same step further.
- Hold Alt and drag a selected object to pull out a copy.
- For a row, a mirrored half or a random spread, choose **Arrange**, then **Row or grid...**, **Mirror...** or **Scatter...**. You see the
  copies before you make them. Press Enter to keep them, or Esc to stop.

**Arrange** also lines things up, spaces them out and drops them to the floor.

## Remove something

Select it and click **Delete** in the bar, or press the Delete key. Ctrl+Z brings it back.

## Undo a step

- **Undo** at the top, or Ctrl+Z, takes back the last step. **Redo** brings it back.
- The arrow beside **Undo** lists the last 100 steps. A click takes back that step and everything after it.
- For an older state of the map, choose **File**, **Versions...**.

## Change how something looks and acts

- **Look**: its colour and material. You can also drag a tile from **Materials** in the Library onto it.
- **Behaviour**: what it stops, whether players can climb it or pick it up, and what it does. Click **Add behaviour** to make it
  something players can grab, for example.
- **What it stops**, under **Behaviour**: choose who can't pass, such as everything but the blue team, or only shots. **More** has five
  switches, one for each group. On a game server, a wall that stops the disc always stops shots as well. **Everything but players** really
  lets players through now: export maps from before once more.
- **Moves with**, under **Position and size**: fix it to another object, so both move together.

## Keep the list tidy

1. Select the objects that belong together.
2. Press Ctrl+G and type a name for the new folder.
3. Click the folder to select everything in it.

The eye beside a name hides an object while you work. It stays in the map and in the game. The lock stops you from
changing it by accident.

**Save as my own piece...**, in **More**, keeps selected objects under **Mine** in the Library, so you can place them again in any
map. Your own models, pictures, sounds, lights and scripts come along. A few things can't be kept, such as changes to a screen.
The editor lists them before it saves.

## What can go wrong

- **I can't click an object.** It is hidden or locked. Click its eye or lock in **Scene**.
- **An object won't delete.** The game needs it, like some of the spawns. Move it instead.
- **Typing a number is refused.** The line under the box says which numbers work.
- **Players fall through it.** Under **Behaviour**, set **What it stops** to **Everything**.
- **One colour changed several objects.** They were all selected. Press Ctrl+Z, click just one and try again.
- **I got a copy when I wanted to turn the view.** Alt-drag copies when it starts on a selected object. Start it somewhere
  else to turn the view.
