# PDDL Planner

Classical planning for STRIPS + typing PDDL (negative preconditions and
goals are also accepted): load a domain and a problem, ground the actions by
relaxed reachability, search for a sequential plan, validate it by
simulation, and write it one action per line as `name(arg1, arg2, ...)`.

## Library
- `local PL = skill.load("pddl-planner")`
- `PL.solve(domain_text, problem_text, opts)` — the whole pipeline. Returns
  `{plan_text, steps, valid, expanded, ops}` or `{plan_text=nil, error}`.
  `opts.search` = `"gbfs"` (default: greedy best-first on the FF
  relaxed-plan heuristic) or `"bfs"` (breadth-first, shortest plan);
  `opts.max_nodes` caps expansions (default 200000).
- Steps, if needed separately: `PL.parse_domain(text)`,
  `PL.parse_problem(text)`, `PL.ground(dom, prob)` → task with `ops`
  (each op has `label` = `name(a, b)`), `PL.search(task, opts)` → list of ops,
  `PL.validate(task, plan)` → `true|false, step`, `PL.format_plan(plan)` → text.

Plans are validated inside `solve` (`valid`); write only valid plans. Small
problems (tens to a few hundred ground actions) solve in well under a second;
the state space grows fast with more goods, markets and levels.

## Example
```lua
local PL = skill.load("pddl-planner")
local tasks = json.decode(storage.read("/spiffs/problem.json"))
local out = {}
for _, t in ipairs(tasks) do
  local r = PL.solve(storage.read("/spiffs/" .. t.domain), storage.read("/spiffs/" .. t.problem))
  assert(r.plan_text and r.valid, "no valid plan for " .. t.id)
  storage.write("/spiffs/" .. t.plan_output, r.plan_text)
  out[t.id] = r.steps
end
return out
```

## Origin
packaged
