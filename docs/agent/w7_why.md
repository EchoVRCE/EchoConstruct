# Why a script does not run

When a script graph does nothing in the game, ask the editor why before changing anything. The answer is worked out
from the graph and the level alone: no Play, no log.

It is one kind of the registry, `graph_finding`, read with the generic `find` and `describe`. There is nothing to
set: a finding goes away when the graph or the level changes.

## What is found

- The graph is not on any object of the level, so the game never loads it.
- An On Event or Wait For Event whose event nothing sends: no script of the level, no trigger or button, and not the
  game itself.
- A step no wire leads into, a loop nothing leads into, a function nothing calls.
- A Branch or Wait Until whose condition is a fixed value, so it always leaves the same way.
- A Branch or Wait Until on a variable nothing in the script sets (a "may never run": the object the script is on
  can still give the variable another starting value).
- The Check's issues (the script does not build, so none of it runs) and its warnings.

In a script opened from the game's own, a step with no wire into it is not called unreachable: the game starts
threads there in ways the graph does not draw.

## Reading

- `{"k":"find","kinds":["graph_finding"],"fields":["*"]}` lists every graph and node that has a finding. The id is
  `why:<graph>/<node>`; node 0 is the graph as a whole.
- `{"k":"describe","kind":"graph_finding","id":"why:rules/7"}` answers for one node, with or without a finding of its
  own. A node's own id works too: `"id":"n:rules/7"`.

Fields:

| Field | Meaning |
|---|---|
| `Graph`, `Node` | where it is |
| `Why` | every reason the node never runs, one per line, or "Nothing stops ... from running" with what starts it |
| `Stops` | true when something certainly keeps it from running; false for warnings and "may" lines |
| `Findings` | the lines on this node itself (what its mark on the Script page shows) |
| `Kinds` | `not_attached`, `build_problem`, `check_warning`, `event_never_sent`, `unreachable`, `branch_never_taken`, `variable_never_set`, `nothing_stops` |
| `Fix` | the op that applies the offered fix: `graph.attach`, `graph.remove_nodes`, or the `graph.add_node` to start from |

A value node (Get Variable, an operator) answers for the steps that read it.

## Fixing

Every fix is an existing graph op; `Fix` spells it out. After the edit, read the finding again: the lines change
with the graph.
