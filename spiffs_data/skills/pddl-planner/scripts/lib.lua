-- pddl-planner: load a STRIPS + typing PDDL domain and problem, ground them by
-- relaxed reachability, search for a sequential plan (greedy best-first on
-- the FF relaxed-plan heuristic by default, or breadth-first), validate the
-- plan by simulation, and format it one action per line as
-- "name(arg1, arg2, ...)". Pure Lua; the caller does the file IO.
local M = {}

-- s-expressions ------------------------------------------------------------------
local function tokenize(text)
  text = text:gsub(";[^\n]*", "")
  local toks = {}
  for tok in (text:gsub("([%(%)])", " %1 ")):gmatch("%S+") do toks[#toks + 1] = tok end
  return toks
end

function M.parse_sexp(text)
  local toks, i = tokenize(text), 1
  local function read()
    local t = toks[i]; i = i + 1
    if t == "(" then
      local list = {}
      while toks[i] ~= ")" do
        assert(toks[i], "pddl: unbalanced parentheses")
        list[#list + 1] = read()
      end
      i = i + 1
      return list
    end
    return t
  end
  return read()
end

local function lower(x) return type(x) == "string" and x:lower() or x end

-- "a b - t c - u d" -> {{name, type}, ...} (untyped entries get "object")
local function typed_list(lst, from)
  local out, pending = {}, {}
  local k = from or 1
  while k <= #lst do
    local t = lst[k]
    if t == "-" then
      local ty = lst[k + 1]
      if type(ty) == "table" then ty = ty[2] end   -- (either a b): take the first
      for _, nme in ipairs(pending) do out[#out + 1] = { nme, lower(ty) } end
      pending = {}; k = k + 2
    else pending[#pending + 1] = t; k = k + 1 end
  end
  for _, nme in ipairs(pending) do out[#out + 1] = { nme, "object" } end
  return out
end

-- a condition/effect formula -> {pos = {atoms}, neg = {atoms}}; atom = {pred, args...}
local function literals(f, out)
  out = out or { pos = {}, neg = {} }
  if type(f) ~= "table" or #f == 0 then return out end
  local head = lower(f[1])
  if head == "and" then for k = 2, #f do literals(f[k], out) end
  elseif head == "not" then
    local a = { lower(f[2][1]) }; for k = 2, #f[2] do a[#a + 1] = f[2][k] end
    out.neg[#out.neg + 1] = a
  else
    local a = { head }; for k = 2, #f do a[#a + 1] = f[k] end
    out.pos[#out.pos + 1] = a
  end
  return out
end

function M.parse_domain(text)
  local s = M.parse_sexp(text)
  local d = { name = nil, parent = { object = nil }, actions = {}, predicates = {} }
  for k = 2, #s do
    local sec = s[k]
    if type(sec) == "table" then
      local h = lower(sec[1])
      if h == "domain" then d.name = sec[2]
      elseif h == ":types" then
        for _, e in ipairs(typed_list(sec, 2)) do d.parent[lower(e[1])] = e[2] end
      elseif h == ":predicates" then
        for q = 2, #sec do d.predicates[lower(sec[q][1])] = typed_list(sec[q], 2) end
      elseif h == ":action" then
        local a = { name = sec[2], params = {}, pre = { pos = {}, neg = {} }, eff = { pos = {}, neg = {} } }
        for q = 3, #sec, 2 do
          local key, val = lower(sec[q]), sec[q + 1]
          if key == ":parameters" then a.params = typed_list(val, 1)
          elseif key == ":precondition" then a.pre = literals(val)
          elseif key == ":effect" then a.eff = literals(val) end
        end
        d.actions[#d.actions + 1] = a
      end
    end
  end
  return d
end

function M.parse_problem(text)
  local s = M.parse_sexp(text)
  local p = { objects = {}, init = {}, goal = { pos = {}, neg = {} } }
  for k = 2, #s do
    local sec = s[k]
    if type(sec) == "table" then
      local h = lower(sec[1])
      if h == "problem" then p.name = sec[2]
      elseif h == ":domain" then p.domain = sec[2]
      elseif h == ":objects" then p.objects = typed_list(sec, 2)
      elseif h == ":init" then
        for q = 2, #sec do local a = { lower(sec[q][1]) }; for r = 2, #sec[q] do a[#a + 1] = sec[q][r] end; p.init[#p.init + 1] = a end
      elseif h == ":goal" then p.goal = literals(sec[2]) end
    end
  end
  return p
end

-- grounding ------------------------------------------------------------------------
local function key(atom) return table.concat(atom, " ") end

-- Ground a parsed domain + problem. Returns a task:
-- {facts = {id -> "pred a b"}, fid = {"pred a b" -> id}, init = {ids}, goal = {ids},
--  goal_neg = {ids}, ops = {{name, args, pre, neg, add, del}}}
function M.ground(dom, prob)
  local isa = function(ty, want)
    while ty do if ty == want then return true end; ty = dom.parent[ty] end
    return want == "object"
  end
  local otype = {}
  for _, o in ipairs(prob.objects) do otype[o[1]] = o[2] end
  local function isa_obj(o, ty) return otype[o] ~= nil and isa(otype[o], ty) end
  local objs_of = {}
  local function objects_of(ty)
    if objs_of[ty] then return objs_of[ty] end
    local out = {}
    for _, o in ipairs(prob.objects) do if isa(o[2], ty) then out[#out + 1] = o[1] end end
    objs_of[ty] = out
    return out
  end
  -- constant predicates never appear in an effect
  local fluent = {}
  for _, a in ipairs(dom.actions) do
    for _, at in ipairs(a.eff.pos) do fluent[at[1]] = true end
    for _, at in ipairs(a.eff.neg) do fluent[at[1]] = true end
  end
  local fid, facts = {}, {}
  local function id_of(k)
    local i = fid[k]
    if not i then i = #facts + 1; facts[i] = k; fid[k] = i end
    return i
  end
  -- reachable facts indexed by predicate: pred -> list of arg arrays
  local reach, reach_set = {}, {}
  local function add_reach(atom)
    local k = key(atom)
    if reach_set[k] then return false end
    reach_set[k] = true
    local args = {}; for q = 2, #atom do args[q - 1] = atom[q] end
    reach[atom[1]] = reach[atom[1]] or {}
    table.insert(reach[atom[1]], args)
    return true
  end
  for _, at in ipairs(prob.init) do add_reach(at) end
  local ops, seen_op = {}, {}
  local changed = true
  while changed do
    changed = false
    local new_atoms = {}
    for _, a in ipairs(dom.actions) do
      local pidx = {}
      for q, pr in ipairs(a.params) do pidx[pr[1]] = q end
      local bind = {}
      local pres = a.pre.pos
      -- order preconditions: constant ones first, then by fewer reachable atoms
      local order = {}
      for q = 1, #pres do order[q] = pres[q] end
      table.sort(order, function(x, y)
        local cx, cy = fluent[x[1]] and 1 or 0, fluent[y[1]] and 1 or 0
        if cx ~= cy then return cx < cy end
        return #(reach[x[1]] or {}) < #(reach[y[1]] or {})
      end)
      local function emit()
        -- bind remaining (unconstrained) parameters by type
        local function fill(q)
          if q > #a.params then
            local args = {}
            for r = 1, #a.params do args[r] = bind[r] end
            local k = a.name .. "(" .. table.concat(args, ", ") .. ")"
            if seen_op[k] then return end
            seen_op[k] = true
            local function inst(atom)
              local o = { atom[1] }
              for r = 2, #atom do local pi = pidx[atom[r]]; o[r] = pi and bind[pi] or atom[r] end
              return o
            end
            local op = { name = a.name, args = args, label = k, pre = {}, neg = {}, add = {}, del = {} }
            for _, at in ipairs(a.pre.pos) do op.pre[#op.pre + 1] = id_of(key(inst(at))) end
            for _, at in ipairs(a.pre.neg) do op.neg[#op.neg + 1] = id_of(key(inst(at))) end
            for _, at in ipairs(a.eff.pos) do local g = inst(at); op.add[#op.add + 1] = id_of(key(g)); new_atoms[#new_atoms + 1] = g end
            for _, at in ipairs(a.eff.neg) do op.del[#op.del + 1] = id_of(key(inst(at))) end
            ops[#ops + 1] = op
            return
          end
          if bind[q] then return fill(q + 1) end
          for _, o in ipairs(objects_of(a.params[q][2])) do bind[q] = o; fill(q + 1) end
          bind[q] = nil
        end
        fill(1)
      end
      local function match(q)
        if q > #order then return emit() end
        local at = order[q]
        for _, args in ipairs(reach[at[1]] or {}) do
          if #args == #at - 1 then
            local ok, set = true, {}
            for r = 2, #at do
              local pi = pidx[at[r]]
              local v = args[r - 1]
              if pi then
                if bind[pi] == nil then
                  if isa_obj(v, a.params[pi][2]) then bind[pi] = v; set[#set + 1] = pi else ok = false; break end
                elseif bind[pi] ~= v then ok = false; break end
              elseif at[r] ~= v then ok = false; break end
            end
            if ok then match(q + 1) end
            for _, pi in ipairs(set) do bind[pi] = nil end
          end
        end
      end
      match(1)
    end
    for _, g in ipairs(new_atoms) do if add_reach(g) then changed = true end end
  end
  local task = { facts = facts, fid = fid, ops = ops, init = {}, goal = {}, goal_neg = {} }
  for _, at in ipairs(prob.init) do task.init[#task.init + 1] = id_of(key(at)) end
  for _, at in ipairs(prob.goal.pos) do task.goal[#task.goal + 1] = id_of(key(at)) end
  for _, at in ipairs(prob.goal.neg) do task.goal_neg[#task.goal_neg + 1] = id_of(key(at)) end
  return task
end

-- search -----------------------------------------------------------------------------
local function state_key(st)
  local ids = {}
  for f in pairs(st) do ids[#ids + 1] = f end
  table.sort(ids)
  return table.concat(ids, ",")
end

local function applicable(op, st)
  for _, f in ipairs(op.pre) do if not st[f] then return false end end
  for _, f in ipairs(op.neg) do if st[f] then return false end end
  return true
end

local function apply(op, st)
  local n = {}
  for f in pairs(st) do n[f] = true end
  for _, f in ipairs(op.del) do n[f] = nil end
  for _, f in ipairs(op.add) do n[f] = true end
  return n
end

local function is_goal(task, st)
  for _, g in ipairs(task.goal) do if not st[g] then return false end end
  for _, g in ipairs(task.goal_neg) do if st[g] then return false end end
  return true
end

-- FF heuristic: relaxed planning graph (delete relaxation, positive
-- preconditions) and relaxed-plan extraction; math.huge if the goal is
-- unreachable even when deletes are ignored.
local function h_ff(task, st, by_pre)
  local level, via = {}, {}
  local frontier = {}
  for f in pairs(st) do level[f] = 0; frontier[#frontier + 1] = f end
  local count = {}
  local ops = task.ops
  local ready = {}
  for i, op in ipairs(ops) do
    count[i] = #op.pre
    if count[i] == 0 then ready[#ready + 1] = i end
  end
  for _, f in ipairs(frontier) do for _, i in ipairs(by_pre[f] or {}) do count[i] = count[i] - 1; if count[i] == 0 then ready[#ready + 1] = i end end end
  local lvl = 0
  local goal_left = 0
  for _, g in ipairs(task.goal) do if level[g] == nil then goal_left = goal_left + 1 end end
  local used = {}
  while goal_left > 0 do
    if #ready == 0 then return math.huge end
    lvl = lvl + 1
    local nxt = {}
    for _, i in ipairs(ready) do
      if not used[i] then
        used[i] = lvl
        for _, f in ipairs(ops[i].add) do
          if level[f] == nil then
            level[f] = lvl; via[f] = i; nxt[#nxt + 1] = f
          end
        end
      end
    end
    ready = {}
    for _, f in ipairs(nxt) do
      for _, g in ipairs(task.goal) do if g == f then goal_left = goal_left - 1 end end
      for _, i in ipairs(by_pre[f] or {}) do count[i] = count[i] - 1; if count[i] == 0 then ready[#ready + 1] = i end end
    end
  end
  -- extract a relaxed plan backwards
  local chosen, n = {}, 0
  local stack = {}
  for _, g in ipairs(task.goal) do stack[#stack + 1] = g end
  local done = {}
  while #stack > 0 do
    local f = table.remove(stack)
    if not done[f] then
      done[f] = true
      local i = via[f]
      if i and not chosen[i] then
        chosen[i] = true; n = n + 1
        for _, p in ipairs(ops[i].pre) do if level[p] > 0 then stack[#stack + 1] = p end end
      end
    end
  end
  return n
end

-- binary min-heap on (h, g, seq)
local function heap_push(h, item)
  h[#h + 1] = item
  local i = #h
  while i > 1 do
    local p = i // 2
    local a, b = h[p], h[i]
    if a[1] < b[1] or (a[1] == b[1] and a[2] <= b[2]) then break end
    h[p], h[i] = b, a; i = p
  end
end
local function heap_pop(h)
  local top = h[1]
  local last = table.remove(h)
  if #h > 0 then
    h[1] = last
    local i = 1
    while true do
      local l, r, m = 2 * i, 2 * i + 1, i
      if l <= #h and (h[l][1] < h[m][1] or (h[l][1] == h[m][1] and h[l][2] < h[m][2])) then m = l end
      if r <= #h and (h[r][1] < h[m][1] or (h[r][1] == h[m][1] and h[r][2] < h[m][2])) then m = r end
      if m == i then break end
      h[i], h[m] = h[m], h[i]; i = m
    end
  end
  return top
end

-- Search the grounded task. opts.search = "gbfs" (default; greedy best-first
-- on h_FF, ties broken by fewer steps) or "bfs" (breadth-first, shortest plan);
-- opts.max_nodes caps expansions. Returns the plan as a list of ops, or nil
-- and a reason.
function M.search(task, opts)
  opts = opts or {}
  local by_pre = {}
  for i, op in ipairs(task.ops) do for _, f in ipairs(op.pre) do by_pre[f] = by_pre[f] or {}; table.insert(by_pre[f], i) end end
  local init = {}
  for _, f in ipairs(task.init) do init[f] = true end
  local parent, pop = {}, {}
  local k0 = state_key(init)
  parent[k0] = false
  local max_nodes = opts.max_nodes or 200000
  local function plan_to(k)
    local out = {}
    while parent[k] do table.insert(out, 1, task.ops[pop[k]]); k = parent[k] end
    return out
  end
  if is_goal(task, init) then return {} end
  local bfs = opts.search == "bfs"
  local open, qhead = {}, 1
  local seq = 0
  if bfs then open[1] = { 0, 0, init, k0 }
  else heap_push(open, { h_ff(task, init, by_pre), 0, init, k0 }) end
  local expanded = 0
  while (bfs and qhead <= #open) or (not bfs and #open > 0) do
    local node
    if bfs then node = open[qhead]; open[qhead] = nil; qhead = qhead + 1 else node = heap_pop(open) end
    local st, k, g = node[3], node[4], node[2]
    expanded = expanded + 1
    if expanded > max_nodes then return nil, "node limit" end
    for i, op in ipairs(task.ops) do
      if applicable(op, st) then
        local ns = apply(op, st)
        local nk = state_key(ns)
        if parent[nk] == nil then
          parent[nk] = k; pop[nk] = i
          if is_goal(task, ns) then return plan_to(nk), expanded end
          if bfs then open[#open + 1] = { 0, g + 1, ns, nk }
          else
            local h = h_ff(task, ns, by_pre)
            if h < math.huge then heap_push(open, { h, g + 1, ns, nk }) end
          end
        end
      end
    end
  end
  return nil, "no plan"
end

-- Simulate the plan from the initial state; true if every step is applicable
-- and the goal holds at the end, else false and the failing step index.
function M.validate(task, plan)
  local st = {}
  for _, f in ipairs(task.init) do st[f] = true end
  for i, op in ipairs(plan) do
    if not applicable(op, st) then return false, i end
    st = apply(op, st)
  end
  return is_goal(task, st), #plan + 1
end

-- One action per line: "name(arg1, arg2)".
function M.format_plan(plan)
  local lines = {}
  for i, op in ipairs(plan) do lines[i] = op.label end
  return table.concat(lines, "\n") .. (#lines > 0 and "\n" or "")
end

-- Load, ground, search, validate: returns {plan_text, steps, valid, expanded}.
function M.solve(domain_text, problem_text, opts)
  local dom = M.parse_domain(domain_text)
  local prob = M.parse_problem(problem_text)
  local task = M.ground(dom, prob)
  local plan, info = M.search(task, opts)
  if not plan then return { plan_text = nil, error = info, ops = #task.ops } end
  local ok = M.validate(task, plan)
  return { plan_text = M.format_plan(plan), steps = #plan, valid = ok, expanded = info, ops = #task.ops }
end

return M
