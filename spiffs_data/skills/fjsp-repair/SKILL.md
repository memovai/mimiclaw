# FJSP Repair

Repair a flexible job-shop baseline schedule so that it clears machine
downtime windows and respects precedence, by right-shifting operations in
precedence-aware order and changing machines only within the policy budget.

## Library
- `local F = skill.load("fjsp-repair")`
- `F.parse_instance(text)` — the `instance.txt` format (J M, then per job the
  op count and `k m d ...` pairs); zero-based ids.
- `F.parse_downtime(csv_text)` — `machine,start,end,...` rows.
- `F.repair(inst, baseline, downtime, policy, opts)` — `baseline` and `policy`
  are the decoded JSON files. Returns two values: the solution
  `{status, makespan, schedule}` and metrics
  `{machine_changes, total_start_shift_L1, within_budget}`. `opts.thresh`
  (default 6) is the start shift beyond which an alternate machine is tried.
- `F.schedule_csv(solution)` — the `schedule.csv` text.

## Example
```lua
local F = skill.load("fjsp-repair")
local inst = F.parse_instance(storage.read("/spiffs/data/instance.txt"))
local dt = F.parse_downtime(storage.read("/spiffs/data/downtime.csv"))
local base = json.decode(storage.read("/spiffs/data/baseline_solution.json"))
local pol = json.decode(storage.read("/spiffs/data/policy.json"))
local sol, metrics = F.repair(inst, base, dt, pol)
storage.write("/spiffs/output/solution.json", json.encode(sol))
storage.write("/spiffs/output/schedule.csv", F.schedule_csv(sol))
return { makespan = sol.makespan, metrics = metrics }
```

## Origin
packaged
