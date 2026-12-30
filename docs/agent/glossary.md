# Glossary

Short definitions of the words the other topics use.

**Actor / object**: a placed thing: transform, optional parent, components. Handle `a:<handle from find>`: take it from find, never build it from the nodeid (the number is not the nodeid); it survives save, reopen and undo of a delete.
**Backdrop**: the distant scenery around a level: its own, none, or another stock level's.
**Bake**: the GPU lighting solve. Preview bakes never ship; Final bakes do. Export runs a Final bake of out-of-date objects.
**Blank**: a starting level cut from a stock donor: Room (closed box) or Open floor (core actors, kits and a floor slab).
**Card**: the inspector panel of one component. Its labels, units and ranges are what `set_fields` takes.
**Component**: typed stock data on an object. `C...CR` is the per-level data, the engine's `...CS` system runs it; cards drop the prefixes.
**Event**: a symbol hash scripts send and listen to. Roles: request (`nevt_*`, asks the mode host to act), notify (sent by the mode), trigger/button/screen (sent by an object), project (minted in this map). Most stock events have no name.
**Guard**: checks on an `ec_edit` that roll the batch back when they fail: `max_new_errors`, `expect`, `max_residual_m`.
**Host copy**: how a copy of a stock level ships, beside `<stock>_custom` copies, so stock files stay untouched.
**Install**: Play, stage-only Play or Export into the game folder. Each needs the user's Approve click.
**Key**: an agent-chosen stable name for an object you created (`key.bind`, or `key` on create and layout). Re-runs update it instead of duplicating; keys survive save, reopen and crash recovery.
**Kind / template**: a stock object type defined by its components; its template builds a clean new instance (`create {from:{kind}}`).
**Kit**: a stock set of objects that work together (match, weapons, payload), added in the editor UI.
**kfclvl**: the exported map file, loaded by EVR-Runtime from the game's maps folder.
**Land zone**: a volume that marks where players land: arena or combat (`create {from:{land_zone}}`).
**Layer**: a parent, host or sibling level shown read-only in the Scene panel.
**Level host / mode host**: the networked actor that runs the rules script; graphs attach there for match rules.
**Lift / verdict**: a stock script read back as a graph; its verdict says whether the rebuilt script works the same, which decides if it can open as a graph.
**Mode**: family arena, combat or social; kind Stock, Modified or Custom (gamemode templates).
**Refusal / warning (graphs)**: a refusal blocks Export and Play; a warning never blocks.
**Region**: a named area from `space` `regions` or `scene summary`: `level` on every map, each named trigger volume, and on two-team maps (e.g. arena) the team halves, bases, goals and mid.
**Selector**: `{"where":{...},"max":N}`, which targets objects by query instead of ids.
**Spec / layout**: a keyed object list (`spec_id`); re-applying it changes only the differences.
**Volume**: trigger, checkpoint, kill or capture volume; trigger, checkpoint and kill volumes carry enter and exit events.
