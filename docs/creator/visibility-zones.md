# Draw only what players can see

You get: a big map that runs faster, because the game skips rooms that players can't see from where they are.

A small open map doesn't need this. Try it when a map with several rooms is slow.

The editor doesn't make these zones for you. You place them and say what can't be seen from each one. A copy of a game level
starts with that level's own zones.

## Hide one room from another

1. Select the objects in one room.
2. In the **Library**, choose **Gameplay**, then **Visibility zone**. It fits itself around what you selected.
3. Make it cover every place in the room where a player can be. Draw it right up to its walls,
   or up to half a metre into them.
4. Do the same for the next room.
5. Click the first zone. In **Details**, **Areas** lists the other zones.
6. Take the tick away from the room that players can't see from here.
7. Fly into the first room.
8. Choose **View options**, then **What players can't see from here**. You now see what the game will skip.

Hiding works in one direction. Do steps 5 and 6 for the second zone too.

**Reset** in **Areas** gives a zone its first settings back.

## What is hidden

- Objects that stand still and lie wholly inside the hidden zone. Your own models and shapes count too.
- Objects that move, such as the disc, always stay visible. So does anything that sticks out of the zone.
- Where zones overlap, the more generous one wins. If any zone around the player shows something, it is drawn.
- The walls, floor and ceiling between the player and a hidden room stay too.
- In a map you started empty, places outside all zones are always drawn.

You can also set one object to **Always visible**, or tie it to certain zones. This is in its **Details**, under **Advanced**, **When it is
drawn**. Most maps don't need it.

## What can go wrong

- **Something disappears while you play.** You can see it from a spot where its zone is hidden. Tick that area again, or set the
  object to **Always visible**.
- **Nothing is hidden.** Another zone around the player still shows it, or the object sticks out of its zone. **Check map** says
  when a zone hides nothing.
- **Less is hidden than I expected.** This happens in game levels with many turned zones. **Check map** tells you.
- **I can't add another zone.** A project holds up to 256 zones of your own. Delete one or join two.
- **A room behind a door is missing.** If you hide a room that players can see through an open door, **Check map** warns you. It
  doesn't notice cracks a few centimetres wide, so look for those yourself.
- **It is black in one spot of a game level.** Some spots there lie in none of the level's own zones, and a zone you draw across
  them and a level zone doesn't change that. The original game shows black there too.
- **The editor says it draws everything.** It couldn't build the zones and tells you why. Nothing is missing, the map is
  just slower.

Look at the result in the game before you share the map. Nobody has tried zones that a user made in a real match yet.
