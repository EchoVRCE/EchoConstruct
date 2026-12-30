# Export for PC

You get: your whole map in one file that ends in `.kfclvl`.

1. Save your map.
2. Click **Export** at the top right, or press Ctrl+E.
3. Under **Where will it run?**, tick **PC**.
4. Under **What is it for?**, choose one:
   - **My game**: puts the map in your own game.
   - **A file to share**: also makes one zip for your friends. See [Share your map and host your own matches](share.md).
5. If you see a line that stops the export, click its button to fix it. A script step that does nothing in the game has a line with a
   button too, but you can export without fixing it. Other things left to do are only counted. **Show them in Check map** lists them.
6. The file is saved next to your map and also goes into your game. To save it in another folder, click **Save it somewhere else...**
7. Click **Export for PC**.
8. Click **Show in folder** to find the file. It is in a folder with the map's name and "for PC". **Copy path** copies where it is.

You can export with things left to do. The last page then says that the map runs, and how much is left. If you fix something,
export again to put it in the file.

Export finishes the lighting first. If you switched that off in **Lighting options**, it uses the lighting you have. A blank map or
a new model that never had finished lighting still gets it.

## The file for game servers

Every export also makes a file that ends in `.server.json`, in the same folder as the map file. It tells a game server where the goals,
the disc, the walls and the doors of your map are, and what your scripts do. Players don't need it. Give it to the person who runs the
server, or use it yourself: [Share your map and host your own matches](share.md#host-a-match-yourself) has the steps.

The export is done when this file is there too. Meanwhile the window says **Making the file for game servers**. If you don't need it, click
**Skip it**: your map is then finished without a file for servers.

The map file holds the SHA-256 of the server file from the same export, so that a later version can see if the two belong together.
Nothing compares them yet.

The last page of Export says what a server can't do yet with your map, for example a script with a step that servers don't know.
**Show the object** or **Show the step** takes you there. Your map still works in your own game.

**If you run a server:** put the `.server.json` file in the server's map folder and keep its name. The map file (`.kfclvl`) goes to
every player, not to the server. Whenever the map is exported again, replace both. The file needs a version of Echo-RS that reads
map files; the server says at the start when it refuses a file, and why.

## The game's level files for my server

If you run an Echo-RS server, the editor can make the files of the game's own six levels: the lobby, the Arena, Dyson, Combustion,
Fission and Gauss. Your server then runs them by the levels' own scripts. You don't need to open a map, and nothing in your game's folder
changes. The server has to support custom maps.

1. Click **File**, then **Make the game's level files for my server...** If the **Maps** page is open, close it first. The search box at
   the top finds it too.
2. Click **Choose the folder...** and pick your server's folder, the one with `echo-rust-server.exe` in it. If the window speaks of
   **2 Start**, ignore that.
3. Click **Make all six**. It can take a quarter of an hour the first time. You can close the window meanwhile; **Stop** ends it.
4. **Show the files** opens the folder `maps` with the files. Beside it lies `stock-maps.txt`, with one line of text.
5. Stop your server. Start it again with `--maps` and that folder, and with `--stock-map` and the line from `stock-maps.txt`. The page
   [Custom maps on an Echo-RS server](../HOSTING_CUSTOM_MAPS.md) names all settings.

**Only one level** makes one file, for **The server's rules run the match...** or **The level's own scripts run the match...** Every file
is the level as the game has it, without your changes. It holds walls, places and scripts of the game: use it on your own server and don't
put it online.

## What can go wrong

- **The Export button is grey.** The list **Not ready yet** says why, and has a button that helps.
- **A change to one of the game's scripts can't go into the map.** This happens mostly when you changed the wire right after an
  **On Event**. Undo that change, and change a step further on instead.
- **The map has scripts from an older version.** Open the map's own project and export that. If you only have the `.kfclvl` file, click
  **Remove these scripts** to go on without them.
- **Windows doesn't let the editor write the file.** The message names the folder. Give yourself permission to change
  it, then export again.
- **The map doesn't load after I renamed the file.** The game looks for the name inside the file. Change the name in **Map
  settings**, **General**, and export again.
- **My map replaced one of the game's levels.** It has the same name as that level. Choose another name, export again, and delete
  the old file from `bin\win10\plugins\echomaps\maps` in your Echo VR folder.
- **It says that there is no file for game servers.** The map file is fine. The sentence says why; usually the disk is full or another
  program has the old file open. Fix it and export again.
