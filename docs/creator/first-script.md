# Make your first script

You get: a spot in the map that plays a sound when a player goes in. No typing of code.

A script is a chain of boxes called nodes. The first one says when. The next ones say what.

For one simple thing, such as a sound or a door, you don't need this page. A **Trigger zone** can do it with
[Pick what happens](triggers-and-hazards.md). Make a script when you want more than that.

## Before you start

You can build a script, play the map and export it for PC right away. Only scripts on Quest need Microsoft's script tools, once:

1. Choose **File**, then **Settings...**, then **Game**.
2. Beside **Script tools**, click **Set up...** if you see it, then **Install for me...**. This downloads 3 to 4 GB, and Windows asks
   for permission.

## Make the script

1. In the **Library**, click **Gameplay**.
2. Drag a **Trigger zone** into the map.
3. In **Details**, open **Zone**. Under **When a player enters**, click **Pick what happens**.
4. Click **Start my own script**. The Script page opens. The node **When something happens** is there already, set to your zone.
5. In the list on the left, type `sound`.
6. Click **Play a sound**. The node appears.
7. In **Details**, pick a sound.
8. Drag from the right edge of **When something happens** to the left edge of **Play a sound**. A line joins them.
9. Read the line at the bottom. It should say "No problems in this script".
10. Click your map's tab at the top to go back.
11. Click **Play** and go into the zone.

Nobody has tried a zone that starts something in the game with this version yet. Tell us if you hear the sound.

## Give any object a script

Click the object. In **Details**, under **Script**, click **Add script**, then **Empty script** or a finished one, such as a door, a
round timer or a teleport.

You find the same ones under **Scripts** in the **Library**. There you click a tile, then the object that should run it, or **Run it for
the whole map**. Then set the values in **Details**.

**Doors and other things that move:** a model you place is fixed scenery at first. A script can't move it in the game, and if the
script hides it, its wall stays solid. Let scripts move it first. If you forget, **Check map** and the step's own settings say so,
and **Let scripts move it** there puts it right.

**Things that disappear:** **Show or hide an object** takes away only the picture. The object stays solid. Add **Turn collision on or
off** right after it, switched off when you hide the object and on when you show it. A trigger zone's **Hide an object** does both for you.

**Lights:** a light you place belongs to the map, not to an object, even if it is attached to one. Steps that change an object's
light do nothing with it. The game's own scripts use **Change a light's colour**. Nobody has seen that work in a map made here yet.

## Change one of the game's own scripts

Click an object that runs one. Under **Script** in **Details** you can change its values. **Reset** puts one back. A value marked
"PC only" does nothing on Quest.

To change what the script does, click **Edit**, then **Make my own copy**. You can also switch the script off for this map, or replace
it with one of yours. Not every script can be opened as nodes. The editor says so when it can't.

## Make it work for everybody in a match

Every player's game runs your script, and so does the server. What a step does stays in the game that ran it, with few exceptions.

| What your script does | Where to put it |
|---|---|
| Lights, sounds, effects, animations, texts, moving a model or switching it on and off | In every game: **not** behind **Is this the server?**. On a game server nobody sees what only the server does |
| Points, rounds, shared values, damage, returning to the lobby | Behind **Is this the server?**, or it counts once for every player |
| Moving the disc or another loose object | Behind **Is this the server?**. Everybody sees it move |

If the server decides and the players must see it, let it tell them:

1. Behind **Is this the server?**, add **Send an event to all players**. You can make up your own event there: give it a new name.
2. Start a second chain with **When something happens**, pick the same name, and switch the lamp there.
3. For something that stays, such as a lamp that is on, also set a shared value behind the check. Read it in a chain that begins when
   the map starts. A player who joins late gets the value, but not the event.

**Play** doesn't show this mistake: there your own game is the server. **Check map** warns you about the usual cases.

## What can go wrong

- **It does nothing.** On the Script page, click **Why didn't it run?**.
- **It does nothing on Quest.** Look at the last page of Export: it names every script that was left out. See
  [Export for Quest](quest-export.md). New: tell us if something doesn't work.
- **A node is grey.** It can't be used yet. These sit in one closed group at the end of the list.
- **It works alone but not with friends.** Every player's PC runs the script, but only the host may change the score, the
  round or a shared value. The editor warns you about this and can add the check. Test with a second player.
- **It begins too early.** A script begins when the map loads, about a minute before play. To begin with play, start with
  **When something happens** and pick `nevt_new_round_started`. It comes again after a goal.
- **A zone doesn't say who went in.** Its event only says that somebody did. Ask for each player whether he is in the zone: in the list on
  the Script page, type `in volume`.
- **Players who join late see something else.** They missed what happened before. Test this too.
- **The map is slow to export.** Scripts are built at that moment. Later exports are quicker.
