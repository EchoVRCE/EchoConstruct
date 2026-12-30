# Architecture overview

EchoConstruct is C++20, built with CMake and Ninja under MSVC. The editor UI is ImGui on D3D12 with DXR ray tracing.

## Modules

The modules are the directories under `src/`; each is a CMake target of the same name (`echo_all_modules` in
`CMakeLists.txt`). `registry/module_map.tsv` is the authoritative directory map and `design/contracts/layers.txt`
the allowed dependency direction. Lower layers never include upper ones; a gate enforces this.

| module | role |
|---|---|
| foundation | basic types, hashing, file and byte utilities |
| spec-registry | the registry of known resource types and fields |
| document-model | the in-memory level/scene model and edit operations |
| codecs | read/write of every Echo VR resource format (CPU only) |
| bakes | lighting and probe bake logic (CPU side) |
| scripting | the script graph model, compilation and checking |
| capture | frame/shot capture helpers |
| persistence | project save/load |
| importers | model and archive import (glTF/Blender bridge, collision) |
| assembler | packs a project into game-loadable resources |
| renderer | D3D12 preview renderer and DXR baker |
| distribution | install detection, first-run corpus extraction, loader installation |
| shell-ui | controllers and jobs; `shell-ui/app/` is the ImGui `echo_editor` executable |

## Other top-level folders

- `loader/`: the in-game map loader plugin (static CRT DLL) and its scripts.
- `tools/`: build, test and gate scripts, plus helper executables (`make_templates`, `echo_play`, `echo_fid`).
- `tests/`: the test suites, one program; `tests/tests.cmake` lists them ([TESTING.md](TESTING.md)).
- `data/`, `registry/`: shipped tables (kits, templates, scripts, rosters).
- `third_party/`: vendored libraries, pinned in `third_party/pins.tsv`.
- `design/`: design documents and contracts.

## Data flow

1. First run: the user's Echo VR install is detected (`distribution`) and its packages are extracted into a per-user
   folder under `%LOCALAPPDATA%`. Nothing from the game is stored in the repository or the release.
2. A level is decoded by `codecs` into the `document-model`; the editor edits the model.
3. `renderer` previews it; `bakes` and the DXR baker produce lighting.
4. `assembler` encodes the result back through `codecs` into resources the game loads through the map loader.
