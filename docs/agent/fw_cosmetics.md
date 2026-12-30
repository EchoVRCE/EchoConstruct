# Cosmetics and copies

The Cosmetics panel lists the game's cosmetics by family, with their real names. The assistant reaches the same list
and the same actions through these ops.

## The list: `reward_item`

`find {kinds:["reward_item"]}` lists the game's cosmetics and this map's own copies. Ids are `reward:<item name>`.
Fields: `name` (the item's id in the game's table), `display_name`, `family` (decal, pattern, tint...) and `copy`.
The game's items are read only. Only a copy's `display_name` takes edits:

    {"op":"set_fields","id":"reward:mymap/fw_cosmetics/1","kind":"reward_item","fields":{"display_name":"Team crest"}}

## Make a copy

    {"op":"create","from":{"reward_copy":{"item":"rwd_decal_default","name":"Team crest"}}}

Not tested in game yet: nobody has seen the game show an added reward row. A copy keeps the game item's
references and numbers and carries your display name. It holds no game text. It ships in the map's reward item table. One undo step adds the copy and its
record.

## Show an item on a display

    {"op":"display.set_slot","id":"$display","slot":"decal_a"}
    {"op":"display.set_slot","id":"$display","slot":"decal_a","item":"rwd_decal_default"}

Called without `item`, it lists the slot's choices: the game's items of the slot's family plus this map's copies of
that family. It calls the same body as Details picker and the panel's "Show on selected display".

## Remove a copy

    {"op":"cosmetics.remove_copy","item":"reward:mymap/fw_cosmetics/1"}

One undo step removes the copy and its record, and puts every display that showed it back to the game's item.
