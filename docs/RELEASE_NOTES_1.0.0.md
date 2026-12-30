# EchoConstruct 1.0.0

30 December 2026

**What stays the same:** a finished map is still one `.kfclvl` file, **Export** makes it, and **Play** starts Echo VR in your map.

**What is different:** the main screen is new and calmer, and maps now run on EVR-Runtime instead of nEVR.

<!-- play-note: take out once a stable EVR-Runtime has map loader 1.0.0 -->
**Play doesn't work for most maps yet.** It needs a new version of EVR-Runtime that isn't out yet. Until then, **Play** refuses maps with
scripts and tells you why, and your friends can't load them either. You can already build, save and export.
<!-- /play-note -->

**Before you open a map from an older version, make a copy of it.** This version is made to open them, but we haven't tried it with real maps
from 0.2.1 yet.

**Please update from 0.2.1.** This version is much better protected against kits and projects that somebody made to harm your PC. Still, open
only projects, pieces and kits from people you trust.

## What's new

### Building

- **New map** has a **Blank** card first: a floor, and only the objects the game needs in every level.
- **Backdrop**: pick, change or remove it by its picture, in **Map settings** under **Backdrop, sky and fog**.
- **Your own models** show in the map at once, before their lighting is finished.
- **Your own materials**: change colours, pictures and glow in **Materials**, and put layers on top of each other. A picture dropped on a
  wall hangs flat on it, on slanted walls too.
- **Your own pieces**: save objects with their models, pictures, sounds, lights and scripts, and use them in any map.
- **Copies bring everything along**: a copied goal, button or object with a script has zones of its own, and a copied door brings its frame.
  Pasting hundreds of objects at once takes about a second.
- **Sliding door**: a ready-made door that opens when a player comes near. Or let it open when the round starts, or when another object says so.
- **Deleting a moving object** takes its movement along, and a door takes the zone that opens it, unless something else still needs that zone.
- **What it stops** has new choices for walls: barriers that let only one team pass, and walls that stop only shots. **More** has five switches,
  one for each group. **Everything but players** really lets players through now, so export older maps that use it once more.
- **Zones** for respawn, send back, disc reset, gravity and pushing. **Visibility zones** let the game skip rooms nobody can see.
- **Launch tubes**: move a whole tube or change its path.
- **Most screens and kiosks** show in the editor, and you can change their texts there. Some stay empty or black: the game fills them during
  play, or hides them at first. Screens on the player's view don't show in the map.
- **Screens of your own**: start from a blank one and add texts, pictures, panels and live scores.
- **Open an exported map**: **File**, **Open...** also takes a `.kfclvl` file, or drop one on the window. It opens as a new map, and the file
  stays as it is. The names of objects, your groups and the steps of your scripts aren't in such a file; the scripts still run.
- **Simpler models far away**: one button for each model, to help big maps.
- **Play** and **Export** finish the lighting by themselves. Without a ray tracing card you can now play and export too, with simpler light.
- **Smoother light**: walls lit by many lamps no longer get bright spots. The whole Arena takes 70 to 80 seconds on a very fast card (RTX 5090),
  other cards need longer. Maps you finished earlier offer **Finish lighting** once more.
- **Fission and Combustion keep the game's own light.** On maps made from them **Finish lighting** lights only the objects you add, so those
  may look a little different. If you move, delete or recolour one of the game's own lamps or walls, its light and shadow stay as they were.
- **The Arena's light** is nearer to the original in a map you light again: the goals shine in four arcs, and the spawn rooms' pods have
  light round them.

### Rules and scripts

- **Scripts in PC maps are safer.** A map no longer holds program files (DLLs). Your own scripts, and the game's scripts you changed, go into
  the map as a list of steps. The map loader checks the list and runs it, and it refuses DLLs in a map's folder. So nobody who only plays
  your map is asked whether to trust it. Everyone who plays a map with scripts needs an
  [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime/releases) with the new map loader, and **Play** needs it too. Until EVR-Runtime has it,
  **Play** says so and doesn't start such a map. Your own build of EVR-Runtime is fine if it has the loader.
- **Play works with long map names.** Before, the game could fail to load such a map and crash. If the game's own folder is too deep on
  your disk, **Play** says so before it starts.
