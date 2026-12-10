-- dialogue-graph: build, validate, serialise and visualise branching dialogue
-- graphs, and parse the bracketed script format into one:
--   [NodeId]
--   Speaker: text -> Target            (a "line" node, one edge with text "")
--   1. option text -> Target           (a "choice" node, one edge per option)
-- Pure Lua; the caller does the file IO.
local M = {}

local function trim(s) return (s:gsub("^%s+", ""):gsub("%s+$", "")) end

-- Graph object -------------------------------------------------------------
local G = {}
G.__index = G

function M.new_graph()
  return setmetatable({ nodes = {}, order = {}, edges = {} }, G)
end

-- add_node{id=, text=, speaker=, type="line"|"choice"}; duplicate ids raise.
function G:add_node(n)
  assert(type(n.id) == "string" and n.id ~= "", "add_node: id required")
  assert(not self.nodes[n.id], "add_node: node " .. n.id .. " already exists")
  local node = { id = n.id, text = n.text or "", speaker = n.speaker or "", type = n.type or "line" }
  self.nodes[n.id] = node
  self.order[#self.order + 1] = n.id
  return node
end

-- add_edge(from, to, text)
function G:add_edge(from, to, text)
  self.edges[#self.edges + 1] = { from = from, to = to, text = text or "" }
end

-- Returns a list of error strings: edges whose source or target is missing
-- (the terminal id, default "End", may be absent), duplicate-free.
function G:validate(opts)
  opts = opts or {}
  local term = opts.terminal or "End"
  local errs = {}
  for _, e in ipairs(self.edges) do
    if not self.nodes[e.from] then errs[#errs + 1] = "Edge source '" .. e.from .. "' not found" end
    if not self.nodes[e.to] and e.to ~= term then errs[#errs + 1] = "Edge target '" .. e.to .. "' not found" end
  end
  return errs
end

-- Node ids not reachable from `start` (default: the first node added).
function G:unreachable(start)
  start = start or self.order[1]
  local adj = {}
  for _, e in ipairs(self.edges) do
    local l = adj[e.from]; if not l then l = {}; adj[e.from] = l end
    l[#l + 1] = e.to
  end
  local seen, q, h = { [start] = true }, { start }, 1
  while h <= #q do
    local c = q[h]; h = h + 1
    for _, t in ipairs(adj[c] or {}) do
      if not seen[t] then seen[t] = true; q[#q + 1] = t end
    end
  end
  local out = {}
  for _, id in ipairs(self.order) do if not seen[id] then out[#out + 1] = id end end
  return out
end

-- {"nodes":[{id,text,speaker,type}...], "edges":[{from,to,text}...]}, in
-- script order.
function G:to_table()
  local nodes = {}
  for i, id in ipairs(self.order) do
    local n = self.nodes[id]
    nodes[i] = { id = n.id, text = n.text, speaker = n.speaker, type = n.type }
  end
  local edges = {}
  for i, e in ipairs(self.edges) do edges[i] = { from = e.from, to = e.to, text = e.text } end
  return { nodes = nodes, edges = edges }
end

function G:to_json() return json.encode(self:to_table()) end

local function q(s) return '"' .. s:gsub('\\', '\\\\'):gsub('"', '\\"'):gsub("\n", "\\n") .. '"' end
local function short(s, n) if #s > n then return s:sub(1, n - 3) .. "..." end return s end

-- Graphviz DOT text: choices as diamonds, lines as rounded boxes labelled
-- "id\nSpeaker: text", the terminal as a double circle, skill-check options
-- ("[Lie] ...") as bold blue edges. opts.max_label (default 40).
function G:to_dot(opts)
  opts = opts or {}
  local term, ml = opts.terminal or "End", opts.max_label or 40
  local out = { "digraph Dialogue {",
    '  rankdir=TB; node [fontname="Arial", fontsize=10]; edge [fontname="Arial", fontsize=8];' }
  for _, id in ipairs(self.order) do
    local n = self.nodes[id]
    if n.type == "choice" then
      out[#out + 1] = string.format('  %s [label=%s, shape=diamond, style=filled, fillcolor=lightblue];', q(id), q(id))
    else
      local label = id
      if n.speaker ~= "" and n.text ~= "" then label = id .. "\n" .. n.speaker .. ": " .. short(n.text, ml)
      elseif n.speaker ~= "" then label = id .. "\n" .. n.speaker end
      out[#out + 1] = string.format('  %s [label=%s, shape=box, style="filled,rounded", fillcolor=white];', q(id), q(label))
    end
  end
  if not self.nodes[term] then
    out[#out + 1] = string.format('  %s [label="END", shape=doublecircle, style=filled, fillcolor=lightgray];', q(term))
  end
  for _, e in ipairs(self.edges) do
    local t = short(e.text, 30)
    if t == "" then
      out[#out + 1] = string.format("  %s -> %s;", q(e.from), q(e.to))
    elseif t:find("%[.-%]") then
      out[#out + 1] = string.format("  %s -> %s [label=%s, color=darkblue, fontcolor=darkblue, style=bold];", q(e.from), q(e.to), q(t))
    else
      out[#out + 1] = string.format("  %s -> %s [label=%s, color=gray40, fontcolor=gray40];", q(e.from), q(e.to), q(t))
    end
  end
  out[#out + 1] = "}"
  return table.concat(out, "\n") .. "\n"
end

-- Rebuild a graph from the table/JSON form.
function M.from_table(t)
  local g = M.new_graph()
  for _, n in ipairs(t.nodes or {}) do g:add_node(n) end
  for _, e in ipairs(t.edges or {}) do g:add_edge(e.from, e.to, e.text) end
  return g
end

-- Script parser ---------------------------------------------------------------
-- parse_script(text[, opts]) -> graph. Each [Id] header opens a node. Inside a
-- block:
--   "N. text -> Target"  an option: the node becomes a choice node and gets an
--                        edge with the option text (the "N. " prefix dropped
--                        unless opts.keep_numbers; tags like [Lie] kept);
--   "Speaker: text -> T" a spoken line: node speaker/text, edge with text "";
--   "Speaker: text"      a line with no transition (text continues on
--                        following plain lines until a "->" appears);
-- a speaker line followed by options gives a choice node that keeps the
-- prompt as its speaker/text. Lines starting with # or // are comments.
function M.parse_script(text, opts)
  opts = opts or {}
  local g = M.new_graph()
  local cur
  local function arrow(s)
    local body, tgt = s:match("^(.-)%s*%->%s*([%w_%-%.]+)%s*$")
    if body then return trim(body), tgt end
    return trim(s), nil
  end
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    local line = trim(raw:gsub("\r$", ""))
    if line == "" or line:match("^#") or line:match("^//") then
      -- skip
    elseif line:match("^%[[^%]]+%]$") and not line:find("%->") then
      cur = g:add_node({ id = trim(line:sub(2, -2)), type = "line" })
    elseif cur then
      local num, rest = line:match("^(%d+)[%.%)]%s*(.*)$")
      if num then
        local body, tgt = arrow(rest)
        cur.type = "choice"
        if tgt then
          g:add_edge(cur.id, tgt, opts.keep_numbers and (num .. ". " .. body) or body)
        end
      else
        local body, tgt = arrow(line)
        local sp, said = body:match("^([^:%[%]]-):%s+(.*)$")
        if sp and cur.speaker == "" and cur.text == "" then
          cur.speaker, cur.text = trim(sp), said
        elseif cur.text ~= "" and not sp then
          cur.text = cur.text .. " " .. body             -- continuation line
        elseif cur.text == "" then
          cur.text = body
        else
          cur.text = cur.text .. " " .. body
        end
        if tgt then g:add_edge(cur.id, tgt, "") end
      end
    end
  end
  return g
end

-- Parse, validate and render in one call. Returns graph, report
-- {nodes, edges, errors, unreachable, endings}.
function M.build(text, opts)
  opts = opts or {}
  local g = M.parse_script(text, opts)
  local term = opts.terminal or "End"
  local ends = 0
  for _, e in ipairs(g.edges) do if e.to == term then ends = ends + 1 end end
  return g, { nodes = #g.order, edges = #g.edges, errors = g:validate(opts),
              unreachable = g:unreachable(opts.start), endings = ends }
end

return M
