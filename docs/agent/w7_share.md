# Releasing a map: versions, notes, the package for players

## Versions and their notes

`find {"kinds":["version"]}` lists the project's saved versions, newest first (the same list as File > Versions). The
id is the version's file name. `label`, `kind` (manual, export, before_restore), `saved_utc` and `bytes` are
read-only. `note` says what changed and can be set:

```json
{"op":"set_fields","kind":"version","id":"20261114-101500-lift.emk2","fields":{"note":"Added the lift and widened the east door"}}
```

A note is at most 2000 characters; `""` clears it. It is not an undo step (the note lives beside the version file,
not in the level) and it survives `version.restore`. `version.list` shows the note too. Needs a saved project.

## Package for players

`share.zip {map, quest?, file?, replace?}` writes a plain .zip for players. `map` is the exported map file (the path the export
job's result names): the PC `.kfclvl`, or the headset's `content-<map>.zip`. `quest` adds the headset file to a PC map. With it go
`INSTALL.txt` (the map info from `find {"kinds":["publish"]}` and how to play the map) and `CHANGELOG.txt`, written from the
saved and export versions with their notes. `file` (a .zip) defaults to `<map>_for_players.zip` beside the map. An existing file is
`E_EXISTS` and is left as it is unless you pass `replace:true`. The editor
then asks the user (`E_NEEDS_USER`); send the op again when `{"k":"asked"}` says done.

```json
{"op":"share.zip","map":"<full path>.kfclvl"}
```

It is an action with no field to set, so it is a verb. A map may hold the game's pieces it uses. Refused before anything is
written: a file that Export did not make (`SHARE.ZIP.NOT_A_MAP`), and one that holds a whole package of the game
(`SHARE.ZIP.GAME_DATA`). It is not the kit format: `share.export` writes an
`.eckit` with editor content for other map makers.

## The release checklist

Six things to settle before a release:

| Row | Read | Settle |
|---|---|---|
| Nothing blocks the export | `validate` | `validate.fix`, or fix what each finding names |
| The map has a title | `find {"kinds":["publish"]}` | `set_fields` on `publish`, field `title` |
| The map has a picture | `publish` field `thumbnail` | `publish.thumbnail` |
| Played as it is now | `play.changes` | the play job |
| This state is saved as a version | `find {"kinds":["version"]}` | `version.save` |
| Exported | the export job's result | the export job |

## A copy for EchoConstruct 0.2

`{"op":"version.save_copy","for":"0.2","folder":"<folder>","dry_run":true}` is File > Save a copy for version 0.2: a copy that 0.2 opens, without what 0.2 cannot hold (objects, resources and mode parts not tested in game yet, and the undo history that made them). It returns `left_out`, `plain`, `parts` and `history_cut`; `dry_run` returns them, or the refusal, without writing. An existing copy is replaced only with `"replace":true`. The open project is unchanged; not an undo step.