- **Several maps can be installed together,** with the new map loader, even when they were made from the same level of the game.
- **PC maps with scripts need no Microsoft tools any more.** Only scripts on Quest still need them, and Google's Android tools.
- A few changes to the game's own scripts can't go into a map yet, mostly to the wire right after an **On Event**. **Export** names the script.
- **Online maps** (**Publish**) can't hold scripts of your own yet. Use **Export** for PC.
- **Game mode** in **Map settings** has the rules on one page: score, rounds, times, overtime, players in a team and the payload.
- **Rounds** says when a match is really over: as in the game, once a team has won half of them. A switch below it plays every round.
- **Payload**: your checkpoints add their time, and the cart's team gets its head start. For a payload map from a 0.3.0 preview, open it
  once and export it again.
- **Pick what happens** when a player enters a zone: play a sound, open a door, teleport and more, without making a script.
- **New rule pieces**: music, sounds, teleport, switching objects, disc reset, scoring on and off, and a loadout.
- **The game's own scripts**: all 567 open as nodes that you can edit in full. It was 433 in 0.2.1.
- You can change values of the game's scripts in **Details**, and reset them one by one.
- **205 more kinds of the game's script steps** work in your own scripts, among them lists, the server's time, damage and pushes. They
  build, but we haven't tried them in the game: try a script with a new step in a small map first.
- **Script steps that need something from your map**, such as a zone or a disc, let you pick it from a list of the map's objects. **By name**
  beside it still takes a typed name, for what isn't in that list, such as Player.
- **Your own events**: make one up in the script editor, send it with one script and wait for it in another.
- **Zones for players and discs**: **Notices** in a trigger zone's **Details** says who sets it off.
- **Copy a script into another map**: it takes its own events along and finds its objects by name.
- **Players who join late** see the ready-made doors and moving objects as they are now, and also what a zone has shown or hidden.
- **Check map** warns about scripts that work alone but not with friends, such as a light that only the server would switch. It also warns
  when a match ends and nothing takes the players back to the lobby, with a button that repairs it.

### Repaired after a test in Echo VR itself

We looked at a test map in the real game. This was wrong there and is right now:

- **A new blank screen** shows during the match. Before, you saw it only while the match was paused.
- **Movable objects with your own or changed materials** have the right colours and glow. Before, some were dark, with a strange pattern.
- **Scripts can show and hide** your own movable models.
- **Check map** says when a script moves an object that is fixed, or asks it for something it doesn't have, such as a light of its own. One
  click lets scripts move all of them.

If you made a map with a 0.3.0 preview, open it and export it again.

### Playing with friends

- **Your own rules count on a server that supports custom maps**: your goals, zones, doors, gun stations and game modes. That
  part of Echo-RS is a beta, and not every version has it. A server without it uses the original Arena's rules, or Dyson's for a combat map.
- **You can host a match yourself.** The help page "Share your map and host your own matches" has every step.
- **An updated map keeps its name.** Give every player and the server the files of the same export. The map file holds the SHA-256 of its
  server file, so that a later version can compare the two; nothing compares them yet.
- There, a map can have up to 64 goals and more than one disc. Your weapon values count too, within limits, and so does **Players in a team**.
- **Export** makes two files that belong together: `<map>.kfclvl` for every player, and `<map>.server.json` for the server.
  Beside them, except for a lobby, it writes `FOR-EVERYONE.txt`: what to send if you want to ask for a place on the official CDN.
- The server's file now also has the ways of launch pads, doors and other moving objects, and the places of guns.
- The server's own rules or your map's scripts run the match. The editor chooses, and its last page of **Export** says why. You can choose
  yourself under **Advanced** in **Game mode**.
- **Servers with that support get maps by themselves**, from the same list as the players' games. Somebody who runs one only starts
  it. New maps count from the next match on, without a restart. Only the maintainers put maps there, with their explicit permission.
- For a map that isn't on the list, the person who runs the server puts its server file into a folder.
- Echo VR's menus don't list custom maps. The person who runs the server sets the map that its matches or its lobby open on.
- Wins and XP don't count on custom maps, unless the person who runs the server switches them on.
- Every player needs the map's file first. Without it, the loading screen may never end.
- **A file to share** in **Export** makes one zip for your friends, with the map and how to put it in their game. Never send the project: it
  holds a large part of the game's level.
- If you run a server: the page "Custom maps on an Echo-RS server" (`HOSTING_CUSTOM_MAPS.md`) has the settings.
- **File**, **Make the game's level files for my server...** makes the files of the game's own six levels, for your own server only. The
  server needs the same support to read them.

