# Share your map and host your own matches

You get: a map that your friends can play, and a match on it that you host yourself.

- [Send your map to friends](#send-your-map-to-friends)
- [Play a map that somebody sent you](#play-a-map-that-somebody-sent-you)
- [Play it together](#play-it-together)
- [Host a match yourself](#host-a-match-yourself)
- [Update your map](#update-your-map)
- [Get your map to every player](#get-your-map-to-every-player)

## Send your map to friends

1. Click **Export** at the top right, or press Ctrl+E.
2. Under **Where will it run?**, tick **PC**, **Quest** or both.
3. Under **What is it for?**, choose **A file to share**.
4. Click **Export for PC**, **Export for Quest** or **Export for PC and Quest**.
5. Click **Show in folder** and send your friends the file that ends in `_for_players.zip`.

`INSTALL.txt` in the zip tells them how to play the map and how to take it out again. The zip holds the finished map, your map info and
the notes of your saved versions.

### What Export makes

| File | Who needs it |
|---|---|
| `<map>.kfclvl` | Every player on a PC |
| `content-<map>.zip` | Every player on a Quest headset (beta) |
| `<map>.server.json` | Only the server that runs the match |
| `<map>_for_players.zip` | Your friends: the files for players in one zip, with the steps |

- Some maps are a family of several `.kfclvl` files. They belong together: every player needs all of them. The zip has them all.
- A map's name has only small letters, digits and `_`, and starts with a letter.
- Don't rename the files. A renamed map isn't loaded.

### What you can send

| What | Can you send it? |
|---|---|
| The zip, or the exported map files | Yes. They hold only the pieces of the game that the map uses |
| The project (`.emk2` and the files beside it) | No. It holds a large part of the game's level, and it can show the full paths of your files, often with your Windows user name |
| Files or folders of the game | No |

### Before you send it

- Set the name, your name, the version and a description in **Map settings**, **General**.
- Give the map a name of its own, not the name of one of the game's levels, also not of a seasonal one such as a Christmas lobby.
- Finish the lighting with quality **Normal** or better.
- Play the map from a fresh start of the game.

## Play a map that somebody sent you

Every player needs these:

1. Echo VR, closed.
2. [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime/releases) in the game folder. If you have EchoConstruct, it can put it there:
   **Settings**, **Game**, **EVR-Runtime**, **Install...**. A map with scripts needs a version with the new map loader. An own build is
   fine too, if it has that loader.
3. The `.kfclvl` file from the zip in the game folder, in `bin\win10\plugins\echomaps\maps`. If there are several, all of them. Make the
   folders if they aren't there, and keep the file names.
4. A match that runs this map. `INSTALL.txt` names the level.

Several maps can be installed together, with the new map loader, even when they were made from the same level of the game.

To take the map out again, close Echo VR and delete that file. For a Quest headset, follow `INSTALL ON QUEST.txt` in the zip.

A map in place of the game's social lobby is only for you: EVR-Runtime always shows other players the game's own lobby.

### Maps from other people

- Playing a finished map (`.kfclvl`) asks you nothing. Its scripts aren't programs for Windows but lists of steps, and the map loader checks
  them before it runs them. If a script fails the check, the loader keeps the whole map out and says why ("... can't be played: ..."). If
  that map replaces one of the game's levels, you play the game's own level.
- In the editor, open only projects, pieces and kits from people you trust. The first time you press **Play** or **Export**, it asks you
  before it uses scripts by somebody else.
- It can ask that about your own map too: one from 0.2.1, one opened from its exported `.kfclvl` file, or any map on a new PC. If it is your
  own map, choose **Play** or **Export**. If you got it from somebody else, only do so if you trust them.
- If a map names model or picture files on your PC that you have never chosen in the editor, it asks once whether to use them.
- Ask friends who still use EchoConstruct 0.2.1 or older to update. This version refuses script names that could hide code.

## Play it together

With **Play** you are alone and offline. With friends, a game server runs the match, and it decides what counts:

| The server | What counts in your map |
|---|---|
| Supports custom maps and has your map's server file | Your goals, zones, doors, gun stations, rules and game mode |
| Doesn't support them, or doesn't have the file | The original Arena's goals, zones and rules. For a combat map, Dyson's |

"Supports custom maps" means [Echo-RS](https://github.com/echo-vrce/Echo-RS) with the part that reads server files. That part is a beta, and
not every version of Echo-RS has it. [Host a match yourself](#host-a-match-yourself) shows how to find out.

**What to give to whom:** every player gets the zip from **A file to share**. The person who runs the server gets `<map>.server.json`. Both
must come from the same export.

Good to know:

- Wins and XP don't count on custom maps, unless the person who runs the server switches them on.
- The last page of **Export** names the scripts that a server can't run.
- Your map brings its own rules, such as the length of a round. The server's own rules run the match with your values. Your map's scripts
  run it if you built the rules yourself or changed the rules script, if it is a payload map, if the map has goals and more than one disc,
  or if it is a combat map without an objective, where the team with more kills wins.
  To choose yourself, change **Match rules on a server** in **Map settings > Game mode > Advanced** and export again.
- A few values of a map don't count on a server yet. See
  [What a server doesn't take from your map yet](teams-and-rules.md#what-a-server-doesnt-take-from-your-map-yet).
- Near the end of the last round nobody can join a public arena match any more. With the server's own rules that is the last fifth of the
  round, 60 seconds at most. With the map's scripts it is about the last 105 seconds, so with shorter rounds nobody can join once it runs.
- When the map's scripts run the match, a pause begins at the next stop, such as a goal; pressing again before that takes it back.
- Things to push or throw, besides the disc, move for everybody only if your map's own scripts run the whole match.
- A map that takes the place of one of the game's levels shows in **every** match on that level while the file is in the game, public
  ones too. Somebody without the file sees the original level. The server uses the original level's goals, zones and rules there. Take the
  file out when you are done.

### What has been tested

Tested over the internet with two PC players on a custom lobby and a custom arena; bigger matches haven't been tested yet.

Nobody has seen these in Echo VR itself yet. We tried most of them only with test programs in place of players:

- A match on a custom map to its end, going back to the lobby, and a second match on the same map.
- Trigger zones and points from a zone.
- Doors and buttons that work for everybody, also for somebody who joins late.
- Scores and texts on your own screens.
- Gun stations and kills on a combat map.
- PC and Quest players in the same custom map.

Try your map with two people before you invite more.

## Host a match yourself

You run the server on your own PC. The server doesn't need a copy of Echo VR.

### 1. Get the server

You need an [Echo-RS](https://github.com/echo-vrce/Echo-RS) that supports custom maps. To see if yours does, open a command window in its
folder and type:

    echo-rust-server.exe --help

If `--maps` is in the list, it does. If not, that version can't host custom maps yet.

### 2. Give it your map

Make a folder, for example `C:\maps`, and put `<map>.server.json` into it. The `.kfclvl` file goes to the players, not to the server.

### 3. Start it

For a map called `my_arena`:

    echo-rust-server.exe --maps C:\maps --match-map my_arena --max-instances 4

| Setting | What it does |
|---|---|
| `--maps C:\maps` | The folder with the server files. It is read only at the start |
| `--match-map my_arena` | **Every** arena and combat match opens on this map |
| `--lobby-map my_lobby` | **Every** social lobby opens on this map |
| `--max-instances 4` | At most four lobbies and matches at once. Each one needs a UDP port. Without this it is 64 |

Echo VR's menus don't list custom maps, so nobody can pick one there. `--match-map` and `--lobby-map` are the way onto your map: players
start a normal arena or combat match, and it opens on it. For another map, start the server again with another name.

The server's log says `map file loaded` with your map's name. If it says `map file refused`, the reason is on the lines before it.

### 4. Let the players connect

At the start the server prints a few lines of settings and also writes them to `server-data\client-config.json`. Every player puts them into
`_local\config.json` in the Echo VR folder. **Close Echo VR and keep a copy of the old file first**, to go back later.

It looks like this. `192.168.1.20` is only an example, use your server's address:

```json
{
  "apiservice_host": "http://192.168.1.20:7777/api",
  "configservice_host": "ws://192.168.1.20:7777/config",
  "loginservice_host": "ws://192.168.1.20:7777/login?auth=CHANGE_ME&displayname=CHANGE_ME",
  "matchingservice_host": "ws://192.168.1.20:7777/matching",
  "transactionservice_host": "ws://192.168.1.20:7777/transaction",
  "publisher_lock": "rad15_live"
}
```

Each player changes the two `CHANGE_ME`: after `auth=` comes a password of their own, after `displayname=` their name.

- Take a new password that you use nowhere else. It is sent without encryption and stands readable in the file, so never post
  your `config.json`.
- **The first password stays.** With another one the server refuses you. If a player forgot it, stop the server and delete that player's
  file in `server-data\accounts`. The next login makes a new account; what the old one had is gone.

### 5. Open the ports

| Port | What for |
|---|---|
| TCP 7777 | Login and finding a match |
| UDP 6792 and up, one for each lobby or match | The game itself. With `--max-instances 4`: 6792 to 6795 |

- **In your home network:** allow the server when Windows Firewall asks. Players use the address of your PC in this network, as in the example.
- **Over the internet:** the ports must also be forwarded in your router, to the PC with the server. The server asks the router to do it by
  itself. If yours doesn't do that, set it up in the router's own pages (look for "port forwarding"). Then start the server with your public
  address too: `--public-ip 203.0.113.10` (an example). Players on the internet use that address, you use the one of your home network.
- **Don't forget UDP.** If only TCP is open, players can log in but never get into a match. A rented server often has a firewall of its own.
- For a server on the internet, add `--require-password`: then nobody gets in without a password of their own.

### With a domain and https

You don't need this for a match with friends. The server itself has no https; that takes a proxy in front of it. Players' addresses then
start with `https://` and `wss://`. **The certificate must be RSA.** Echo VR refuses ECDSA certificates, and many tools make those unless you
say otherwise. The UDP ports don't go through the proxy: open them directly.

All settings are on the page [Custom maps on an Echo-RS server](../HOSTING_CUSTOM_MAPS.md).

## Update your map

Keep the name. You don't need `my_map_v2`.

1. Export again.
2. Send every player the new files. They close Echo VR and put them in place of the old ones.
3. Put the new `.server.json` in place of the old one and start the server again.

**Players and server need the files of the same export**, also after a small change. If they don't match, players can see a wrong score or a
door that is open only for them, or hang on the loading screen. The map file already holds the SHA-256 of its server file so that a later
version can compare the two; nothing compares them yet.

If your map is on the official CDN, players' games get the new version by themselves. The game downloads it while it runs and uses it from
the next start. So: start Echo VR once, let it load, then start it again.

## Get your map to every player

The official CDN is the place that players' games and servers load maps from by themselves. **Only its maintainers put maps there, and only
with their explicit permission.** Nobody has a right to a place, and they can say no or take a map off again.

If you want to ask: beside your PC export lies `FOR-EVERYONE.txt`, which says what to send (not for a lobby). Send `<map>.server.json` of
the same export too. Offer only your own work, or work you may share. EchoConstruct itself uploads nothing.

A more public way to share maps may come one day. No promises. Soon(TM).

Until then you don't need the CDN: with the steps on this page you can play your map with friends.

## What can go wrong

- **The map doesn't load.** The usual reasons are a renamed file, a file in the wrong folder, a missing file of the family, or an
  EVR-Runtime that is missing or too old for maps with scripts.
- **The loading screen never ends.** That player doesn't have the map, or has another version of it. Send it again.
- **You see different things.** You have different versions of the file. Get it again.
- **You can log in, but no match starts.** The UDP ports are closed. See [Open the ports](#5-open-the-ports).
- **You can't log in.** Look at the address in `config.json`, at TCP port 7777, and at the password: the first one counts.
- **The match opens on the normal Arena.** Is `--match-map` there, with the exact name of the map? Does the log say `map file loaded`?
- **To play as before,** close Echo VR and put your old `config.json` back.
