# UC Heuristic

Day-ahead unit commitment without a MILP solver, for pglib-uc style cases
(`time_periods, demand, reserves, thermal_generators, renewable_generators`):
priority-list commitment (full-load average cost) with minimum up/down,
initial-condition and must-run repairs; an hourly merit-order dispatch over
the convex piecewise cost segments inside ramp, startup/shutdown capability
and reserve-deliverability limits, with ramp look-ahead (floors and ceilings
moved to earlier hours) and renewables curtailed only to balance; then a local
search over each unit's on/off row (remove a block, fill a gap, trim or
extend block ends) that keeps every change that stays feasible and lowers the
cost. Costs follow the case: piecewise production cost at actual output plus
the startup tier chosen by the hours offline. An independent validator
recomputes every constraint family before the report is written.

## Library
- `local UC = skill.load("uc-heuristic")`
- `UC.run(opts)` — the whole task, **resumable** for the 30 s script limit
  (on the device the full search takes several minutes). Each run budgets
  itself on the device clock (`timer.now_ms()`; pass `t_start =
  timer.now_ms()` taken at the top of the script), stops between steps
  (commitment repairs, search evaluations, report generators), checkpoints
  in `/spiffs/work/` (a binary copy of the case and the search state) and
  returns `{done, phase, cost, cost_initial, evals, evals_total, runs, ms}`:
  run 1 reads the case, the next runs build the commitment and continue the
  local search, and the last runs (search converged, or only the runs left
  before `max_runs` = 8 that the report needs) write the report in parts
  and return `done = true`. **Run the same script again until it returns
  `done = true`** (up to 8 runs of ~14-17 s; `report` is complete only in
  the last one). opts: `case` (`/spiffs/network.json`), `report`
  (`/spiffs/report.json`, the task's format, `solver_status`
  `"heuristic_feasible"`, `reported_mip_gap` null, all `constraint_check`
  values recomputed), `budget_ms` (14000), `hard_ms` (22000: no step is
  started that could, at twice its measured time, end later), `max_runs`
  (8), `max_evals`, `restart = true` to start over.
- One-shot, no time limit (host-sized work): `local S, info = UC.solve(P,
  {budget = n})` with `P = UC.parse_case(json.decode(text))`, then
  `UC.write_report(P, S, info, path)` (or in parts: `UC.report_step(P, S,
  info, path, W, stop)` until `W.stage == "done"`); `UC.validate(P, S)` → checks table,
  max balance violation, max reserve shortfall; `UC.cost(P, S)`.

## Example (one script, run repeatedly until done)
```lua
local t_start = timer.now_ms()
local UC = skill.load("uc-heuristic")
return UC.run({ t_start = t_start, case = "/spiffs/network.json",
                report = "/spiffs/report.json" })
```

## Origin
packaged
