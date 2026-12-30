# EVR-Runtime

Whether the game can run custom maps, and asking the user to install, repair, remove or put back EVR-Runtime.

## EVR-Runtime: `runtime.status`, `runtime.change`

EVR-Runtime is the community's free runtime for Echo VR. It loads custom maps into the game. The user sees all of this in
**Settings**, **Game**, **EVR-Runtime**.

`{"op":"runtime.status"}` tells whether EVR-Runtime is in the game folder, its version, what is wrong and which step
would help. It changes nothing.

`{"op":"runtime.change","step":"install"}` asks the user to install it. The other steps are `repair`, `remove` and `undo`
(undo the last of these changes). The editor asks its usual question and the reply says `asked:true`. Nothing changes until
the user says yes; `runtime.status` then tells how it ended. This op doesn't run in a batch. Ask for a change only when the
user wants it.

nEVR and EVR-Runtime can't run beside each other. When `runtime.status` finds nEVR, tell the user to take it out first.
The editor never removes nEVR or another mod.

The state `own_build` is an EVR-Runtime that is not an official release. Play asks the user whether to use it. Only the user
can answer that, in the editor.

## Getting a map into everyone's game

The editor uploads nothing. The user can send an exported map and one line to the EVR-Runtime team, which decides which
maps every player gets. The line is in **Export**, under **Get it into everyone's game**, after an export with **A file to
share**.

## Commands of version 0.2.1 that are gone

| In 0.2.1 | Now |
|---|---|
| The 16 commands that uploaded maps to a server (their names began with cdn) | None. The user sends the file himself, as above; `share.zip` packs an exported map for players |
| The two nEVR commands, status and install | `runtime.status` and `runtime.change`, for EVR-Runtime. The user takes nEVR out by hand |
