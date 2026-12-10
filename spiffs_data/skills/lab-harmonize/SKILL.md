---
name: lab-harmonize
description: Harmonize multi-source clinical lab CSVs to US conventional units - drop incomplete rows, parse scientific notation and comma decimals, range-based unit detection with the reference conversion factors, X.XX output; streams any file size and resumes across runs.
---

# Lab Unit Harmonization

The lab-unit-harmonization method as a library. Per row: drop it if any value
is missing (empty, NaN, None, NULL, NA, -999). Per value: parse it
(whitespace, `1.23e2`, `12,34` -> 12.34, thousands separators); if it lies
inside the feature's expected range keep it; otherwise it is taken to be in
an alternative unit and each conversion factor of the feature is tried in
order, the first that lands in range wins; a value that a conversion brings
to within its own rounding uncertainty (the reported decimal places) or 5% of
a boundary is clamped to that boundary; failing that the reciprocal of each
factor is tried (a reference statement written the other way round); a value
nothing resolves is left as is. Output is `X.XX`, same columns as the input,
the id column copied verbatim.

Ranges and factors come from the skill's reference table
`reference/ckd_lab_features.md` (Min, Max, Unit and Conversion columns;
statements `1 A = f B` are read in both directions relative to the
conventional unit).

## Library
- `local L = skill.load("lab-harmonize")`
- `L.run{input=, output=, budget_ms=20000}` - the whole task, **resumable**:
  it streams the CSV, appends harmonized rows to `output`, and stops after
  `budget_ms`, saving its position in `/spiffs/work/lab_harmonize_state.json`
  (`state=` to change). Returns `{done, runs, rows, written, dropped,
  stats}`. A ~1.3 MB file takes two runs on the device: **if `done` is
  false, run the same script again** (lua_run_script, timeout_ms 30000)
  until it returns `done = true`. A finished job returns at once;
  `restart=true` starts over.
- Other options: `reference=` (another table in the same format),
  `id_cols={"patient_id"}` (columns copied verbatim; default the first
  column when it is not a lab feature).
- The pieces: `L.load_reference(path)` -> `ref[feature] = {min, max, unit,
  factors}`; `L.parse_value(raw)` -> value, rounding half-unit;
  `L.harmonize_value(v, ref[feature], h)` -> value, how
  (`ok|converted|clamped|reversed|unresolved`); `L.split_csv(line)`;
  `L.harmonize_row(fields, header, ref, id_cols)`.

## Example
```lua
local L = skill.load("lab-harmonize")
local r = L.run({
  input = "/spiffs/environment/data/ckd_lab_data.csv",
  output = "/spiffs/ckd_lab_data_harmonized.csv",
})
return r   -- done=false: run this script again; done=true: finished
```

## Origin
packaged
