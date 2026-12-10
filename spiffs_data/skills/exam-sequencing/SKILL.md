---
name: exam-sequencing
description: Assign exam blocks to ordered slots to minimise back-to-back, triple-window and four-slot pressure costs under front-loading (large block -> early slot). Iterated local search with exact incremental costs; resumable across runs.
---

# Exam Block Sequencing

Sequencing problem: `n` blocks into `n` ordered slots; cost = weighted
co-enrolment counts over slot windows (pairs for back-to-back, ordered
triplets for three-slot windows, the four-slot pressure term
`trip(a,b,c)+trip(a,c,d)` where two triple windows overlap); every large
block must sit in an early slot. `instance.json` names the slot windows and
the front-loading sets; `pair_counts.csv` / `triplet_counts.csv` are ordered
keys, never symmetrised.

## Library
- `local X = skill.load("exam-sequencing")`
- `X.run(opts)` — the whole task in one call: reads `instance.json`,
  `pair_counts.csv`, `triplet_counts.csv` from `opts.data_dir`
  (default `/spiffs/data`), runs iterated local search for
  `opts.budget_ms` (default 20000; keep under the script timeout), writes
  `schedule.csv` and `metrics.json` into `opts.out_dir` (default
  `/spiffs/output`). Returns `metrics, stats, schedule`. **If
  `out_dir/schedule.csv` already exists the search continues from it**, so
  calling `X.run` again improves the same incumbent; `stats.start_objective`
  and `metrics.objective` show the gain of each call.
- **Call `X.run` once per script.** The sandbox stops a script at
  `timeout_ms` (30 s at most); `X.run` keeps its search inside the time the
  script has left, so a second call in the same script gets little or no
  search time (`stats.skipped` says so). For more search, run the script
  again: it resumes from the saved schedule.
- `X.load(dir)`, `X.metrics(D, seq)`, `X.feasible(D, seq)` (returns
  `ok, reason`; accepts the schedule list `X.run` returns),
  `X.ils(D, opts)`, `X.anneal(D, opts)`, `X.schedule_csv(D, seq)`, `X.metrics_json(m)` — the pieces, for custom
  pipelines; every `seq` argument also accepts the `{slot=, block=}` list.

## Method (for formulation.md / report.md)
Exact objective recomputation per window; moves are feasible swaps and
insertions (a move is skipped when it would put a large block in a late
slot); first-improvement descent to a local minimum, then perturb with
`kick` random feasible swaps (default 3) and descend again, accepting equal
or better walks and worse ones with probability `worse_p` (default 0.1).
Heuristic: no bound, no optimality claim; report the objective per call.

## Example: run the search, then run it again to keep improving
```lua
local X = skill.load("exam-sequencing")
local m, st = X.run({ budget_ms = 20000 })
return { objective = m.objective, metrics = m, rounds = st.rounds,
         evals = st.evals, warm_start = st.warm_start, start_objective = st.start_objective }
```
Set `timeout_ms = 30000` on `lua_run_script`. On this MCU one call makes
about 20,000 move evaluations, which is 5-8 descent rounds, so a single call
is rarely enough: run the same script 4-6 times (each call resumes from the
saved schedule) and stop after two consecutive calls that do not lower
`objective`. Then write `formulation.md` and `report.md` from the
returned metrics (objective, the five components, feasibility check, the
method above and the number of rounds/evaluations per call).

## Origin
packaged
