# First run on a clean PC

For testers. One person who has never used the editor does this with only the zip and the page Start here. Write down
where they stop, and how long each step takes. [CLEAN_MACHINE_CHECKLIST.md](CLEAN_MACHINE_CHECKLIST.md) has the technical
checks.

Nobody has walked through this yet.

## Walk through it

- [ ] Unzip into a normal folder. Start `EchoConstruct.exe`.
- [ ] The start page opens. The game folder is found, or **Choose the Echo VR folder...** accepts it.
- [ ] The copy of the game data finishes. Note the time and the disk space.
- [ ] **Start empty**, **Arena**, **Create map**: the map opens with no problems, an empty description and version 1.0.
- [ ] Drag a prop in from the **Library**. Save, close the editor, and open the map again from **File**, **Open...**.
- [ ] **Finish lighting** runs to the end. On a PC without ray tracing it says why it can't.
- [ ] **Play** says that Echo VR needs EVR-Runtime. **Open Settings** leads to **Game**, where **EVR-Runtime**, **Install...** puts it in.
      The next **Play** starts the game in the map.
- [ ] Do the page Your first map in ten minutes with a clock, without help.
- [ ] **Export**, PC, **My game**. **Show in folder** opens the right folder.
- [ ] **Export**: **A file to share** makes one zip, and **Show in folder** opens it.
- [ ] Optional: **Settings**, **Game**, **Install for me...**. Then do the steps on the page Make your first script.
- [ ] Optional: all steps on the page Export for Quest, with a real headset, and restore at the end.

## Where people get stuck

| What happens | Why | What to tell them |
|---|---|---|
| "Windows protected your PC" | the program isn't signed | More info, then Run anyway |
| Files are missing, or it won't start | started from inside the zip | unzip it first |
| The game isn't found | it is on another drive | choose the folder that holds `bin\win10\echovr.exe` |
| Not enough space | the game data needs about 16 GB | choose a folder on another drive |
| The starting maps aren't there yet | they are still being made | wait a few minutes |
| The map doesn't load in the game | EVR-Runtime is missing or damaged, or nEVR is still there | **Settings**, **Game**, **EVR-Runtime** says which |
| A friend can't see the map | no EVR-Runtime, or another file | the page Share your map |
| The script tools won't install | it needs admin approval and several GB | ask the owner of the PC, or make a map without scripts |
| Lighting can't be finished | the graphics card has no ray tracing | play and export still work, with simpler light |
| Quest: the headset isn't found | no developer mode, or the question in the headset wasn't answered | the page Export for Quest |
| Quest: no game data | it wasn't copied from the headset yet | **Get game data from headset** |