Tested over the internet with two PC players on a custom lobby and a custom arena; bigger matches haven't been tested yet.

### Quest (beta)

- Arena and lobby maps export for Quest. The editor makes them lighter for the headset and lists what is different there.
- Five maps have run on a Quest 3, for a minute or more each: a copy of the Arena, a show map with scripts, a map with its own game mode, a
  combat map and the Christmas lobby. Only one was tried by hand.
- Pictures that flow on PC stand still on Quest. About 40 materials look different from the PC version.
- Your own scripts and rules go along. They need Google's Android tools, which the editor can get.
- **Put on headset** copies the map over USB. **Take it off** brings the original game back. These two buttons haven't been tried on a headset yet.
- The headset needs EVR-Runtime.
- You can export combat maps too, but that isn't finished.

### The editor

- The main screen has four parts: your map, **Scene** on the left, **Details** on the right and the **Library** at the bottom.
- The big panels are windows of their own: **Materials**, **Script**, **Screens**, **Library**, **Sounds**, **Object data**, **Map settings**,
  **Lighting**, **Visibility**, **Check map**, **Log**, **History** and **Assistant**. Open them from **Window**.
- Every window can float or dock: drag it by its name. **Reset layout** brings the first screen back.
- The start page lists your maps and the game's levels. New maps start there too.
- One search for commands, settings and things to add: Ctrl+K. **Alt+1** to **Alt+6** go to the map, Lighting, Script, Screens, the game mode
  and Export.
- Change many objects at once. Rows, grids, mirrors and random spreads show in the map before you make them.
- Placing, copying and deleting objects interrupts the view only for a moment, also in big levels.
- **Check map** lists what isn't ready. Many lines have a button that fixes it.
- **Help** answers questions: type "how do I add a door?" into its search.
- **An AI assistant** can work in your open map while you watch. It is off until you switch it on, and Ctrl+Z takes its changes back.

## What moved

Nearly everything 0.2.1 could do is still there. What we took out stands under "What is gone". If you miss something else, tell us.
The most used things:

| In 0.2.1 | Now |
|---|---|
| Hierarchy | **Scene** |
| Inspector | **Details** for the usual values, **Window**, **Object data** for all of them |
| Content, Assets, Kits | **Library** |
| Material Editor | **Window**, **Materials** |
| Graph | **Window**, **Script** |
| Bake | **Finish lighting** |
| Level, Rules, Gamemode, Cosmetics | **Map settings**: click empty space |
| Problems | **Check map**: click the number at the bottom right |
| Preferences, Setup | **File**, **Settings...** |

The full list is in the help: If you know the old layout. Ctrl+K also finds things by name.

These work differently now:

- A map's own start options add to the general ones, and only `-noovr`, `-windowed` and `-capturevp2` are accepted there. Type any others in
  **Settings**, **Advanced**, **Extra start options**.
- **An `.obj` model** comes in with Y up, not Z. If it lies on its side, change **Up in the file** in the import window.
- **Save** refuses a folder and name that are too long together, about 225 characters, also for a map that is already there. Pick a shorter
  name or folder with **Save as**.

## What is gone

- **Publish to CDN**, and testing a map as an online map. The editor doesn't upload maps any more. If you have a download server of your
  own, upload the exported files by hand.
- **nEVR.** EVR-Runtime takes its place, also on Quest. The old Quest pack for headsets without it is gone too.
- **Choosing a layout.** There is one main screen now.

## From nEVR to EVR-Runtime

The two can't run beside each other. Switch once:

1. Close Echo VR.
2. Take nEVR out of the game, the way its makers say. **Settings**, **Game**, **EVR-Runtime** has a link: **How to take nEVR out**.
3. In the same place, click **Check again**, then **Install...**, and say yes. **Remove...** takes EVR-Runtime out again.

**Play** starts your installed game with EVR-Runtime, offline, and takes its test map out again afterwards. If the game or the editor
crashed, close the game and start EchoConstruct once more: that takes out what is left.

## Your old maps

1. Unzip 1.0.0 into a new folder, not over the old version, and keep the old one. The new one looks for your settings and game data. If it
   doesn't find them, choose your Echo VR folder on the start page.
2. Copy your map: the `.emk2` file, everything beside it whose name starts the same, and `publish.tsv` and `thumbnail.png` (its title,
   author and picture). Open the copy, click **Finish lighting** once more, and save.
   If the map has scripts, the editor may ask once, at **Play** or **Export**, whether to run "scripts by somebody else". It asks if the map
   wasn't among your 8 most recent ones when you updated, or if you copied, moved, renamed or changed its file. If it is your own map,
   choose **Play** or **Export**. If you got it from somebody else, only do so if you trust them.
