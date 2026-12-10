---
name: transit-search
description: Find a transiting exoplanet's orbital period in a light curve with strong stellar variability - quality filter, outlier rejection, robust flatten, Box Least Squares period search with SDE, refinement; streams large files and resumes across runs.
---

# Transit Search

The exoplanet-workflows pipeline as a library, sized for this device:

1. **Filter**: stream the text light curve (columns time, flux, quality
   flag, flux error; `#` lines are comments), keep finite points whose flag
   equals `good_flag` (default 0), bin to 10 min, dropping points more than
   5 flux errors from their bin's median (flares, cosmic rays).
2. **Detrend**: divide by a robust sliding local-quadratic trend (window
   0.5 d: longer than a transit, shorter than the rotation; 3 refits with
   3-sigma masking, the Savitzky-Golay-style `flatten`), then clip the
   flattened curve at +3 / -5 sigma (dips are kept).
3. **Search**: Box Least Squares (Kovacs et al. 2002) on 30-min bins over a
   log-period grid from 0.5 d to half the baseline (at least two transits),
   durations 0.04-0.2 d, duty cycle 0.5-15%; power = Y^2/(W(1-W)) for a dip;
   the signal detection efficiency (SDE) of the top peak is reported.
4. **Refine**: finer BLS (10-min bins, finer phase and period steps) within
   +-0.5% of the three strongest distinct peaks; the best refined peak is
   the period.

## Library
- `local T = skill.load("transit-search")`
- `T.run{input=, output=}` - the whole pipeline, **resumable**. The
  pipeline needs many 30 s script runs on the device: each call works for
  `budget_ms` (default 20000, on the device clock), saves its progress in
  `/spiffs/work/transit-search_state.json` (`state=` to change) and
  returns `{done=false, stage, progress}` while work remains. **Run the
  same script again (lua_run_script, timeout_ms 30000) until it returns
  `done = true`**, without changing it: a 27-day, 2-min TESS sector takes
  about 23 runs (load 2, flatten 4, search 15, refine 2-3). The finishing
  call returns `{done=true, period, period_str (5 decimals), t0, duration,
  depth, power, sde, candidates}` and writes `period_str` to `output`.
  A finished job returns at once; if `output` is missing it starts over;
  `restart=true` starts over.
- Options (any key of `T.DEFAULTS`): `good_flag` (nil keeps every flag),
  `window_days`, `period_min`, `period_max`, `durations`, `n_peaks`, ...
- The pieces: `T.load_binned(path, o)`, `T.flatten(lc, o)`,
  `T.rebin(curve, minutes)`, `T.bls_power(B, P, durations, phase_dt, max_q,
  min_q)`, `T.next_period(P, o, baseline)`.

## Example
```lua
local T = skill.load("transit-search")
local r = T.run({ input = "/spiffs/data/tess_lc.txt", output = "/spiffs/period.txt" })
return r   -- done=false: run this script again; done=true: period written
```

## Origin
packaged
