# Start here: EchoConstruct for agents

EchoConstruct edits Echo VR maps. You edit the user's open level live: they see every change, and every `ec_edit` call is one Undo step labelled `Agent: <label>`, marked in History with a bot icon (`history` rows: `agent:true`). Read this page first, then the playbook for your task. `ec_docs {}` lists every topic; `ec_docs {"ops":["place"]}` gives exact op signatures.

## Mental model
| Thing | What it is |
|---|---|
| Level | One open map. Making or opening one is a job the user approves (topic `project_jobs`). It has a mode (arena, combat, social) and rules. |
| Object (actor) | A placed thing with a transform. Handle `a:<nodeid>`: it survives save, reopen and undo of a delete. |
| Component | Stock data on an object (e.g. Spawn Point). Edited by card labels with `set_fields`. Only stock types exist. |
| Kind | A stock object type (spawn, trigger volume, capture volume, ...) with required components. Create from the kind's template. |
| Script | A node graph attached to an object or the level host, compiled for PC. It talks through events. |
| Export / Play | Writes `<name>.kfclvl`. Into the project: the `jobs` scope. Into the game folder: only after the user clicks Approve. |

## Work efficiently (calls cost the user time and tokens)
1. `ec_status {"skill_hash":"<docs_hash>"}` once per session: scopes, the open level, ready tools (`skill_stale:true`: use `ec_docs`). Then `scene summary`: this map's `regions`.
2. Put every read for the step in one `ec_read` (up to 16 entries): `scene`, `space`, `script`, `history`, `docs`.
3. Do the whole step in one `ec_edit`: `ops` + `layout` + `graphs`, binding results with `"as":"$x"` and using them later in the same call: `$x` is the op's first object, `$x.added` every object it added, `$x.added[1]` one of them.
4. Add `guard` (`max_new_errors`, `expect`, `max_residual_m`): the edit applies, checks, and rolls back on failure in the same call. Prefer it to `dry_run`.
5. `dry_run:true` only to delete things you did not create, for more than 50 ops, or when the user wants a preview.
6. Many targets: a selector `{"where":{...},"max":N}` instead of ids; size it first with `scene find` and `count_only:true`.
7. Put `key` on what you create, or use a `layout` spec, so a re-run updates instead of duplicating.
8. Pass `if_version` when the user is editing too; on `E_STALE_VERSION` read `scene diff_since`.
9. Errors carry `fix`: retry from it. Don't poll renders.

Typical task: status + 1 read + 1 edit. Recipes for any map: topic `recipes`.

## The rules
Can
1. Create objects: copies (`copy_of`), kind templates, spawns, trigger volumes, teleports, land zones (`ec_docs {"topics":["objects"]}`).
2. Move, array, scatter, mirror (`rotate_180`), place by relation (`on`, `near`, `between`, `facing`), lay out keyed specs.
3. Edit component fields, add components (with the kind's required ones), edit lights.
4. Author script graphs from catalog nodes and real events; read why a stock script is not editable.

Should
5. Prefer kind templates over `copy_of`: templates carry the full required component set; copies carry the source's edits and links.
6. Keep team symmetry: `mirror` with `mode:"rotate_180"` and `swap_team:true`.
7. Check the edit result's `validate` block before you say "done", and name the warnings that remain.
8. Tell the user what you could not verify (e.g. an event's effect in game).

Shouldn't (the server guard is in brackets; "prose only" means nothing stops you, so you must not)
9. Install into the game's maps folder (Play, Export) unless asked [the job waits for the user's Approve click; tell them].
10. Delete objects you did not create unless the user asked [prose only below 6 objects; `delete` of more wants `confirm:true`; dry-run first].
11. Delete or rename objects the mode needs: goals, disc, spawns, spectator camera, rules actor, `mp_echovr_actor` [prose only].
12. Invent kinds, components, node types, ports or events [unknown names are refused; an unknown event hash gets `E_EVENT_UNKNOWN`].
13. Change rules the user did not mention [prose only]; edit stock scripts [refused unless their verdict allows it].
14. Leave graphs with refusals: they block Play and Export [each edited graph's verdict is in the edit's `graphs`; `guard.max_new_errors` counts its refusals].

## Built
Built: objects and kind templates, volumes, land zones, placement and layout, component fields, lights, script graphs (op form), stock-script verdicts, gamemode templates, custom props and screens in the editor UI, validation in edit results.
Over MCP too: catalog, gamemode, screens and validate reads, mode templates and settings, validation fixes, props from imported models, model import, export and bake jobs.
Also: `find`/`describe` over every kind (`find`), texture and mesh files (`textures`), level settings, rules, JSON files, model swap and reimport (`project`), volumetric lights and reflection probes (`lighting`), ambient sounds and sound zones (`audio`), visibility zones (`visibility`).
Also: bulk edits by query with colour transforms (`bulk_edit`), physics, collision, backdrops, material convert/swap, host/replaces, inherited sounds, track points, the face tool.
