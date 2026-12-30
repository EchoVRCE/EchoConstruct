# What an object needs

Each object kind has needs: what it must have to work in the game. A need answers Met, Unmet or Unknown for one
object, and names the missing thing by its real name. Check map lists every Unmet need as `OBJ.NEED.<id>`, and the
agent reads the same answers.

- Read `needs` with `ids` to see every need of those objects, or with no ids to list each object that has an Unmet
  need. `where` is `any`, `met`, `unmet` or `unknown`; `max` caps the list.
- Each need gives `state`, `detail` (the missing thing), its fix kind, and the built-in finding codes that already
  cover it (`covered_by`). Check map hides a covered need, so the same lack is never listed twice.
- An Unknown need always says why, and what to do so it can be checked.
- `create {from:{kind}}` returns the new object's `needs`.

Fixing:
- `needs.fix {id | ids, need, value?}` applies the need's fix to every object named, as one undo step. It refuses
  the whole step, naming the object, when any one of them cannot take it.
- `add-component`, `set-default` and `place-kit` fixes need no value; Check map offers them as one-click fixes and
  "Fix all safe" runs them.
- A `pick` fix needs `value`: a number, the name Details shows for the value (a team: `Blue`, `Orange`,
  `No team`), an event or sound name, or `"actor:<nodeid>"` for an object. A value that is none of these is
  refused with E_ARGS in real words, for example `"Purple" is not a teamid; choose Blue, Orange or No team`.
- `place-kit` places the kit that holds the missing role (a disc, for a goal) once, missing pieces only, however
  many objects asked.
- `open-panel` and `attach-graph` needs are fixed by hand: in the panel named, or by attaching a script in the Graph
  panel.

Examples:
- `{"op":"needs.fix","ids":["o3","o4"],"need":"KILL.DPS"}`
- `{"op":"needs.fix","id":"o7","need":"GOAL.TEAM","value":"Orange"}`

The needs table is `data/objects/needs.tsv` (plus `data/objects/needs.d`); the build checks it against the cards.
Required components come from the stock census (`OBJ.NEED.CENSUS.<KIND>.<COMPONENT>`), never from the table.