3. **Export it again**, also if you exported it with a 0.3.0 preview. In files from before, objects can use the wrong reflections, and the
   file for servers may lack something.
   A map file with scripts from before doesn't load any more. If you only have the file and not its project, open it: **Export** offers to
   remove the old scripts.
4. Exported maps in nEVR's folder: **Settings**, **Game**, **EVR-Runtime** offers to copy them over.
5. If you moved one of the game's own objects, its zones and points now move with it when you export again. Check capture points in
   particular.
6. A trigger zone you added now works where its object stands. If you had moved the zone's centre yourself, it stays where it worked, and
   **Check map** asks once whether it belongs to its object.
7. **Copies** of goals, buttons and scripted objects in an old map still have no zones of their own. Delete them and copy the original again.
8. **Doors and moving objects with a script** in an old map keep their old script. For players who join late to see them right, put a new
   one in.
9. The game's two lobbies come closer to the original when you finish their lighting again. A map you saved in 0.2.1 keeps its old light
   values. To get the new ones, start a new map from the lobby.

EchoConstruct 0.2 can't open maps that use the new parts. **File**, **Save a copy for the older EchoConstruct 0.2...** makes a copy for it,
and says first what it leaves out. Material layers can't be edited in that copy after 0.2 has saved it; the look stays. Keep your own map.

## Not tried in the game yet

We checked these on a PC, but not in Echo VR itself. Try them in a small map first, and tell us what happens.

- The **Play** button. We haven't watched it start the real game in this version; it worked in 0.2.1. We did play three maps in the real
  game by map file: a show map, a test map and an arena.
- **A whole match on a headset.** Five maps ran on a Quest 3, but only for a short time.
- **A whole match together on a custom map**, combat maps over the internet, and more than two players. We tested the rules of such matches
  only with test programs in place of players. The server loads the files
  of the five templates and the five blank maps, but not each of them was played. **Starter arena** and **Course** weren't in that test.
- **Servers that get maps by themselves.** Tried only with a made-up list on one PC, not with the real one.
- The new zones, what happens when a player enters a zone, visibility zones you made, moved launch tubes, the sliding door, the new rule
  pieces, copied goals and buttons, your own pictures on screens, and loops in your own scripts.
- Doors and hidden objects for players who join late.
- A map that you exported, opened from its `.kfclvl` file and exported again.

Not tried at all yet:

- **Play** and **Export** on a PC without a ray tracing card.
- Settings from a real 0.2.1. Your keys and recent maps should carry over; the arrangement of the windows starts new.
- A player's own map from 0.2.1. A test map made with 0.2.1's own code opened and saved here without a loss, and it could be exported.

## Known limits

The help has the full list under Known limits. The most important ones:

- **A match has two teams.** More teams, or every player for himself, isn't something the game can do.
- Your goals, zones and rules count only on servers that support custom maps. See "Playing with friends" above.
- Players and server need the same version of a map. Nobody is told when they don't have it.
- **If you finish the lighting of one of the game's levels again, it doesn't look exactly like the original yet.** Some places get brighter,
  others darker. In Gauss the coloured glow beside the light strips comes out too weak. The help has the numbers.
- A model with a skeleton comes in as a fixed shape. It doesn't bend or move.
- Somebody who joins late misses what a script of your own changed before, such as a light. **Check map** names such objects.
- A door that you moved away from its frame is copied without the frame. Dragging only the door leaves the frame where it is.
- A picture dropped near an edge hangs over it.
- You can't listen to a sound in the editor.
- Bots don't work on combat maps, or on arena maps with a changed layout.
- A map in place of the social lobby is only for you. Other players always see the game's own lobby.

## Credits

Custom maps run on [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime) by heisthecat31 and contributors, under the Apache License 2.0
with the EVR-Runtime Credit Condition. It isn't in this download: the editor gets it from its own release page when you say yes. The
`README.md` thanks everybody whose work helped. The files `NOTICE` and `THIRD_PARTY_NOTICES.txt` name everything else that EchoConstruct uses.

EchoConstruct is free and comes without support. You can report a problem as an
[issue on GitHub](https://github.com/EchoVRCE/EchoConstruct/issues). The README says how.
