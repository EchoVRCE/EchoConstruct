# Movers and paths

The animated mover (the stock tube-door mechanism, on any object) and mover paths. Prefabs and the door starter: `ec_docs {"topics":["doors"]}`.

## The animated mover (any object, the stock tube-door mechanism)
The arena's tube doors slide by engine platforms: each door carries two CPlatformCR rows, `platformcomponent_open` (from its place to the open point) and `platformcomponent_close` (back), linear, stopping at the end; a script runs one with Enable Platform. The animated mover gives any object that pair, so the engine moves it smoothly and its collision follows (a movable import carries a body).
A prefab (`ec_docs {"topics":["doors"]}`) builds all of this in one step; the parts:
1. Rows: `{"op":"mover.make","ids":["$door1","$door2"],"offset":[0,0,-3],"duration":2}`, or GUI: select the objects, then Details, **Animated mover**, Open offset and Duration, **Make animated mover**. One undo step for all of them; an imported Static model is made movable first (same ids); running it again replaces the rows. Speed = |offset| / duration (the platform's metres per second).
2. Graph, one per object, on the level host (`mover.make` with `open_on`/`close_on` builds it in the same step):
```
{"label":"Door 1","graphs":[{"graph":"door1","starter":"mover","attach":"level_host","params":{"object":"$door1",
 "open_on":"0x8fea3716c99b8122","close_on":"0x6f884020dc2e8d0c","auto_close":0}}]}
```
- How it runs: every headset hears `open_on` itself (the game's round events and state entries such as `main_loop_enter` reach every headset), stops the close row and enables the open row (EnablePlatformNode, as stock script e67361bf does, with no relay), and its platform slides the object. `close_on` does the reverse. A `door_open` flag guards both, as the stock door's flags do: a repeated open or close does nothing, so the slide never restarts.
- `auto_close` above 0: the graph closes it that many seconds after the open (give at least the duration). 0 leaves it open.
- `validate` warns `VAL.EVENT.NO_SENDER` for a graph listening to an event nothing sends (no trigger, button or graph on the level, no stock script, not the game), such as a minted relay with no sender. Events a stock script sends or listens for count as sent, and so do the ones the game or its server raises itself (a player joins, a grab, a death, a zone).
- Refusals: `UI.MOVER.ARGS` (zero offset, duration not above 0), `UI.MOVER.PARENTED` (platform points are in the parent's frame; stock platforms are all unparented), `UI.MOVER.STATIC` (a stock Static model).
- Limits of the stock mechanism: linear speed only (no easing); no rotation (the platform's rotation fields spin continuously and are 0 on every stock row); a close fired mid-slide snaps the object to the open point first. For easing, use the door starter (`ec_docs {"topics":["doors"]}`).

What opens it: `mover.opens {id, opens:near|round_start|event, ...}` changes it later. `{"op":"mover.opens","id":"$door"}` alone makes the deleted zone of a `near` door again.

## Paths: mover.path

One object travelling through 2 to 16 points is `mover.path {id, points, from_here?, seconds, loop?, start_on?}`: one stock
platform row per leg (platformcomponent_path_<k>, the tube door row form) and one driver graph of stock nodes on the level
host (On Event, then per leg Enable Platform and a Delay of the leg's time plus 0.05 s). `seconds` is one number for the
whole trip at one speed, or one per leg; `loop` is once, back_and_forth (default) or loop. Calling it again replaces the
path (a Slide's rows and graph too) in one undo step. `ec_read {"k":"mover_path","id":"a:<id>"}` reads it back. A graph
that also moves other objects (stock tube doors) is refused: UI.PATH.SHARED_DRIVER.

