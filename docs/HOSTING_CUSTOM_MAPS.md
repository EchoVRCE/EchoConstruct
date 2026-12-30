# Custom maps on an Echo-RS server

This page is for people who run an [Echo-RS](https://github.com/echo-vrce/Echo-RS) server. To play your own map with a few friends, start with
[Share your map and host your own matches](creator/share.md#host-a-match-yourself): it has every step.

**Support for custom maps is a beta, and not every version of Echo-RS has it.** Type `echo-rust-server.exe --help`: if `--maps` is in the
list, yours has it. This page describes that version. It may still change.

Tested over the internet with two PC players on a custom lobby and a custom arena; bigger matches haven't been tested yet.

- [Host maps of your own](#host-maps-of-your-own)
- [Maps from the official CDN](#maps-from-the-official-cdn)
- [All settings](#all-settings)
- [For the maintainers of the CDN](#for-the-maintainers-of-the-cdn)

## Host maps of your own

1. Put the map's `<map>.server.json` into a folder and start the server with `--maps <folder>`. The map file (`.kfclvl`) goes to the players.
2. Add `--match-map <map>` for arena and combat, or `--lobby-map <map>` for the social lobby. Every match, or every lobby, then opens on it.
3. The log says `map file loaded` with the map's name. If it says `map file refused`, the reason is on the lines before it.

- Files in this folder are read only at the start: after a new export, stop the server and start it again.
- Your own file goes before one from the CDN for the same level.
- `--match-map` and `--lobby-map` work only with the server's own match maker.
- Files that you exported before 26 December 2026 may lack something. Export again.

### With another match maker

Then the match maker picks the map, not the server, and Echo VR's menus don't list custom maps. The server tells it which maps it has. Ask the
people who run your match maker if they can start a match on a map by its level name. (not tried with a real match maker)

- Start a **private** match. Into a public one the match maker may send players who don't have the map.
- An older server doesn't refuse a custom map. It runs the original Arena's or Dyson's rules on it.
- Teams have 5 players at most, or fewer if the maker chose fewer.

**Wins and XP don't count on custom maps**, because the maker decides how fast a match is won. Matches on the game's own maps always count.

## Maps from the official CDN

This is on by default. The server gets the maps by itself, from the same place as the players' games.

| | |
|---|---|
| **What does it fetch?** | Only the small server files, about 1 to 3 MB for each map. Never the maps themselves |
| **When?** | At the start, about every five minutes, and when somebody asks for a match on a map from the list or on one that the server doesn't know |
| **Does the start take longer?** | The first one waits up to 20 seconds for the maps. Later ones wait 5 seconds at most |
| **Do I have to restart for a new map?** | No. New and changed maps count from the next match on. A match that is running keeps its map to the end. The match maker hears of a new map as soon as a game server has no match running (not tried with a real match maker) |
| **What if a map is taken off the list?** | It gets no new matches |
| **What if the internet address doesn't answer?** | The server uses the maps it loaded the last time |
| **Where are the files?** | In `maps-cdn`, a folder inside the server's data folder `server-data`. You may delete `maps-cdn` at any time. **Never delete `server-data` itself: your players' accounts are in it** |
| **What if a download gets stuck?** | After 20 seconds in which nothing comes, the server gives that file up, goes on with the next and tries again at its next look |
| **How much does it take?** | At most 64 maps, 16 MB each and 128 MB together |

We tried the download only with a made-up list on one PC, not with the real one yet.

Your normal matches stay as they are, unless the list has a file for [one of the game's own levels](#the-games-own-levels).

### Switch it off, or use another address

Open `echocombat.ini` beside the server, or make it, and write:

```ini
[server]
maps_cdn=off
```

For another address, write `maps_cdn=https://example.com/maps` instead. `manifest.json` lies in that folder, and the files under it as the
list names them. Then start the server again.

### Did it load the map?

Look at the server's log. Keep the normal log level: with a lower one you don't see all of these lines.

| The log says | It means |
|---|---|
| `maps are loaded from the CDN` | It is switched on |
| `the CDN's list of maps was read` with `server_files=3` | The list has three server files |
| `map loaded from the CDN` with the map's name | Good |
| `map taken out: the CDN no longer lists it` | It gets no new matches |
| `map file from the CDN refused` | The reason stands behind it. The other maps still work, and the last good file of this map stays |
| `has another file than the list names` | The file and the list don't fit together. Tell the maintainers |
| `the CDN's list of maps can't be read, the maps stay as they are` | No connection. The server tries again by itself |
| `the CDN is slow: the server starts with the maps it has` | The rest follows while it runs |
| `map from the CDN not used` | You have a file of your own for this level, and that one goes first |
| `no maps are loaded from the CDN: switched off` | You switched it off |

## The game's own levels

The list, or you, can also have files for the lobby, the Arena and the four combat levels. Then the level's own scripts run the match, with a
few differences:

- **Private Arena:** 12.5 seconds more between two rounds, as in the game's own rules. A pause begins at the next stop, such as a goal.
- **Private combat** keeps the server's rules while EchoCombat is on, which is the default.
- **Gauss:** the payload is slower after the first checkpoint.

To make these files for your server, see "The game's level files for my server" in
[Export for PC](creator/export-pc.md#the-games-level-files-for-my-server). They are for your own server only: don't put them online.

## Is it safe?

**Not completely.** The list isn't signed: the server trusts whoever may change it, as the players' games do.

- A server file holds no program that your PC could run. It lists steps, and the server does them itself. There is none for your files.
- Every file from the CDN must have the SHA-256 that the list names. A damaged or too big file is refused.
- A bad map can still spoil its own match, keep one processor core busy while the match runs, and send its players a lot of data through
  its scripts' variables. The server hardly limits that data yet.
- A player who cheats can remove objects that a map's scripts made, such as pickups. The server only slows that down, to 20 a second.

## Updates

This is only for you if you built the server from the code yourself. Switch **Auto-update** off in your Echo-RS launcher and don't press
**Check now**: both put the newest official server in place of yours. If that one can't read map files, custom maps stop working and
nothing tells you.

## All settings

You need none of them for maps from the CDN. Each has a second form for people who start the server another way, such as with the launcher.

| Setting | What it does |
|---|---|
| `--maps`, `ERS_MAPS` | A folder with server files of your own |
| `--match-map`, `ERS_MATCH_MAP` | Every arena and combat match opens on this map |
| `--lobby-map`, `ERS_LOBBY_MAP` | Every social lobby opens on this map |
| `--maps-cdn`, `ERS_MAPS_CDN` | The same as `maps_cdn` in `echocombat.ini`, and goes before it |
| `--stock-map`, `ERS_STOCK_MAP` | Allows a file of your own to change one of the game's levels: `mpl_arena_a=<SHA-256>` |
| `--loading-limit`, `ERS_LOADING_LIMIT` | Removes a player who is still loading after so many seconds, 60 or more. Off by default |
| `--custom-map-rewards`, `ERS_CUSTOM_MAP_REWARDS` | Wins and XP count on custom maps too. (not tried) |
| `--allow-8v8`, `ERS_ALLOW_8V8` | Up to 8 players in a team |

## For the maintainers of the CDN

Only the maintainers put maps on the official CDN, and only with their explicit permission. How to ask is in
[Get your map to every player](creator/share.md#get-your-map-to-every-player).

The list is `manifest.json` in [echo-vrce/cdn-manifest](https://github.com/echo-vrce/cdn-manifest). A map has two entries of its own, in the
format that is there already:

```json
{
  "version": 1,
  "files": {
    "pc/prod/my_map.kfclvl": { "sha256": "<SHA-256 of the map file>" },
    "server/prod/my_map.server.json": { "sha256": "<SHA-256 of the server file>" }
  }
}
```

1. Upload both files, each under the path in its entry. For Quest players, the Quest pack too.
2. Then change the list, all entries in one step.

To get a file's SHA-256 on Windows: `certutil -hashfile <file> SHA256`.

- Players' games load only `pc/prod/` and skip the server's entry. Servers load only `server/prod/`.
- The name before `.server.json` may have letters, digits, `.`, `_` and `-`. It doesn't have to be the level's name, that is in the file. If two
  server files are for the same level, only the first by name counts, and the server's log names the other.
- Give a custom map a level name of its own. A file for one of the game's own levels changes the normal matches on that level, on every
  server that reads the list.
- To take a map back, take its entries out. A list with only the players' files takes all server files back. An empty list changes nothing.

### Update a map

The name stays the same. Upload all files of **one** export again and change their SHA-256 in the list in one step.

A server has the new file within minutes. A player's game loads the new map while it runs and uses it from the next start, so for a while
some players still have the old one, and the server doesn't notice.

| What was updated | What can happen |
|---|---|
| All files | Good, once the players have started their game twice |
| Only looks changed, and only the map file is new | Nothing bad |
| Only the map file, and scripts, goals or zones changed | Players see a wrong score, a door that is only open for them, or goals that don't count |
| Only the server file | The same, the other way round |
| One of them has more moving or shared things than the other | Some don't react, the loading screen may never end, or the game may crash |

This is what we expect from reading the programs; we haven't seen it in the game. So tell players to start their game twice after an update.

## What can go wrong

- **A player hangs on the loading screen.** That player has another version of the map, or none. For a map from the CDN, start the game
  twice: the first start loads the newest map, the second uses it. For any other map, send the file again. After 60 seconds the server's log
  names the player.
- **The match runs by the Arena's rules.** The server is an older one, or it has no file for this map. Look at its log.
- **"This server can't run that map. The host's log says why."** The file was refused. The reason is in the log.
- **Loose objects don't move for everybody.** The server moves them only when the map's own scripts run the whole match.
- **`this server lacks events/1`** in the log: the map uses event lists, which this server can't read yet. If the maker's scripts need them, the
  map is refused. If not, it runs without them.
- **A match never ends.** If no script of the map ends it, the server does after 60 minutes.
- **All custom maps stopped working.** Look whether an update put another server in place of yours. See [Updates](#updates).

Whether PC and Quest players can meet on the same custom map isn't known yet.
