# Start here

EchoConstruct is a free editor for Echo VR. You can make your own maps, change the rules of a match, add your own
models and sounds, and play the result on PC. Quest support is a beta.

This page takes you from the download to your first map. After that, pick the page for the job you want to do.

## What you need

- Windows 10 or 11, 64-bit.
- A graphics card that supports DirectX 12.
- Your own copy of Echo VR. EchoConstruct doesn't include any game files.
- About 16 GB of free disk space. The editor copies what it needs from your game once.

Only for some jobs:

- **Playing your map**: [EVR-Runtime](https://github.com/echo-vrce/EVR-Runtime/releases), which lets Echo VR load custom maps. The editor can
  install it. Maps with scripts need a version with the new map loader.
- **Finished lighting**: a graphics card with ray tracing (NVIDIA RTX, or AMD RX 6000 or newer). Without one you can still
  build, play and export, with simpler lighting.
- **Scripts on Quest**: Microsoft's script tools, about 3 to 4 GB, and Google's Android tools. The editor can install both. PC maps with
  scripts don't need them.
- **`.blend` and `.fbx` models**: Blender.
- **Quest**: a headset with EVR-Runtime, in developer mode, and a USB cable.

## Install

1. Unzip the whole download into a folder of your own. Don't start the editor from inside the zip.
2. Start `EchoConstruct.exe`. Windows may say it protected your PC, because the program isn't signed. If you got the
   zip from the project's own release page, choose **More info**, then **Run anyway**.
3. The start page opens. If it says "Find your Echo VR folder", click **Choose the Echo VR folder...** and pick the folder that holds
   `bin\win10\echovr.exe`.
4. Click **Copy game data**. The editor only reads your game folder. After that it makes the starting maps, which takes
   a few more minutes. You only wait for this once, and again after a game update.

## Make your first map

Follow [Your first map in ten minutes](creator/first-ten-minutes.md). You get a small arena with two goals and a disc, and you
play in it. Each step is one click.

Did you use an older version? [If you know the old layout](creator/from-the-old-layout.md) shows where everything went.

## The screen

- **Scene**, on the left, lists everything in your map.
- **Details**, on the right, shows the settings of what you clicked. Click empty space and it shows **Map settings**: the
  name, the rules, the teams, the sky and the sound.
- **Library**, at the bottom, is where you add things.
- The **bar** at the top has the tools you use most.
- The bottom right corner shows how many problems your map has, if there are any. Click it to see and fix them.

These parts stay where they are until you move them. Drag one by its name: arrows show where it can go, beside the map, beside
another window or onto one as a tab. Let go anywhere else and it floats. The small button beside its name does the same without
dragging. **View options**, then **Reset layout**, brings the first screen back. Closed one? It is in **Window**.

**Window**, in the title row, has bigger views for more room: **Materials**, **Script**, **Screens**, **Lighting** and others. They are
closed at first, and a simple map needs none of them. They float or dock in the same way. **Reset windows** closes them all.

## When you are stuck

- Press Ctrl+K and type what you want in plain words, such as "copy", "score" or "light". The search takes you there and
  shows where it lives.
- Something vanished? Click **Show all** at the top of **Scene**.
- Click the problem count at the bottom right. Most problems have a button that fixes them.
- **File**, then **Help...**, has this guide and the log.
- There is no support. You can [report a problem](https://github.com/EchoVRCE/EchoConstruct/issues), without a promise that it gets fixed.
  [Fix problems](creator/issues-and-fixes.md#if-it-still-doesnt-work) says how, and what never to post.

## Which page do I need?

A good order for a beginner: your first map, then **Play your map**, then **Share your map**. After that teams and rules, your first script
and, if you have a headset, Quest. For a game mode of your own, start with [teams and rules](creator/teams-and-rules.md) and add
[a script](creator/first-script.md) for what the ready-made rules can't do.

Start:

- [Your first map in ten minutes](creator/first-ten-minutes.md)
- [If you know the old layout](creator/from-the-old-layout.md)

Build:

- [Place and arrange things](creator/place-and-arrange.md)
- [Bring in your own models, pictures and sounds](creator/import-your-own.md)
- [Light your map](creator/lighting.md)
- [Set up teams, spawns and rules](creator/teams-and-rules.md)
- [Add triggers, hazards and launch tubes](creator/triggers-and-hazards.md)
- [Put text and scores on screens](creator/screens.md)
- [Make your first script](creator/first-script.md)

Make it run well:

- [Draw only what players can see](creator/visibility-zones.md)
- [Use simpler models far away](creator/detail-levels.md)

Play and share:

- [Play your map](creator/play.md)
- [Export for PC](creator/export-pc.md)
- [Export for Quest (beta)](creator/quest-export.md)
- [Share your map and host your own matches](creator/share.md)
- [Custom maps on an Echo-RS server](HOSTING_CUSTOM_MAPS.md)

When you need it:

- [Fix problems](creator/issues-and-fixes.md)
- [Known limits](creator/limits.md)
- [Use an AI assistant](creator/ai-assistant.md)
