# Format notes

Each Echo VR resource type has a codec in `src/codecs/` (headers in `src/codecs/include/echo/codecs/`).
The codec is the executable description of the format: read it together with its test in `tests/`.
Format notes in this folder describe layouts for interoperability only. They contain no game data, and Echo VR's
formats remain the property of their owners (see [NOTICE](../../NOTICE)).

Codecs present today (header name = format): mesh_resource, meshlist_resource, texture_resource, material_resource,
scene_resource, placement_model, physics_resource, collision_model, lightmap_resource, probe_resource,
irradiance_volumes, static_instance_resource, bvh_resource, matbvh_resource, decal_resource, json_resource,
emitters, cr_table (script tables), level_tables.

Add one note per format as `docs/formats/<name>.md` and link it here.

Notes: [button_interact](button_interact.md), [canvas](canvas.md), [combat_level_scripts](combat_level_scripts.md) (level scripts of the
combat maps and how they load their sublevels), [client_script](client_script.md) (a
map's own script as a program without machine code), [map_scripts](map_scripts.md) (the "scripts" rows of a .kfclvl).

A map file and the server file of the same export: `manifest.json` in the .kfclvl can have `"server_file_sha256"` as its last key, and
`pack.json` in a Quest pack `"echoconstruct"."server_file_sha256"`. Both are optional. The value is the SHA-256 of `<level>.server.json` as
written, 64 lowercase hex digits. In a map of several files, every file has the hash of the one server file. It is only what the maker of the
map says, never a safety check.
