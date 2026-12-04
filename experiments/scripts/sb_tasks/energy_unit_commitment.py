"""energy-unit-commitment: 48-hour day-ahead unit commitment, 73 thermal and
81 renewable units (pglib-uc format, 90 KB network.json) -> report.json.

Input copied as it is (the Dockerfile only copies network.json to /root/).
The task image offers scipy's MILP (HiGHS); the device has no solver, so the
packaged library is a priority-list commitment with min up/down repairs, a
merit-order dispatch with ramp look-ahead inside ramp / startup / shutdown /
reserve-deliverability limits, and a local search over unit on/off rows. It
reports solver_status "heuristic_feasible" and reported_mip_gap null (both
allowed by the prompt). The verifier recomputes every constraint family and
the cost, and requires the cost to be within 10% of its own time-limited HiGHS
incumbent (mip_rel_gap 5%, 240 s limit), re-solved on each verification
(about 2.5-3 minutes on the host; the incumbent was 1,257,711).

Device adaptation: measured on the board, device Lua runs this search about
1000x slower than the host, so the search does not fit one 30 s script run
(it hit the limit with no checkpoint). The library is resumable and budgets
each run on the device clock (timer.now_ms(), ~20 s): run 1 decodes the case
and stores a compact binary copy in /spiffs/work/, later runs build the
priority-list commitment and continue the local search from a binary
checkpoint (/spiffs/work/uc-heuristic_state*: commitment rows, current
dispatch, search position); the last run (search converged, or run 8) writes
report.json and returns done=true. The search visits exactly the moves of the
one-shot solve (same trajectory), only faster: hours before a re-dispatch are
shared, a repaired pass restarts at the repaired hour, and a candidate's pass
stops where its schedule rejoins the current one. Offline under
DEVICE_SLOWDOWN=1200: 8 runs of <= 21.5 s, ~420 evaluations, cost ~1.33 M
(HiGHS incumbent 1.258 M; limit +10%).
Second device bench (2026-09-25): runs 1-4 took 26.8-27.3 s against the 20 s
budget and every later run (the report: dispatch with reserves, validator
and ~87 KB of JSON in one step) hit the 30 s limit. Now: budget 14 s per run,
and a step (commitment repair, search evaluation, report generator) is not
started when twice the longest one so far, plus the last checkpoint write,
would pass 22 s; the report is written in parts across runs (canonical
dispatch checkpointed with its reserves, then the head, then the generator
lists; the file is appended at a recorded length, so a cut run is redone
exactly); the search ends when the runs left before run 8 are just enough
for the report (estimated as 50 search evaluations' time). Same trajectory
and, at the same evaluation count, the same report as the one-shot solve.
Offline: DEVICE_SLOWDOWN=1200, 8 runs of <= 17 s, ~210-260 evaluations,
cost ~1.364-1.373 M; DEVICE_SLOWDOWN=2500, 7-8 runs (run 1, the case decode
with the host shim's Lua json.decode, ~22 s), ~47 evaluations, cost 1.383 M.
The checkpoint lives in work/, which
the runner clears before each run."""
TASK = "energy-unit-commitment"
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="90 KB UC case, 73 thermal x 48 h; priority list + look-ahead merit-order dispatch + local search in Lua, resumable across runs; verifier recomputes feasibility and compares cost with a HiGHS incumbent (10%)")
LIBS = ["uc-heuristic"]
OUTPUTS = ["report.json"]
