# Playbook: audio

Place and tune the level's sounds: looping ambient sounds, and sound points that scripts play sounds on. Every sound is an event from the game's own banks or a sound this project imported from a WAV file.

## Sounds
- `{"k":"catalog","domain":"sounds"}` lists the game's sounds, read from the user's game files (`E_BUSY` until read): `event` id, label, `stock_distance_m`. The label is the name the editor shows: the sound's own name where one is known, else what plays it ("Ambient sound of Arena (mp_arena_sfx sound 7)", the level's display name, never a hash), else its bank and number ("mp_lobby_sfx sound 7"). Pass the `event` id to ops; show users the label, never the id.
- The viewport's audible-distance handle on a selected ambient sound writes the same field as `ambient_sound.set {id, distance}`, one undo step per drag.
- Sound preview: Details shows "No preview" beside each sound; the assistant cannot hear sounds, so there is no op for it.
- `create {from:{ambient_sound:{event:"0x<hex>"}}, at}` places a looping sound, audible within the distance stock levels use for it; events that are neither game sounds nor sounds of this project are refused.
- `create {from:{sound_point:{}}, at}` places an emitter with no sound of its own: scripts play sounds on it (Send Sound Event At Point, `ec_docs {"topics":["scripting"]}`).
- `ambient_sound.set {id, event?, distance?}` edits one ambient sound: `distance` is metres, or `"stock"` for the distance stock levels use.
- Sound zones are not editable.

## Project sounds (imported WAV files)
A WAV file (up to 60 s) imported into a saved project becomes a sound of that project: it exports in the map's own sound bank and is picked by name wherever a game sound is (ambient sounds, Play Sound script nodes). The catalog lists it with `custom:true` and its settings. These ops are not undo steps.
- `sound.import {file, name?, volume_db?, mode?:"2d"|"3d", max_distance?, loop?}`
- `sound.set {name, volume_db?, mode?:"2d"|"3d", max_distance?, loop?}`
- `sound.delete {name}`
- `name` is letters, digits and `_` (default: the file name); a game sound's name or another project sound's is refused.
- `volume_db` -48..12 (0), `mode` 2d (heard the same everywhere) or 3d (from where it plays, silent past `max_distance`, 1..500 m, 30), `loop` (false).
- `sound.import` returns `{name, event, event_id}`: place it with `create {from:{ambient_sound:{event:"<event_id>"}}, at}`.
- Imported sounds play on Quest too (unverified on a headset). With Quest data set, new sounds avoid the Quest game's ids. For an older clash, `sounds.regenerate_ids {name?}` (the clash's own fix) changes only clashing ids and updates every placed sound and script that plays them, in one undo step; after the project is saved and reopened it cannot be undone. Returns `{changes, references}`.

## Worked example: a looping sound with a wider reach, 2 calls
1. `ec_read {"reads":[{"k":"catalog","domain":"sounds"}]}`: pick an `event`.
2. Place and tune it in one undo step:
```json
ec_edit {"label":"Hum","ops":[
  {"op":"create","from":{"ambient_sound":{"event":"0x<hex>"}},"at":[0,2,0],"as":"$hum"},
  {"op":"ambient_sound.set","id":"$hum","distance":30}]}
```

## Inherited sounds

Level removes what a level inherited from its parent, each one undo step: `sound.remove_inherited {sound: "emitters"|"ambient"}` (rows the game needs stay; IH.NONE when none is left) and `sound.remove_volumes {}` (the scene file's sound volumes).

## Sound zones (reverb)

A sound zone is a box in the level's scene file, not an object: a listener inside hears its reverb, a Wwise auxiliary bus of the game's banks, named "Effect bus N" by its place among them (the banks name no bus and do not say which are reverbs). `zone` is an index from `{"k":"catalog","domain":"sound_zones"}`; the reverbs to pick are `{"k":"catalog","domain":"reverbs"}`.
- `create {from:{"reverb_zone":{bus?, level?, half_extents?}}, at}` places a Reverb zone standing on `at` (8 x 5 x 8 m, level 1, by default the reverb this level's zones use most) and returns `{"zone": n}`; `as` does not apply.
- `sound_zone.set {zone, fields:{bus?, level?, center?, half_extents?}}` edits one zone; `level` is 0 to 1. A stock zone of turned boxes can be moved, not resized. `sound_zone.delete {zone}` deletes one; the zones after it move up one index.
