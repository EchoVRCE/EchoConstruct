# EchoConstruct

EchoConstruct is a free map and asset editor for Echo VR on Windows. You build maps and gamemodes from what your own copy
of the game already has, add your own models, pictures and sounds, and export one map file for PC and one for Quest.

It is an independent community project. It is not a game engine, and it includes no game files (see
[NOTICE](NOTICE)).

> **Before you use it**
>
> - It is free and comes as it is. **There is no support**, and nobody promises that it works for you.
> - Please read the guides first: [Start here](docs/USER_GUIDE.md) and [Known limits](docs/creator/limits.md). The same pages are in the
>   editor under **File > Help...**.
> - Found a bug, a crash or another problem? You can [open an issue](https://github.com/EchoVRCE/EchoConstruct/issues). There is **no guarantee that it gets
>   fixed** or answered. [Report a problem](#report-a-problem) says what to send, and what never to send.
> - Keep copies of your maps.

<!-- play-note: take out once a stable EVR-Runtime has map loader 1.0.0 -->
> **Play doesn't work for most maps yet.** It needs a new version of EVR-Runtime that isn't out yet. Until then, **Play** refuses maps with
> scripts and tells you why, and your friends can't load them either. You can already build, save and export. This note goes away when that
> version is out.
<!-- /play-note -->

## First questions

- **How do I install it?** Unzip it, start `EchoConstruct.exe` and choose your Echo VR folder: [Quick start](#quick-start).
- **How do I make my first map?** [Your first map in ten minutes](docs/creator/first-ten-minutes.md).
- **How do I get it into the game?** On this PC: [Play your map](docs/creator/play.md). On a headset:
  [Export for Quest](docs/creator/quest-export.md). To friends, with a match of your own:
  [Share your map and host your own matches](docs/creator/share.md).
- **How do I make my own rules?** [Teams, spawns and rules](docs/creator/teams-and-rules.md), then
  [your first script](docs/creator/first-script.md).

New in this version: [release notes for 1.0.0](docs/RELEASE_NOTES_1.0.0.md).

## What it does

- **Maps.** Open the game's levels from your own install, or start from a blank room or an open floor for arena,
  social or combat. Place, move and edit objects.
- **Your own content.** Import models (`.glb`, `.gltf`, `.obj`; also `.blend` and `.fbx` when Blender is installed),
  pictures and WAV sounds. Make materials, and put your own pictures on screens.
- **Game modes.** Pick a starting point (first to a score, timed rounds, a capture point and more), add
  ready-made pieces, and change the score, the time and the rules.
- **Scripts.** Build logic from nodes. Open the game's own scripts and make your own copy.
- **Screens.** Edit the text, pictures, buttons and live values on the game's screens.
- **Lighting and speed.** Work out light and reflections on your graphics card. Visibility zones and simpler models for far
  away help a big map run faster.
- **Quest (beta).** Export arena and lobby maps for Quest too, with a report that names what was left out. Your own scripts and
  rules go along, which is new. You can export combat maps too, but that isn't finished.
  A few maps have run on a Quest 3 so far.
- **Playing together.** Send your map to friends and host the match on your own PC:
  [Share your map and host your own matches](docs/creator/share.md). Your own goals and rules count only on a server that supports custom maps.
  That part of Echo-RS is a beta. If you run a server, read [Custom maps on an Echo-RS server](docs/HOSTING_CUSTOM_MAPS.md).
- **AI assistant (optional).** Let an assistant that speaks MCP work in your open map. It is off until you turn it on.

Rough edges: only two people have played on a custom map together so far, never a whole match, and some new features have
not been tried in the game. [Known limits](docs/creator/limits.md) has the full list.

## What you need

- Windows 10 or 11 (64-bit).
- A graphics card with DirectX 12 (feature level 12.0). A ray tracing card (NVIDIA RTX, or AMD RX 6000 or newer) is
  needed only to finish the lighting; everything else works without one.
- Your own installation of Echo VR.
- About 16 GB of free disk space for the game data the editor copies on first run.

To play maps, with **Play** or from friends:

- **[EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime/releases)**. The editor can install it (**Settings > Game**) and asks first.
  Maps with scripts need a version with the new map loader; if yours is older, **Play** says so. An own build is fine if it has that loader.
  It can't run beside nEVR, which isn't supported any more.

Optional, each for one job:

- **Google's Android tools**: to compile scripts for Quest. The editor can get them after you accept the terms.
- **Microsoft C++ Build Tools** (about 3 to 4 GB): to compile scripts for Quest, together with Google's Android tools. The editor can install them. PC maps need no tools.
- **adb**, a small Google tool: to put a map on a Quest headset. The editor can download it after you accept Google's terms.
- **Blender**: to import `.blend` and `.fbx` files.

## Quick start

1. Download the zip from the [release page](https://github.com/EchoVRCE/EchoConstruct/releases) and unzip it into a folder you can write to. There is no installer and you don't need admin rights.
2. Run `EchoConstruct.exe`.
   Windows may say it protected your PC, because the program isn't signed. If you got the zip from the project's own
   release page, choose **More info**, then **Run anyway**.
   To check the zip, type `Get-FileHash` and its path in PowerShell and compare the result with the SHA-256 number on the release page.
3. The start page finds your Echo VR folder, or you choose it. Click **Copy game data**. This only reads the game folder.
4. Start a map or open one of the game's levels.

The game folder changes only when you use it: **Install...** adds EVR-Runtime after you agree, **Export** for PC adds your map, and **Play**
adds a test map and takes it out again.

[Start here](docs/USER_GUIDE.md) takes you to [your first map in ten minutes](docs/creator/first-ten-minutes.md) and lists a short page for
each job.

## Report a problem

First look at [Fix problems](docs/creator/issues-and-fixes.md), [Known limits](docs/creator/limits.md) and the issues that are there
already. Then [open an issue](https://github.com/EchoVRCE/EchoConstruct/issues) with:

1. **The version.** It is in **File > Help...**, on the page **About**.
2. **The steps**, one by one, from starting the editor to the problem. Say what you expected and what happened instead.
3. **The editor's log.** Click **Copy for a bug report** in **File > Help...** and paste it. It holds the version, your graphics card, the
   name of your map and the last 50 lines of the log. Your Windows user folder is replaced by `<home>`, but names of other folders and
   files are still in it. Read it before you post it.
4. **After a crash:** press Win+R and open `%LOCALAPPDATA%\EchoConstruct\crashes`. Attach the newest `.log` file; it is one line of text.
   Don't post the `.dmp` file beside it. It is a piece of the program's memory and can hold file names, your Windows user name and parts of
   your map. Just say that you have one.

**Never post these:** Echo VR's own log, its `config.json` (both can hold your password), and files of the game. An issue is public, and
everybody can read it.

## Build from source

See [CONTRIBUTING.md](https://github.com/EchoVRCE/EchoConstruct/blob/main/CONTRIBUTING.md) in the source repository. In short: Visual Studio 2022 Build Tools, CMake and Ninja, then
`cmake -S . -B build -G Ninja` and `cmake --build build`.

## Credits

EchoConstruct is made by the EchoConstruct contributors, and it stands on the work of these people. Thank you!

- **[EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime)** by [heisthecat31](https://github.com/heisthecat31) and contributors: loads and
  runs every custom map in Echo VR.
- **[Echo-RS](https://github.com/echo-vrce/Echo-RS)** by heisthecat31 (he_is_the_cat) and contributors: the game server for matches with
  others. The files we make for servers start from its network ids and events.
- **[nevr-runtime](https://github.com/EchoTools/nevr-runtime)** by [Andrew Bates](https://github.com/thesprockee), EchoTools and
  contributors: it ran the maps of earlier versions. Our sound bank writer and WAV reader are adapted from it.
- **[echo-symbols](https://github.com/Dualgame/echo-symbols)** by [Dualgame](https://github.com/Dualgame): names of things in the game that
  the editor can't recover itself.
- **[EchoLoader](https://github.com/EchoTools/EchoLoader)** by EchoTools: loaded the maps of our very first versions.
- **[Mr-Crumbs](https://github.com/Mr-Crumbs)**: the Quest build of custom scripts, checks of how we read the game's scripts, and research
  on how the combat levels load theirs.
- **[berg_](https://github.com/berggggg)** and heisthecat31: keep the [list of maps](https://github.com/echo-vrce/cdn-manifest) that
  players' games load.
- **Everyone who tested, reported bugs and sent tips.**
- **Ready At Dawn**, who made Echo VR.
- Built with Dear ImGui, DirectXTex, xatlas, SPIRV-Cross, the Lucide icons and other open source work:
  [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) names it all.
- Claude, thx for the vibes.

None of them is responsible for EchoConstruct or endorses it.

## Licence

EchoConstruct's own code is under the MIT licence: see [LICENSE](LICENSE). It covers only original EchoConstruct code.
[THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) has the licences of the software that EchoConstruct includes.

EVR-Runtime is under the Apache License 2.0 with the EVR-Runtime Credit Condition. It is not part of EchoConstruct: the editor downloads
it from its own release page when you agree. [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) has its full licence.

The editor's material preview uses shaders adapted from Echo VR's own shaders, solely for interoperability, so that
materials look as they do in the game. They are not original EchoConstruct work. All rights belong to their
respective owners (Echo VR's developer and publisher), and the MIT licence does not cover them. EchoConstruct claims no
ownership of them, is not affiliated with or endorsed by those owners, and will remove them on a rights holder's
request. [NOTICE](NOTICE) lists the files.

The data of echo-symbols is CC0 1.0. The editor's own names win; a leading `~` marks a name echo-symbols lists as unconfirmed.
