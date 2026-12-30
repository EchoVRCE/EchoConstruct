# Clean PC checklist (10 minutes)

For anybody who tests a release. Use a PC that never had EchoConstruct, Visual Studio or Python on it. Echo VR should be installed.
You need the zip, nothing else. Write down the Windows version, the graphics card and every box that fails.

Before you give the zip away, `tools\package.ps1` must have ended with `RELEASE READY` on the PC that made it.

## Start it (3 minutes)

- [ ] Copy the zip to the PC and unzip it into a new folder. Any folder will do, also one with a space or a letter like ü in its name.
- [ ] Start `EchoConstruct.exe`. Windows may say that it protected your PC. Choose **More info**, then **Run anyway**. Write down what
      Windows or the virus scanner really said.
- [ ] The editor opens. No message about a missing DLL, and nothing has to be installed first.
- [ ] Right-click `EchoConstruct.exe`, **Properties**, **Details**: the version is 1.0.0. **File**, **Help...**, **About** in the
      editor says the same.
- [ ] The start page finds the game, or takes the folder that you choose. Click **Copy game data**.

## While it copies (3 minutes)

- [ ] Open **File**, **Help...**, **Guide**. Start here opens, and three links on it open their pages.
- [ ] Open `docs\USER_GUIDE.md`, `NOTICE`, `THIRD_PARTY_NOTICES.txt` and the folder `licenses` from the unzipped folder. All are there.
- [ ] Look at the folder of the program: the editor wrote no new files into it. Its own files are in `%LOCALAPPDATA%\EchoConstruct`.
- [ ] Note how long the copy took and how much disk space it used. If it isn't done after 3 minutes, let it run and come back.

## Make a map (4 minutes)

- [ ] Under **Start empty**, click **Arena**, then **Create map**. Drag a prop in from the **Library**. Save, close the editor, start it, and open the map again.
- [ ] Press **Play**. If EVR-Runtime is missing, **Open Settings** leads to **Settings**, **Game**. **Install...** says what it adds
      before it does. Press **Play** again.
- [ ] The game starts in your map, with the prop. After you quit the game, no test map is left in `bin\win10\plugins\echomaps\maps`.
- [ ] **Export**, PC: with **A file to share**, a zip is where **Show in folder** opens, and its `INSTALL.txt` says how to play the map.

## If something fails

Take a picture of the message. Then open **File**, **Help...**, **Log** and copy the last lines. Send both with the number of the step.

## Longer checks, when there is time

- [ ] A PC without a ray tracing card: **Play** and **Export** work, and the lighting button says why it can't run.
- [ ] A map with finished lighting from 0.2.1 opens, says that its lighting has to be finished once more, and saves.
- [ ] A PC without the game: the start page asks for the folder, refuses an empty one with a plain message, and nothing crashes.
- [ ] The script tools install when the editor offers them. A changed script value works in the game.
- [ ] With a headset: **Export**, Quest, **Put it on my headset**. The map runs. **Take it off** puts everything back. The headset needs EVR-Runtime.
      After this the word "beta" can go.
- [ ] The whole walk of a new user: [FIRST_RUN_CHECKLIST.md](FIRST_RUN_CHECKLIST.md).
