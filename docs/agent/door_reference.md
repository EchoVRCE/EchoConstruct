# Door reference

What the door starter writes with Transform Set Position, and which stock events start, restart and reset a round (arena-family levels), who sends them, and which one triggers a door.

## Transform Set Position
- Inputs: `actor`, `transform` (symbol), `space` (int), `position.x/y/z`.
- `transform`: the null symbol `0xffffffffffffffff`. All four proven stock uses write exactly this (78a2b7d0, 8325751e, a4e4e61b, fa27233e) [V]. It is not a component name. It means the actor's own root transform [I].
- `space` is 0 in every proven use except a4e4e61b, which uses 2 [V].
- Proven position forms [V]:
  - `position.z`: a literal, a variable or an expression.
  - `position.x/y`: only a zero literal, a variable or an expression. A non-zero literal x or y is unchecked, so wire it (the starter does).

## Stock round events
Order, from the stock rules script 08317e89 (state machine, server only) [V]:
1. Team room: `nevt_round_start` (sent by R15NetSendEvent to self and all peers), then `evt_round_start`. The doors' networked flags are closed.
2. About 4.5 s countdown, then pre-launch. The outer door flag opens, then scoring is enabled.
3. Sudden death / new round: `nevt_round_restart`, then `nevt_round_start`, then `evt_round_start`. The doors close again.

| Event | Sent by | Received by |
|---|---|---|
| `nevt_round_start` | the rules script, from the server, to every headset [V] | every headset [I] |
| `nevt_round_restart` | the rules script [V] | 28 stock scripts; the reset itself runs on a dedicated server only [V] |
| `nevt_open_team_doors`, `nevt_close_team_doors` | no stock script; the engine [I] | c7a0b270 [V] |
| `nevt_launch_catapult` | the launcher script cea83dc6 (a relay of its button), maybe the engine [V/I] | cea83dc6 [V] |
| `nevt_round_reset` | no stock script [V] | 4ddac101, cdfb3188 [V] |
| `nevt_launch_sequence` | nothing in stock references it [V] | nothing [V] |

- A level-host graph runs on every headset. Gate server-only work behind Branch on R15NetGameExpression.isserver, as the door starter does.
- For a door, `nevt_round_start` is the proven trigger. Test the engine-sent ones (`nevt_open_team_doors`, `nevt_launch_catapult`) in Play.
