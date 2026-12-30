# Add triggers, hazards and launch tubes

You get: places in the map that do something when a player, the disc or a prop goes in.

## Make something happen when a player goes in

1. In the **Library**, click **Gameplay**.
2. Drag a **Trigger zone** into the map. It is an invisible box.
3. In **Details**, open **Zone**.
4. Under **When a player enters**, click **Pick what happens**.
5. Pick one from the list, then what it asks for, such as the object or the sound.
6. Click **Play** and go into the zone.

**When a player leaves** works the same way. **Add another** lets one zone do several things.

**Notices** says who sets the zone off: **Players**, or **Players and discs**. A disc counts as soon as its middle is in the zone. Nobody has
tried a zone for discs in a match yet.

You can pick from these:

- **Show an object**: it stays hidden until then.
- **Hide an object**
- **Open a door**: the object you pick slides up, and back down when the last player has left the zone.
- **Play a sound**
- **Show a message**: puts your text on a screen in your map. Place a screen first.
- **Give blue a point** and **Give orange a point**: these count only in the game mode **Zone points**.
- **Teleport the player**: click the spot in the map.
- **Start my own script**: see [Make your first script](first-script.md).

The editor makes a small script for this. On PC it just works. For Quest it needs Microsoft's script tools and Google's Android tools;
[Make your first script](first-script.md) says how to get them. Without those, the zone does nothing on Quest.

Nobody has tried these in the game yet. Try yours in a small map first.

## Add a door

In the **Library**, under **Gameplay**, drag a **Sliding door** into the map. It is a gate with a door in it. The door slides
up when a player comes within 4 m and shuts 3 seconds after the last one has left.

- To move it, select the gate and the door together. The zone around the door goes with it.
- To change what opens it, click the door. Under **Movement**, **Opens** has three choices: when somebody comes near, when the
  round starts, or when another object says so. The distance and the times stand below it.
- It opens for all players at once on a server that runs the map's own rules. On any other server it opens only in the game of
  the player who comes near.
- To open a door when a player goes in, use a **Trigger zone** and pick **Open a door**, as above. Any object of yours can be the door.

Nobody has seen the sliding door in the game yet.

## Make an object move along a path

1. Click the object.
2. In **Details**, open **Behaviour**, click **Add behaviour** and choose **Moves along a path**.
3. Two points appear in the map. Drag them to where the object should go.
4. Under **Movement**, add more points and set how long each part takes.

It moves back and forth from the start of the round, and stays solid on the way. This makes a small script, which needs
the script tools for Quest. Nobody has seen a path from this version in the game yet.

Rounds over 30 seconds aren't kept in step for players who join late.

## Add another zone

1. In the **Library**, choose **Gameplay**.
2. Drag in the zone you want.
3. Make it as big as you need with **Scale**, or type sizes in **Position and size**.
4. Set what it needs in **Details**. A mark in **Scene** shows an object that still needs something.

Used in the game's own levels:

- **Kill zone**: hurts players until they leave or die.
- **Teleport**: moves players to a spot you choose.
- **Checkpoint**: where a player comes back, copied from one of the game's levels.
- **Arena body zone** and **Combat body zone**: a player who goes in gets the body for that kind of map. The combat one is only
  offered on combat maps.
- **Capture point** and **Cart and track**: for combat maps.

New, and not tried in the game yet:

- **Respawn zone**: a player who goes in respawns.
- **Send-back zone**: moves a player who goes in back to a point you choose.
- **Disc reset zone**: puts the disc back in the middle.
- **Gravity for the disc and props**: click the disc or prop first, then add the zone.
- **Gravity for players**
- **Push zone**: pushes players one way.
- **Push path**: a chain of push zones. Click its points in the map, then press Enter. You can't move the points later, so
  delete the path and draw it again to change it.

Try each of these in a small map first.

## Launch tubes

**Launch tubes** adds the arena's ten tubes. **One launch tube** adds a single one. In a tube's **Details** you can move the
whole tube and change the path it sends players along. Nobody has tried a moved or changed tube in the game yet.

## What can go wrong

- **Nothing happens in a trigger zone.** Click it and look under **When a player enters**. If the list is empty, click **Pick what
  happens**. If it says the object was deleted, pick another one.
- **A player gets no point.** Set the game mode to **Zone points** in **Map settings**, **Game mode**.
- **A player comes back and leaves again at once.** The return point is inside the zone. Move it outside.
- **I can't see my zones.** Choose **View options** and turn on **Zones**.
- **A tile is grey.** Hover over it. The tip says why it can't be placed.
