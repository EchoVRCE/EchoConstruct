# Level files: form fields and read-only tables

The File Editor panel and these ops share one write path, so the agent and the GUI accept and refuse the same edits.

- `ec_read {k:"file"}` lists the level's JSON files (`files`) and the read-only tables it carries (`tables`: reward
  items, heraldry, skeletons, fonts).
- `ec_read {k:"file", hash, form:true}` lists a JSON file's fields as the Form view shows them: `path`, `label`, `unit`,
  `kind` (int, real, bool, text), `min` and/or `max` for each sourced bound, `value`, `from_schema`, and `read_only` with
  the reason (a repeated key or a null).
- `ec_read {k:"file", hash}` on a table returns its `fields`, read-only; symbol values carry their `name` when known.
- `file.set_value {hash, path, value}` sets one field. `value` is a number, true/false or text. The kind and range are
  checked, and only that value's bytes change, so the rest of the file stays as written. One undo step per call. A number is written as the Form writes it: the shortest text that
  reads back exactly, and a real field keeps its decimal point (10 is written 10.0).
- `file.set {hash, text|edits|revert}` saves whole text; invalid JSON is refused with its line and column
  (`E_JSON`), as the panel greys Save.
