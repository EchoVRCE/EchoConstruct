# Known limits

What doesn't work, what nobody has tried, and what you should never do.

## Not tried in the game yet

These are finished in the editor and you can use them. Nobody has seen them work in a real match. The editor marks most of
them "Not tested in game yet". Try them in a small map before you build around them, and tell us what happens.

- **Play**: not watched with the real game in this version. It worked in 0.2.1. Three maps were played in the real game by map file.
- **Zones**: respawn, send back, disc reset, gravity, push zones and push paths. Also what you pick for when a player enters a zone.
- **Visibility zones** that you made yourself.
- **Launch tubes**: a tube you moved, or one with a changed path.
- **Things that move**: the sliding door from the Library, and objects that move along a path.
- **Rule pieces**: music at the start, and pieces that play a sound, teleport a player, switch an object on or off, reset the
  disc, switch scoring on or off, or hand out a loadout.
- **Screens**: your own pictures, some screen shapes, and the countdown, round number and overtime.
- **Loops** in your own scripts.
- **Simpler models far away** on models you import.
- **Your own version of an outfit.** The game may ignore it.
- **Many script nodes** that are new in this version.

Not tried at all yet:

- **Play** and **Export** on a PC without a ray tracing card.
- Maps and settings from a real 0.2.1. Make a copy of a map before you open it here.

## Quest

- Quest is a beta. Five maps from this version have run on a Quest 3, for a minute or more each: a copy of the Arena, a show map with
  scripts, a map with its own game mode, a combat map and the Christmas lobby. Only one was tried by hand, and no whole match was played.
- Pictures that flow on PC stand still on Quest. About 40 materials look different from the PC version.
- Particle effects and wall pictures are left out.
- Combat maps on Quest are not finished. One has run on a headset so far.
- Your own scripts come along, but they need Google's Android tools. New: tell us if something doesn't work.
- If you open an exported map (`.kfclvl`) that has scripts of its own and export it for Quest, those scripts are left out and the map can run
  less smoothly on the headset. Export for Quest from the project (`.emk2`) instead.
- A script with a step the Quest game doesn't have is left out. The editor names the script and the step.
- Some of the game's scripts don't exist on Quest. They are left out too, and the editor names what the map loses.
- **First to N** means a lead of N in a Quest map without scripts.
- Shapes you add one by one stay separate, even if they look the same. Copies of one shape can be joined. So add a shape once and
  duplicate it.
- Joining objects costs detail. Many props lose their finest version.
- Some big maps still draw too much for a headset. The editor warns you.
- The editor can't tell you the frame rate on a headset.

## Playing with others

- Tested over the internet with two PC players on a custom lobby and a custom arena; bigger matches haven't been tested yet. Test your map
  on two PCs.
- Every player needs [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime/releases) and the same version of the map. Maps with scripts need
  a version with the new map loader. See [Share your map and host your own matches](share.md).
