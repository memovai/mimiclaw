# Dialogue Graph

Build, validate, serialise and visualise branching dialogue graphs in pure
Lua, and parse bracketed dialogue scripts into them:

```
[GateScene]
Guard: Halt! State your name and business. -> NameChoice

[NameChoice]
1. I am Sir Aldric, Knight of the Realm. -> KnightPath
2. [Lie] I'm a merchant with important goods. -> MerchantPath
```
Each `[Id]` header is a node. A `Speaker: text -> Target` block is a `line`
node (speaker, text) with one edge whose text is `""`; a block of numbered
options is a `choice` node with one edge per option, the edge text being the
option text (skill tags such as `[Lie]` kept). `End` is the terminal and need
not be defined.

## Library
- `local D = skill.load("dialogue-graph")`
- `D.parse_script(text[, opts])` → graph. `opts.keep_numbers` keeps the
  `1. ` prefix in option edge text.
- `D.build(text[, opts])` → graph, report `{nodes, edges, errors, unreachable,
  endings}` (parse + validate + reachability from the first node).
- graph methods: `g:add_node{id, text, speaker, type}`, `g:add_edge(from, to,
  text)`, `g:validate()` (missing sources/targets other than `End`),
  `g:unreachable([start])`, `g:to_table()` / `g:to_json()` →
  `{nodes=[{id,text,speaker,type}], edges=[{from,to,text}]}`, `g:to_dot()` →
  Graphviz `digraph` text (choices `shape=diamond`, lines rounded boxes, `End`
  a double circle, skill-check edges bold blue).
- `D.new_graph()`, `D.from_table(t)` to build or reload a graph by hand.

## Example
```lua
local D = skill.load("dialogue-graph")
local g, rep = D.build(storage.read("/spiffs/script.txt"))
storage.write("/spiffs/dialogue.json", g:to_json())
storage.write("/spiffs/dialogue.dot", g:to_dot())
return rep
```

## Origin
packaged
