# Scripts in a map file

A `.kfclvl` holds no programs. Its `manifest.json` lists what its scripts are, and the player's map loader finds or
makes them. This page is the `"scripts"` list of the manifest; the rest of the file is written down in
`src/distribution/include/echo/distribution/kfclvl_format.hpp`.

## A row

Rows are sorted by `asset`. Hashes are 16 lowercase hex digits.

```json
{"asset": "8c1d...", "kind": "game", "source": "e9a57ec3de8f10ac",
 "level_from": [{"from": "mpl_combat_dyson", "to": "my_dyson"}],
 "sha256": "..."}
```

| Key | Meaning |
|---|---|
| `asset` | The script's hash in this map: what the level's script rows name, and what the game asks for |
| `kind` | `"game"` (the player's own file) or `"program"` (data in this file). There is no kind for a DLL |
| `source` | `game`: the hash of the game's own script |
| `level_from` | `game`: the level names to change in the script, `[]` for none. At most 32 |
| `sha256` | Of the script as the game loads it, so after `level_from`; made from the game's original script |

### `game`

This means: the script of that name from the player's own game, `<game>\bin\win10\scripts\<source>.dll`, as it lies
there. A player may have changed it; the loader then writes one line to its log and uses it. The name must be one of the
game's 567 scripts (`src/distribution/game_scripts.inc`). If the file is missing, the map is refused and the player is
told. A file that really lies in the loader's `cache` or `maps` folder, also through a link, is not the player's own.

- `asset` equal to `source`: the game loads its own file, as without a map. `level_from` must be empty and `sha256` the
  original's.
- `asset` different from `source`: the loader makes a copy. It must not be the hash of another game script, so a map can't
  put one game script in the place of another.
- `level_from`: `from` is a level of the game, `to` a valid map name. The loader hashes both names itself, finds every
  `mov r64, imm64` in the code that holds the hash of `from`, and writes the hash of `to` there. A name found anywhere
  else, or not at all, is a refusal; in a script the player changed too. The map gives no offsets and no bytes.
- The copy of an original script must have the row's `sha256`. The copy of a changed one can't, and isn't compared.

The copy lies in `<loader folder>\cache\.game_scripts\<the copy's SHA-256>\<asset>.dll`; a map name can't hold a dot, so no map's
unpacked files get there. It is written new at every start of the game. Every copy is hashed through a handle that stays
open until the game ends, and that handle lets nobody write, replace or delete the file.

The game's own scripts are not checked, refused or replaced by the loader, with or without a map. Neither are those of
EVR-Runtime's release (`plugins\versions\<version>`, Echo Combat) and of other mods. Refused is a script DLL that really
lies where maps are put: the loader's `cache` and `maps`, `plugins\echomaps`, and EVR-Runtime's downloads in `plugins\cdn`.

### `program`

A script of the map's own, made or changed in the editor. The file holds it as data, `overlay/scripts/<asset>.ecsp`, in the
format of [client_script.md](client_script.md); it is never machine code.

```json
{"asset": "8c1d...", "kind": "program", "sha256": "..."}
```

- `sha256` is that of the `.ecsp` file. `source` and `level_from` don't stand in the row: the level names are already the map's.
- `asset` must not be the hash of a game script.
- The loader checks the program before the game sees any of it and runs it with its own host. A program that breaks a rule is a
  refusal of the map with a sentence that says so. A loader without the host refuses every map with such a row.

## Loader version

A map with at least one row that has a `kind` says `"loader_min": 3, "loader_max": 3`. Every other map stays at 2.
The loader of version 3 takes both.

| Loader | Map with `kind` rows |
|---|---|
| 2 (EchoConstruct up to 0.1.46) | Not loaded. The log says `needs loader API 3..3; this loader is 2`; the player sees no message. A map that replaces a level of the game leaves that level as it is |
| 3 | Loaded |

## Rows of older maps

A row without `kind` stands for a DLL in the file:

```json
{"asset": "...", "role": "add" | "override", "size": 123, "sha256": "..."}     and     overlay/scripts/<asset>.dll
```

Loader 3 refuses the whole map and tells the player. The one exception is a DLL whose exact SHA-256 is in
`loader/plugin/reviewed_dlls.hpp`: each read and accepted by us. One changed byte makes it another file.

The editor writes no such rows any more. It still opens a map that has them, but Play and Export stop, name the scripts
and offer to remove them.
