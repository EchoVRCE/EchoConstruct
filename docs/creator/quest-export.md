# Export for Quest (beta)

You get: a lighter copy of your map on your own headset, and a way back to the original game.

**This is a beta.** Five maps from this version have run on a Quest 3, for a minute or more each. Only one was tried by hand, and no whole
match was played. Expect problems, and tell us what you find.

## What works and what doesn't

- **Arena and lobby maps** are what the beta is for. A copy of the Arena and the Christmas lobby ran on a Quest 3.
- **Scripts and game modes of your own**: a show map with scripts and a map with its own game mode ran there too.
- **Combat maps on Quest are not finished.** You can export one, and one has run on a headset so far. The PC version is not affected.
- **Some things look different.** Pictures that flow on PC stand still, and about 40 materials don't look like the PC version.
- **A map that is fine on PC can be too heavy for Quest.** The editor warns you when it can tell. It can't tell you the frame rate.

## What changes on Quest

Your map in the editor stays as it is. In the Quest copy:

- **Objects are joined.** Objects that stand still, share the same material and have finished lighting can become one big object. That
  gives the headset less to draw. Objects that move, run a script or can be grabbed stay separate.
- **Shapes you add one by one stay separate**, even if they look the same. Copies of one shape can be joined. So add a shape once,
  give it its material, and duplicate it.
- **Your own models** join only after their lighting is finished.
- **Detail is lower.** Many props lose their finest version. Walls and floors can look rougher up close.
- **Pictures are packed tighter.** Pictures that need too much memory get smaller. Screens don't. A sign made from an ordinary prop
  can get blurry. Tick **Keep full size pictures** to stop this, but then the map may not load.
- **Your own scripts come along.** That covers scripts you made, game modes with their own rules, and what happens when a player
  enters a trigger zone. New: tell us if something doesn't work.
- **Scripts need Google's Android tools.** If they are missing, Export asks once: get them, or export without scripts. Without scripts,
  things a script would hide can be seen, doors it would open stay closed, and **First to N** becomes a lead of N points.
- **Some steps don't exist in the Quest game.** Export names the script and the step first, and can make the map without that script.
- **Match rules** such as match time and number of rounds come along when your map loads in place of one of the game's levels. They
  then count for every arena match on that headset until you take the map off.
- **Changes to the game's own scripts** come along when the editor can rebuild the script. **Details** marks a value that can't "PC only".
- **A screen button you switched off** is off on Quest too, if you have the Android tools. A button with a new action does nothing there.
- **The game's scripts that Quest doesn't have** are left out. The report names what the map loses, such as a door that stays still.
- **Particle effects and decals** are left out.

To see what your map loses before you export, tick **Quest** in **Export**. A line such as "3 things stay on PC only" appears below.
Click it to see the list. **Good to know** in **Check map** and the last page of Export show it too.

To keep one object as it is, open **Detail and Quest** in its **Details** and turn on **Keep separate on Quest**. To leave it out,
turn off **Show on Quest**. Under **Detail on Quest** you can choose a simpler version.

## Get ready once

1. Get [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime) on the headset, version 1.0.0 or newer, and start Echo VR once with it.
   The editor doesn't install it. Headsets without it can't load your map: the old Quest pack for them is gone.
2. Turn on developer mode for your headset in the Meta app on your phone. Quit Echo VR on the headset.
3. Connect the headset to the PC with a USB cable. Unplug any phone.
4. Put the headset on and choose **Allow** when it asks about USB debugging.
5. In the editor, choose **File**, **Settings...**, **Game**. Beside **Quest files**, click **Set up...**, then **Get them from the
   headset...**. The window **Quest headset** opens.
6. If it asks for a small Google tool called adb, read Google's terms, accept them and click **Download from Google**.
7. Click **Get game data from headset**. This copies the Quest version of the game to your PC and takes a while.

## Export

1. Finish the lighting.
2. Click **Export**.
3. Under **Where will it run?**, tick **Quest**. You can leave **PC** ticked and make both at once.
4. Fix each line that stops the export. If the Quest game's files are missing, get them as above. If you already have a copy,
   choose its folder beside **Quest files** in **Settings**, **Game**.
5. Click **Export for Quest**. With both ticked, the button says **Export for PC and Quest**.
6. The last page lists what is different on Quest. Until you close the editor, **What changed for Quest** on the first page
   of Export opens that list again.

## Put it on the headset

1. On the last page of Export, click **Put it on my headset**.
2. Beside **Load on headset as**, choose how the map loads:
   - One of the game's levels, such as Arena. Every match in that level loads your map on this headset until you take it off.
   - **Its own level**. Nothing in the game changes, but only a server that asks for your map loads it.

   The editor suggests the level that fits your map's game mode: Arena for an arena map, the lobby for a lobby map.

   A copy of a lobby with its rooms works only in place of the lobby it was copied from. Other maps made of several levels need
   Google's Android tools, and only a server that asks for the map by its name loads them.
3. Click **Put on headset**. The editor exports the map first, then copies it to the headset.
4. Wait until it says "Your map is on the headset."
5. Unplug the headset and start Echo VR on it.

The game's own data isn't changed. The map goes into EVR-Runtime's folder. While it is on, EVR-Runtime doesn't fetch new posters and
cosmetics. The ones you have stay.

Every Export for Quest also saves the map as `content-<name>.zip`, the same file this button puts on the headset. The `INSTALL.txt` beside
it has the steps for doing it by hand. To send the map to friends, see [Share your map](share.md).

## Take it off

Do this before you play normally with others.

1. Quit Echo VR on the headset and connect it again.
2. Press Ctrl+K, type `quest headset` and open it.
3. Click **Take it off**.
4. Wait until it says "The headset has the original game again."

This also removes a map that an older EchoConstruct put on the headset. Your EVR-Runtime settings come back as they were.

## What can go wrong

- **The headset isn't found.** Put it on and look for the **Allow** question. Try another cable. Some only charge.
- **The cable came out halfway.** Connect it again and click **Put on headset** or **Take it off** once more.
- **It says the game was updated.** Get the game data from the headset again, then export again.
- **It says the headset is full.** Remove something else from the headset and try again.
- **The map is slow.** Open **Check map**, then **Size**. **The heaviest objects** shows where to start.
- **It says the headset doesn't have EVR-Runtime.** Get it from the link there, start Echo VR once, then try again.
- **The game doesn't start.** Start it a third time: after two failed starts EVR-Runtime leaves the map out. Then click **Take it off**.
- **The map doesn't load.** Click **Save the log** in **Quest headset** and look for the name of your map in it. The headset wrote this log, so
  don't post it in public. In [a report](issues-and-fixes.md#if-it-still-doesnt-work), copy only the lines about your map.
