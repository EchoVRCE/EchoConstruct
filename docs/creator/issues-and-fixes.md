# Fix problems

You get: a map with nothing left to fix.

1. Click the problem count at the bottom right. **Check map** opens and can stay open while you work. If there is no count, nothing
   is wrong.
2. Click **Fix what is safe to fix**.
3. Read the first line that is left. It says what is wrong in one sentence.
4. Click **Show me** to go to the object.
5. Click the button on the line, if it has one. Undo takes the fix back.
6. Go on until the list is empty.

Most problems don't stop you. You can still play and export, and the editor says what is left. A problem stops you only when
the file can't be made at all.

Lighting isn't in this count. It has its own button, **Finish lighting**.

## Fix buttons

These add or repair something:

- **Add spawn points**: adds missing spawns next to the others.
- **Add missing parts**: gives an object what it needs to work.
- **Restore**: brings back a missing piece of a ready-made set.
- **Make it solid**: stops players from falling through.
- **Set distance**: makes a silent sound audible.
- **Let only the host count it**: lets only the host change the score, so that one goal gives one point.
- **Build**: makes the rules again after you changed them.

These remove something, so read the line first:

- **Remove part**: takes out a rule that can't work here.
- **Remove old rules**: switches off rules from an earlier try.
- **Delete unused**: deletes materials that nothing uses.

## Common problems

- **A team needs more spawns.** Each team needs at least 5. Click **Add spawn points**.
- **A goal or the disc is missing.** Press Ctrl+Z, or click **Restore**.
- **The disc can't score, a goal counts once, or nobody can take a capture point.** The map runs without the game's own rules, which
  do this. Click the button on the line, or do it in [your script](first-script.md).
- **An object isn't solid.** Click **Make it solid**.
- **"Not tested in game yet".** The part is finished, but nobody has seen it work in a match. See [Known limits](limits.md).
- **The script tools aren't installed.** Only scripts on Quest need them. Click **Install them**, or go to **Settings**, **Game**, and click **Install for me...**.
- **The map is too big.** **Size** in **Check map** shows how full it is. **The heaviest objects** there shows where to start.

## If it still doesn't work

There is no support, but you can report a problem as an [issue on GitHub](https://github.com/EchoVRCE/EchoConstruct/issues). Nobody promises that it gets fixed.

1. Look at [Known limits](limits.md) and at the issues that are there already.
2. Choose **File**, then **Help...**, then click **Copy for a bug report**, and paste it into the issue. It holds the version, your graphics
   card, the name of your map and the last lines of the log. Names of folders and files can be in it, so read it first.
3. Write down each step that leads to the problem, what you expected and what happened.
4. After a crash, press Win+R and open `%LOCALAPPDATA%\EchoConstruct\crashes`. Attach the newest `.log` file. Don't post the `.dmp` file
   beside it: it can hold file names, your Windows user name and parts of your map.

**Never post** Echo VR's own log or its `config.json`, which can hold your password, and never files of the game. An issue is public.
