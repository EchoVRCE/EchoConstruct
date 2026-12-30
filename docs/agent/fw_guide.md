# Guided setup

The GUI's guided setup takes the same calls as the agent ops, so an agent never needs a GUI-only path.

- Details, "What this object needs", lists `needs {ids:[id]}`: each need Done, Needed or Not checked, with its reason.
  Its Fix and Choose buttons call `needs.fix {id|ids, need, value?}`'s function, `apply_need_fixes`: one undo step,
  however many objects are selected ("Fix for all N").
- Add Component in Details adds the kind's other required components, exactly as `add_component` does
  (`kind_refusals`, then `missing_required`).
- Placing from a template, by the picker or the agent's template op (`create_from_loaded_template`), fills the
  kind's SetDefault needs inside the placement's own undo step; undo removes the object and its values together.
- Placing an object of a kind with Pick needs opens the non-modal "Finish setting up <kind>" strip. An agent sets the
  same values with `needs.fix {id, need, value}`.
- The Scene list's red "!" and Getting started's "Finish setting up objects (N left)" count the Check map rows whose code
  starts `OBJ.NEED.`; an agent reads them with `needs {where:"unmet"}`.
