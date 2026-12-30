# Gamemode required objects

What a gamemode needs placed in the level, and how to meet a requirement no stock part covers.

## Required objects (blocking unless marked)
- Arena: 2 goals, disc, rules actor, netsettings, spawns, spectator camera
- Combat: rules actor, combat mode script, weapons owner, loadout terminal (warning)
- Capture point / Payload: Combat's, plus a capture volume / a cart and 2 track points
- Social: spawn, spectator camera
`validate.fix` adds spawns, kits; rest: `ec_docs {"topics":["objects"]}`.

## Mode requirements without a stock part
A requirement's warning names the stock part it checks. For arena, `ARENA.TUBES` counts the launch tubes (the
launcher and button scripts, their platforms and the ten named exits). What they carry, from the stock scripts:
- the launch itself: grab, press, the platform's launch and return, lit once the rules script opens the outer door;
- most likely the engine's bot routes and launch time (exits hold the AI waypoints): unverified.
Spawning (`ARENA.SPAWNS`), the round start and countdown (the rules script) and scoring (`ARENA.GOALS`) do not use
them. A custom entry route (spawn room, tunnel, goal) keeps every blocking arena check green; the warning stays,
because nothing short of Play shows a match starts that way. Test with Play and keep spawns, goals and rules.

## Goal zones
A goal (CR15FlagBaseCR) scores through eight volumes: the goal box, the shot-on-goal sphere, score zones 0-2 and
the goal sphere, plus the respawn box and sphere a dropped flag returns to. Size 0 means unused; a
map may use any of them. They follow the goal when it is moved, turned or mirrored.
`mode.goal_zones {id}` lists them in world space; `mode.goal_zone_set {id, zone, center?, half?|radius?}` moves or
resizes one, in world space, as the Goal card's viewport handles do:
```json
ec_edit {"ops":[{"op":"mode.goal_zone_set","id":"$sel","zone":"score_zone_0","radius":6}]}
```
