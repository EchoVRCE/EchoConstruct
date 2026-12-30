# Script-placed buttons

Some buttons have no spot of their own. A script on an object above them shows and places them when its menu
opens (the arm computer's matchmaking button in the arena is one). The game hides them at rest, and the bake and
the export leave them out. The editor's viewport still draws them, where the file leaves them, with a violet mark;
that is not where the game will put them.

## Finding them

`find` with `kinds: ["script_placed_button"]` lists them. Each has:

| Field | Meaning |
|---|---|
| `object` | the button, as an object id that every object op takes |
| `label` | what the Scene list calls it |
| `placed_by_script` | the name of the script that shows and places it |
| `script_object` | the object that runs that script (an object id) |
| `shown` | whether the viewport draws it |

To see or change what the script does, open `script_object`'s script.

## Folding them away

`set_fields` with `kind: "script_placed_button"`, the entity's `id` and `fields: {"shown": false}` hides one;
`true` shows it again. It is the same Hide as the eye in the Scene list and `view.hide`: view state saved beside
the project, no undo step, never part of the map or the export. View > Script-placed buttons does it for all of
them at once.