- nEVR isn't supported any more. EVR-Runtime and nEVR can't run beside each other.
- The editor doesn't put maps online. Only the maintainers of the official CDN put maps there, and only with their explicit permission.
- A map in place of the social lobby is only for you. Other players always see the game's own lobby.
- Your goals, zones, rules and game modes count only on a server that supports custom maps (a beta of Echo-RS) and has your map's server file.
  Any other server uses the original Arena's, or Dyson's for a combat map. See [Play it together](share.md#play-it-together), also for what
  nobody has seen in the game yet.
- Echo VR's menus don't list custom maps. The person who runs the server decides which map its matches open on:
  [Host a match yourself](share.md#host-a-match-yourself).
- A private combat match begins only after both teams have pressed ready. A map without ready buttons never starts one. See
  [Set up teams, spawns and rules](teams-and-rules.md#what-can-go-wrong).
- A map without a spectator camera closes the game when other players are in it. The editor stops the export of such a map.
- A server can't tell if a player has another version of your map than its own file is from, or none. The loading screen may then never end.
- Public matchmaking won't find a game mode with a name of its own.
- Somebody who joins late misses what a script of your own changed before, such as a light. **Check map** names such objects. The ready-made
  doors, moving objects and what a zone shows or hides are right for him, if you made them with this version. (not seen in the game yet)
- If the game of the player who threw the disc hangs for more than a second, the server takes the disc over, and the throw can be lost.
  The original server does the same.
- The sliding door opens for both teams. A door for one team only needs a script of your own.
- A script begins when the map loads, and a zone doesn't say who went in. Tag, races and other modes of your own have to allow for both. See
  [Make your first script](first-script.md#what-can-go-wrong).
- A script that changes hundreds of shared values all the time sends every player a lot of data, and the server hardly limits
  that yet. Change a value only when it has to change.
- A player who cheats can remove objects that your scripts made, such as pickups. The server only slows that down.
- After you play a map that replaces one of the game's levels, restart the game before you play the original.
- Map loader 0.1.18 doesn't load a map in place of one of the game's levels if you deleted or swapped pieces of that level's backdrop.
  Players then see the normal level.

## Building

- Single sections of the combat levels (the Fission stages, the Gauss sections and the celebration rooms) are not good starting points for a
  map of your own. A map exported from one under a new name may stop the game while it loads, and the editor notices this only when you open
  the exported map again. Start from a whole level or a blank map.
- Visibility zones aren't made for you. You place them by hand.
- After this update, the lighting of every map has to be finished once more.
- Finished lighting needs a graphics card with ray tracing.
- Maps made from Fission or Combustion keep the game's own light, and only objects you add are lit. If you move, delete or recolour one of the
  game's own lamps or walls there, its light and shadow stay as they were.
- If you finish the lighting of one of the game's levels again, it doesn't look exactly like the original yet. Some places get brighter,
  others darker. We compared the light on the surfaces of five levels. 0 % would be the same as the original, 100 % as far off as no
  light at all: Dyson 38 %, Arena 45 %, the social lobby and the tutorial lobby 60 % each, Cargobay 73 %. The Arena has come closer
  since we measured it.
- Combat Gauss is usable after **Finish lighting**, but the coloured glow beside its light strips comes out too weak, and some red and purple
  walls turn grey. In a test map of our own, a glowing panel lit the wall around it. Look at your map before you share it.
- Among the tutorials, **Hands** gets light specks and a dark band on its walls after **Finish lighting**, and **Air Brake** comes out about
  half as bright as the original.
- In a map you started from a blank before this version, a lamp can end in a hard circle without shadows. Pick **Fill light**, turn
  **Shadows** off and finish the lighting again.
- Very strong glow (about 8 and more) can leave cloudy patches after **Finish lighting**. Use a lower strength, or a lamp.
- An exported copy of one of the game's levels that you open again gets different light when its lighting is finished anew. Go on
  working in the project.
- In a copy of one of the game's levels, an object you add or move throws no shadow on the original objects around it if you finish
  **Only what changed**. **Lighting options**, **What to do**, **Whole map** makes the shadows, but then the level doesn't look exactly like
  the original.
- A shape or model of your own that is already grey on Fission, on Gauss or in a celebration room gets its colour when you change its
  size or import the model again.
- A cut-out sign or decal close in front of a wall leaves a dark rectangle on the wall after **Finish lighting**, also where the picture is
  transparent.
- Most screens and kiosks show in the editor. Some stay empty or black, because the game fills them during play or hides them at first.
  Screens on the player's view don't show in the map.
- You can't hear a sound in the editor.
- A model with a skeleton comes in as a fixed shape, in the pose of its file. It doesn't bend or move in the map.
- Bots don't work on combat maps, or on arena maps with a changed layout.
- You can't change what a player's body can do, such as its speed or health.
- A match has two teams, and the game's scoreboard has no score for each player. A script of your own can count one and show it on a screen.
- King of the hill works on combat maps, as a capture point. Arena has no ready-made version.
- Under the Combat rules goals give no points, and each goal takes only one disc per match. For a map that is played for goals, use the
  Arena rules.
- In a combat map without an objective, the team with more kills wins when the time is up; equal kills are a draw. With **Time limit** off
  that takes 67 minutes. New maps get 10 minutes; for an older one, **Check map** has a button that sets them.
- Combat maps without an objective made before this version: open them, press the button in **Check map** and export again, or the match
  never ends.
- If you choose **Capture point** on a blank combat map, let the server's own rules run the match (**Automatic** does), or the point doesn't
  count.
- Many wall pieces in the **Library** can be seen from one side only. If a prop seems to be missing after you placed it, turn it by 180
  degrees.
- Some sets from the Library don't land with their main part where you point. **Payload** puts the middle of its track there, so the cart
  stands about 77 m away. The spawn points of **Combat match** stand about 61 m away, the zones of **Combat chassis zones** about 39 m. On a
  map that already has combat, Payload and the chassis zones go where that match is. After placing, the whole set is selected: move it with
  the arrows. A map that already has a capture point keeps it where it is; move that one instead of adding another.
- Loops in your own scripts, and loops that you add to one of the game's own scripts, ran correctly in our tests outside the game. Nobody
  has seen one in the game yet.
<!-- SWITCH loops: the line above, the one under "Not tried in the game yet", and the release notes. Decided by the look with a For Loop in a new script -->
- Many script nodes can't be used yet. They sit greyed out in a closed group at the end of the list.
- All 567 of the game's scripts can be edited in full as nodes.
- Arabic and Hebrew text runs the wrong way in the editor.
- The editor can't make new kinds of things that the game doesn't know. It isn't a game engine.
- An own piece sent as a file (right-click it under **Mine** in the **Library**, then **Share as a file...**) holds only the
  objects that came with the game's level, unchanged. Your own models, pictures, sounds, lights and scripts stay behind, and
  the editor lists them first. Send your model and picture files too.
- A few changes to the game's scripts can't go into a map, mostly to the wire right after an **On Event**. Export names the script.
- With **Zone points**, the game's own scoreboard doesn't know your points. It may show a draw, or the winner by goals or rounds.
  Players see your winner on the screen you pick for **Winner on a screen**.
- Copies in a row or mirror aren't linked. Changing one doesn't change the others.
- Copies of goals, buttons and scripted objects that you made in an earlier version have no zones of their own. Delete them and copy the
  original again.
- Files that you exported with an earlier version can show the wrong reflections on some objects. Export the map again.
- An exported map that you open again has lost the names of its objects, its groups and the steps of its scripts. The scripts still run. Quest
  files can't be opened.

## Never do this

- Don't change files in the game folder by hand.
- Don't give your map the name of one of the game's levels, unless you want to replace that level.
- Don't share the game's own files. An exported map with the pieces it uses is fine.
- Don't rely on Undo alone. Keep a copy of your project folder somewhere else. **File**, **Versions...** can take you back to an
  earlier version, but not when the folder is gone.

## Opening a map in an older version

EchoConstruct 0.2 can't open a map that uses the newer parts. **File**, **Save a copy for the older EchoConstruct 0.2...** makes a copy for it. It lists what the copy
leaves out. Your own map isn't changed. We haven't opened such a copy in 0.2.1 yet.
