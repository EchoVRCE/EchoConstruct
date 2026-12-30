# Put text and scores on screens

You get: signs, scoreboards and kiosks with your own words, live scores and pictures.

## Change the text on a screen or scoreboard

1. Click a screen in the map.
2. In **Details**, find **Text on this screen**.
3. Type your text. The screen in the map shows it.

This works for the game's own boards too, such as a scoreboard or a jumbotron, the big screen in the Arena. Some boxes say that the game
fills in the text. Leave those alone.

## Add a screen

1. In the **Library**, choose **Screens**.
2. Drag a **Blank screen** into the map. A small window asks for its shape.
3. Click **Edit screen** in **Details**, or double-click the screen. The Screen page opens.
4. Add things with **Text**, **Picture** and **Panel** in the bar. Drag them into place.
5. Click your map's tab at the top to go back.

**Button** in the bar copies a button that is already on the screen. For a new one, drag **Button to press** from **Screens** into the
map.

## Show a score or the clock

1. On the Screen page, add a **Text** and select it.
2. In **Details**, click **Show live value...**.
3. Pick a value: a team's score, the time left, the round number and so on.

This adds a small script to the map. For Quest it needs the script tools; see [Make your first script](first-script.md).

The countdown, the round number and overtime haven't been tried in the game yet.

## Use your own picture

Choose **Picture** on the Screen page, then **Choose a file...**. To change it later, click **Change the picture...** in **Details**.
The picture goes inside the map. Own pictures on screens haven't been tried in the game yet.

## Kiosks

A kiosk is one object with several pages. In **Details** you choose which page the map shows while you work. In the game,
the kiosk decides that itself. The page the editor shows first is a guess.

## What can go wrong

- **A screen of the game is empty or black in the editor.** Most screens show. Some don't, because the game fills them during play or
  hides them at first. Screens on the player's view don't show in the map. **All screens** in **Window**, **Screens** lists every one.
- **The text is refused or cut off.** Each text has a limit. Use fewer letters.
- **I clicked a kiosk and got another part of it.** Click the screen's name in **Scene** instead.
- **The value I want is grey.** It needs more room than this text has, or this kind of match doesn't have it.
- **The screen is dark for a moment.** It is still loading. It fills in by itself.
- **Two screens changed at once.** They share one layout. **Details** says so and takes you to the original.
- **A screen isn't where it is in the game.** The game moves some screens while it runs, such as those on a player's arm.
- **Something on a game screen stopped working.** The game finds some parts by name. Press Ctrl+Z, and leave that part in.
- **The scoreboard says 00 in the editor.** That's right. Real scores show only in a match.
