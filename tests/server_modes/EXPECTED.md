# What each made-up mode must do in its play

Written 25 December 2026, before the first run of any of them. For each mode: `<mode>.ecgraph` (the graph as the editor makes it), `<mode>.program.json` (its server half), `<mode>.play.tsv` (made-up players) and `<mode>.out.txt` (what the program did in the interpreter, equal to these tables). Nothing here comes from the game. Times in seconds; a step that looks every 0.1 s may answer up to 0.2 s late, and each wait may come one frame late.

## tag
Whoever is within 1.5 m of "it" becomes "it"; nobody can be tagged for 2 s after. 60 s, then "it" has lost.

| Time | Expected |
|---|---|
| 0 to 3 | nothing: one player only |
| about 3.2 | `tag_it = 2` |
| about 10.1 | event `tag_passed`, `tag_it = 5` |
| about 12.2 | event `tag_passed`, `tag_it = 2` (they still stand together, 2 s are over) |
| about 20.4 | `tag_it = 5`: slot 2 left, the next player takes over, no event |
| 63 | `tag_loser = 5`, event `tag_over` |
| 70 on | nothing, though slot 7 stands beside slot 5 |

## race
Three gates in order, two laps. `race_passed` holds four bits a player: slot 1 counts by 16, slot 3 by 4096.

| Time | Expected |
|---|---|
| 0, 1, 2 | `race_countdown = 3`, 2, 1 |
| 1 | nothing for slot 1 in gate 0: too early |
| 3 | `race_countdown = 0`, event `race_go` |
| 4 | `race_passed = 4096` |
| 5 | `race_passed = 4112` |
| 6 | nothing: slot 3 skipped gate 1 |
| 7 | both players in the same moment: 4128, then 8224 |
| 8, 9, 10 | 12320, 16416, 20512 |
| 11 | 24608, `race_winner = 3`, event `race_won` |
| 12 to 15 | 24624, 24640, 24656, 24672, and no second winner |

## door
A blue player on plate 0 and an orange one on plate 1 for 2 s: the door is away for 5 s. After three times: won. Every game and the server move their own door by `door_open`, looked at each 0.25 s, so it goes off or on up to 0.3 s after the flag.

| Time | Expected |
|---|---|
| 5 | `door_solved = 1`, door off, `door_open = 1` |
| 8 | event `door_closing` |
| 10 | door on, `door_open = 0` |
| 12 | the same again with `door_solved = 2`; 15; 17 |
| 18 to 25 | nothing: slot 1 left within the 2 s, then the two stand on each other's plate |
| 27 | `door_solved = 3`, door off, `door_open = 1`; 30 event; 32 door on, `door_open = 0` |
| 32 | event `door_won`, then nothing |

Corrected after the first run and before the second. In the first version the parts of the timeline were clips, and the door was switched and `door_closing` sent 61 times. That was a fault in the cutting tool, repaired since (f3a475ea9): in the game such a step acts once and then holds its place. By then the parts had been made ordinary steps, and they stay so: a round ends 0.5 s earlier than first written and slot 1 leaves at 18, not 19. Survival changed likewise; its times stay. Cut again with the repaired tool, all seven modes give the same programs and results.

## infection
| Time | Expected |
|---|---|
| about 5.4 | `inf_sick = 2`, `inf_healthy = 2` |
| 8 to 8.3 | `inf_sick = 18`, `inf_healthy = 1` |
| 10 to 10.3 | `inf_sick = 82`, `inf_healthy = 0`, `inf_over = 1`, event `inf_won`; slot 6 is near slot 4 only |

## hide
| Time | Expected |
|---|---|
| 0 to 9 | `hide_countdown` 10 to 1, once a second; at 0, 2, 4, 6, 8 stun of slot 0 for 2 s |
| 5 to 7 | nothing for slot 1 near the seeker: hiding time |
| 10 | `hide_countdown = 0`; just after, `hide_found = 0` |
| 12 to 12.3 | event `hide_seen`, `hide_found = 2` |
| 15 to 15.3 | event `hide_seen`, `hide_found = 6`, `hide_over = 1`, event `hide_won` |

## survival
| Time | Expected |
|---|---|
| 0, 8.5, 17, 25.5, 34 | `surv_wave` 1 to 5, each with event `surv_warning` |
| 3 to 8 | ten times 10 health from slot 0: 90 down to 10, then 1 |
| 12 to 14 | four times from slot 1: 90, 80, 70, 60; none from slot 0, who left |
| 42.5 | `surv_over = 1`, event `surv_won`, then nothing |

## objects
500 copies of one script, each with a wait of 0.1 s: in 10 s about 500 times 99 moves, 47,000 to 50,000, no fault and no dropped event.
