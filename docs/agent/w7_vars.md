# Graph variables

A script graph's variables are entities of kind `graph_variable`, id `gv:<name>@<graph>`. They are what the Graph
page's Variables card lists.

| Field | | |
|---|---|---|
| `Name` | text, editable | Renames the variable and every node and input that uses it, in one undo step. The game keeps knowing it by the same key, so per-object values set in the level stay bound. |
| `Kind` | text | number, integer, true/false, text, actor, symbol, sound, vector, 2D vector, 4D vector. Set when the variable is added. |
| `Start` | text, editable | What it holds when the script starts: the text of a text variable; else numbers separated by spaces, one per lane of a vector, `true` / `false` for a true/false. Actor and symbol variables have no Start. |
| `Uses`, `Used by` | read only | How many places use it, and which: `n:<graph>/<node>` for a Get or Set Variable node, with `'<port>'` for an input that reads it. |

```json
{"k":"find","kinds":["graph_variable"],"fields":["*"]}
{"op":"set_fields","kind":"graph_variable","id":"gv:count@g","fields":{"Name":"score","Start":"3"}}
```

Pass `"kind":"graph_variable"` to `set_fields`. Add a variable with `graph.add_variable`, remove one with
`graph.remove_variable`. `graph.variable_node {graph, variable, set?, at?:[x,y]}` adds a node that reads the variable
(`set:true`: one that stores it), at `at`, as the Variables card's Get and Set buttons do; use it to read or write a
variable in one step. The same node is also `graph.add_node` (`GetVariable` / `SetVariable`) followed by
`graph.set_node_variable`.

Two refactors have no field to set:

- `graph.rename {graph, variable, to}`: the same rename as `Name`, by the variable's name.
- `graph.promote_wire {graph, from, out, to, in, name}`: turns the data wire from node `from`'s output `out` into node
  `to`'s input `in` into a new variable `name`. A Set Variable stores the value right before `to` runs and `in` reads
  the variable. Refused when `to` is not reached by a flow wire, since there is then no step to store the value at.

A refusal says why on the Script page's own words: a taken name, a name that is not letters, digits and `_`, or a
name a renamed variable is still known to the game by.
