# Rebalance Routing

Plan pickup and drop-off routes for a fleet of rebalancing vehicles over
stations with a shared depot, minimising great-circle travel distance plus a
penalty for unmet targets. Returns the complete report structure.

## Library
- `local M = skill.load("rebalance-routing")`
- `M.plan(data, opts)` — `data` is the decoded `data.json` (fields `depot`,
  `stations`, `vehicle_count`, `vehicle_capacity`, `penalty_weight`);
  `opts.budget_ms` bounds the search (default 20000; keep it under the
  `timeout_ms` you pass to lua_run_script). Returns two values: the report
  `{summary, vehicles, stations}` ready for `json.encode`, and search stats
  `{evaluations, elapsed_ms, restarts}` for your reply.
- `M.haversine_miles(lat1, lon1, lat2, lon2)` — great-circle miles, R = 3960.

## Example
```lua
local M = skill.load("rebalance-routing")
local data = json.decode(storage.read("/spiffs/data.json"))
local report, stats = M.plan(data, { budget_ms = 20000 })
storage.write("/spiffs/report.json", json.encode(report))
return { summary = report.summary, search = stats }
```
Run with `lua_run_script` and `timeout_ms` 30000; the search is deterministic.

## Origin
packaged
