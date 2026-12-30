# Set up teams, spawns and rules

You get: two teams that start in the right places, and a match that ends the way you want.

## Place the spawns

A spawn is the spot where a player starts. Each team needs at least 5 and can have up to 16.

1. In the **Library**, choose **Gameplay**.
2. Drag a **Blue spawn** or an **Orange spawn** into the map.
3. Turn it so its arrow points where the player should look.
4. To change its team later, click it and use **Team** in **Details**.

If a team is short, the problem list says so. **Add spawn points** adds what is missing next to the others.

Build one side first. Then select it and choose **Arrange**, then **Mirror...**, to make the other side. Leave
**Swap teams** on, so that the mirrored spawns and goal belong to the other team.

## Move the goals

1. Click empty space to see **Map settings**, and open **Teams**.
2. Under **Goals and disc**, click **Blue goal: 1**. The goal is now selected.
3. Click **Move** and drag an arrow. The place where the disc scores moves along.
4. Do the same for **Orange goal: 1**.

You can add goals too: copy one with Ctrl+D, or drag **Goal** from **Gameplay** in the **Library**. On a server that supports custom maps
every goal counts, up to 64 in a map. Nobody has seen an added goal score in the game yet, and with **Play** it may not score.

You can copy the disc in the same way. A copied disc scores only when the map's scripts run the match. The server does that by itself for
a map with goals and more than one disc.

In a match with others, your goals and your own rules count only on a server that supports custom maps. See
[Play it together](share.md#play-it-together).

## Set the rules

1. Click empty space to see **Map settings**.
2. Open **Game mode** and click a kind.
3. Change the score that wins, the round length and overtime. Which ones you see depends on the kind. You can change them again later.

You can start from these:

- **The game's own**: the rules Echo VR has for this kind of map.
- **Arena**: **First to N** goals, **Rounds**, **Zone points** or one **Timed round**.
- **Combat**: timed rounds with or without a score limit, **Zone points**, or a **Capture point**.
- **Custom (empty)**: the game's own rules, until you add pieces.

**Rounds** in an Arena is the most that are played. As in the game, the match is over once a team has won half of them: a match of 2 rounds
ends after the first round somebody wins, one of 3 after a team's second win. To play every round, turn off **Over once a team has half the
rounds**, right below **Rounds**.

A lobby has no score and no clock. It is just a place to meet.

**More kinds...** has a few more. For a cart to push, start with the map **Push the cart** in **File**, **New map...**.

On Quest, kinds with their own script, such as **First to N** and **Zone points**, need Google's Android tools. Without them, **First to N**
becomes a score lead of N, and **Zone points** doesn't work. See [Export for Quest](quest-export.md).

Nobody has played these with several people in the game yet.

**Players in a team**, on the same page, sets 1 to 8 players. It counts on a server that supports custom maps. More than 5 work only if the
person who runs the server allows it.

## What a server doesn't take from your map yet

This is about matches on a server that supports custom maps:

- **A capture point**: the first team to win two rounds wins the match. The game's own script has that number built in, so there is no
  setting for it.
- **Private matches**: your values are what the players' rules screen starts with. What they change there counts.
- **A payload's top speed and its speed with 2 to 4 pushers**: set them in **Game mode**, **All score and time rules**, **Payload**. The
  game takes them from there, not from the cart's **Details**. One pusher always gives the top speed set there; the game's rules have no
  value for one. The cart's other values in **Details** count.

**Goal points, score zone 1** in the rules belongs to **Score zone 1** in the goal's **Details**, and zone 2 to **Score zone 2**. Zone 3 is
everything farther away than that.

Changed weapon values, such as damage, do count. The server keeps them within limits, and the last page of **Export** names what it cuts. It
doesn't use a list of weapons of your own.

## Add more rules

Open **Messages and extra logic** in **Game mode** for ready-made pieces, such as points when something happens, a message on
a screen, or a sound when a team scores. Click **Add a rule...** or **Add a display...** and pick what sets it off.

For anything else, [make a script](first-script.md).

A script of your own starts with the map, while the players still look at the loading screen. Begin a countdown at `nevt_new_round_started`, the
moment the players are launched. In an Arena it comes again after every goal. In a mode without the game's rules, begin at
`delegate_onlobbymemberspawned`: a player's game is in the map then.

**Team counter** and the points of **Zone points** and **Button points** start at 0 in every match, a rematch included. To start at 0 in every
round, turn on **each_round** in the **Team counter**.

## Change what players wear

In **Map settings**, open **Players** to see the game's outfits and make your own version of one. Nobody has seen an own
version work in the game yet.

## What can go wrong

- **The match doesn't start or score.** The disc, a goal or another piece the match needs was deleted. Look at the problem
  list and click **Restore**.
- **A private combat match never begins.** It waits until both teams have pressed ready. If your map has no ready buttons, nobody can.
  In the **Library**, choose **Screens** and drag a **Match podium** into the map: it has buttons for ready and for changing teams, and
  needs combat rules in the map. Nobody has tried a podium added this way in a real match yet.
- **"No object sends this event" or a missing pick.** A rule piece waits for something that isn't in the map. Choose it again.
- **Bots walk into walls.** Bots don't work on combat maps, or on arena maps with a changed layout.
- **More than two teams, or a score for each player.** The game can't do that.
- **It works alone but not with friends.** Alone, your PC is the host, and that hides mistakes. Always test with a second
  person. Own game modes have hardly been tested with several players.
