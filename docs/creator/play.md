# Play your map

You get: Echo VR on this PC, running in your map.

<!-- play-note: take out once a stable EVR-Runtime has map loader 1.0.0 -->
**Play doesn't work for most maps yet.** It needs a new version of EVR-Runtime that isn't out yet. Until then, **Play** refuses maps with
scripts and tells you why. You can already build, save and export.
<!-- /play-note -->

## The first time

Echo VR can't load custom maps by itself. That takes **EVR-Runtime**, the community's free runtime for Echo VR. **Play** needs it, and so
do maps that other people send you.

1. Close Echo VR.
2. Open **File**, **Settings...**, **Game**, **EVR-Runtime**, and click **Install...**.
3. Read what will be added, and say yes. No file of the game is changed.

You can also get it from [EVR-Runtime's download page](https://github.com/echo-vrce/EVR-Runtime/releases).

**A map with scripts needs an EVR-Runtime with the new map loader.** If yours is older, or no stable version with it is out yet, **Play** says so and
doesn't start the map. **Install...** gives you the newest stable version. Maps without scripts play with the older one too.

**Your own build of EVR-Runtime** is fine if it has that map loader. **Play** asks once if you want to use it. Your yes covers three files:
`hid.dll`, `evr-runtime.dll` and `EvrMapLoader.dll`. If one of them changes, it asks again. It doesn't ask about other files in that folder, so
only put files there that you trust.

In the same place, **Remove...** takes it out again. If something of it is missing, you see **Repair...** there.

nEVR isn't supported any more, and the two can't run beside each other. If your game has nEVR, take it out first: **How to take nEVR
out** in the same place leads to its makers' page. Then click **Check again**. If you have old maps in nEVR's folder, a button there
copies them over.

## Every time

1. Close Echo VR if it is running.
2. Click **Play**, or press Ctrl+P.
3. To stop, click **Stop**, or quit the game as usual.

Play starts your installed game with EVR-Runtime and a test copy of your map. When the game ends, it takes the test copy out again. We
have not watched the Play button start the real game in this version; it worked in 0.2.1. Three maps, a show map, a test map and an arena,
were put into the real game by map file and played there.

Play finishes the lighting first. If you only want a quick look, click the small arrow beside **Play** meanwhile and choose **Play without
finished lighting**. To turn it off for good, open **Lighting options** with the gear beside **Finish lighting** and turn off **Finish the
lighting by itself before Play and Export**.

The small arrow beside **Play** lets you start at a certain spawn, or where you are looking. It also shows what changed since the
last Play, and opens the game's log.

Small things that aren't ready don't stop Play. It tells you what is left. A real fault does stop it,
and the message says how to fix it.

## What it tells you

You play offline and alone. So you can check that the map loads, looks right and has the right size. You can't check what
other players see. For that, [host a match yourself](share.md#host-a-match-yourself) and test with a second person on another PC:

- Both of you load the same file.
- Each team starts in the right place.
- One goal gives one point, for both of you.
- The round ends for both of you.
- The screens show the same score.
- Someone can leave and join again.

**Save a two-player test sheet**, in the arrow beside **Play**, gives you this as a list.

## What can go wrong

- **The game starts, but not in my map.** Start it with **Play**. If you start the game yourself, it opens as always.
- **It says Echo VR is already running.** Close the game first, or choose **Close the game and start again** in the arrow beside
  **Play**.
- **The game has a different version.** The editor is made for one version of Echo VR. **Settings**, **Game** shows if yours
  matches.
- **The map looks flat.** The lighting isn't finished. See [Light your map](lighting.md).
- **The game closes at the start or while loading.** Go through these steps:
  1. Close EchoConstruct and start it again. That takes out what is left of the test map.
  2. Start Echo VR yourself, without **Play**. If it closes too, your map isn't the reason.
  3. Open your map, then **Check map**. Fix every line that stops the export.
  4. Click **Open the game's log** if the editor offers it. Only read it: it can hold your password, so never post it.
  5. Take out what you added last and try again. Things marked "Not tested in game yet" are the first to suspect.
- **The game closes only when other players are in the map.** One known reason is a map without a spectator camera. The editor stops
  the export of such a map. A file from an older version can still have this fault: open the map here and export it again.
- **A private combat match doesn't begin.** See the end of
  [Set up teams, spawns and rules](teams-and-rules.md#what-can-go-wrong).
