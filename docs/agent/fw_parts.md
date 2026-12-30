# Gamemode parts

`mode.part.add` adds a part through the same gate as Gamemode > Logic > Add part. A part nobody has seen
work in game says "Not tested in game yet" in its `sentence`. A part the game cannot run is refused with
`E_PART_NOT_OFFERED` and the reason. `E_PART_FAMILY`: the pattern is not offered on this mode's family. `E_PART_ONE_PER_MODE`:
the mode already has its one Level music part. `ec_read gamemode` lists each pattern with `available` and `sentence`
from the same gate.

Examples:

    {"op":"mode.part.add","pattern":"level_music","args":{"sound":"<a sound event's name from ec_read catalog sounds>"}}
    {"op":"mode.part.add","pattern":"sound_on_event","args":{"event":"<an event name>","sound":"<a sound event's name>"}}

A `sound` arg is a sound event's name, never a hex id.

Build writes a record for each part not tested in game yet, so Check map lists it as information. Unbuild
deletes such a mode graph when Build's body is unchanged (`GM.UNBUILD.GATED_DELETED`, Undo brings it back) and keeps
it otherwise (`GM.UNBUILD.GATED_KEPT`, naming the graph to delete on the Script page).
