-- transit-search: find a transiting planet's period in a light curve dominated
-- by stellar variability, on a device with a small heap and short script runs.
-- Pipeline (the exoplanet-workflows / light-curve-preprocessing / BLS skills):
--  1. load: stream the text light curve (time, flux, quality, flux_err), keep
--     good-quality finite points, bin to `bin_min` minutes, rejecting points
--     far (`clip_point` x flux_err) from their bin median (flares, cosmic rays)
--  2. flatten: divide by a robust sliding local-quadratic trend (window
--     `window_days`, iterative `sigma_fit` clipping of the fit mask; the
--     Savitzky-Golay-style `flatten` of lightkurve), then clip outliers of the
--     flattened curve (`sigma_upper` above, `sigma_lower` below)
--  3. search: Box Least Squares (Kovacs et al. 2002) on a log-period grid with
--     phase-binned cumulative sums over a duration grid; power = Y^2/(W(1-W))
--     for a dip; signal detection efficiency (SDE) over the spectrum
--  4. refine: finer BLS around the strongest distinct peaks on the full binned
--     curve; the best refined peak is the period
-- Every stage checkpoints to a state file, so the work spans as many script
-- runs as the device needs: M.run() continues where the previous run stopped.
local M = {}

local floor, sqrt, log, exp, abs = math.floor, math.sqrt, math.log, math.exp, math.abs

M.DEFAULTS = {
  good_flag = 0,          -- quality flag value of good cadences (nil: keep all)
  bin_min = 10,           -- binning of the prepared curve, minutes
  clip_point = 5,         -- in-bin rejection, in units of the point's flux_err
  window_days = 0.5,      -- flatten window: longer than a transit, shorter than rotation
  node_step = 3,          -- trend evaluated every 3rd bin, linear in between
  sigma_fit = 3, fit_iter = 3,
  sigma_upper = 3, sigma_lower = 5,
  period_min = 0.5, period_max = nil,   -- nil: half the baseline (>= 2 transits)
  durations = { 0.04, 0.06, 0.09, 0.135, 0.2 },   -- days (geometric, x1.5)
  max_q = 0.15,           -- largest duty cycle searched (duration / period)
  min_q = 0.005,          -- smallest duty cycle searched (long periods skip very short boxes)
  oversample = 1,         -- period grid: dlnP = shortest duration searched / (baseline * oversample)
  search_bin_min = 30,    -- coarser bins for the coarse search
  phase_dt = 0.02,        -- phase-bin width in days for the coarse search
  n_peaks = 3,            -- distinct peaks refined
  refine_frac = 0.005,    -- refine window: +-0.5% of the peak period
  refine_oversample = 5, refine_phase_dt = 0.01,
  budget_ms = 20000,      -- per run, on timer.now_ms (the device clock)
}

local function median_sorted(b, n)
  if n == 0 then return nil end
  if n % 2 == 1 then return b[(n + 1) // 2] end
  return 0.5 * (b[n // 2] + b[n // 2 + 1])
end

-- Median and MAD-based sigma of a[1..n] using one scratch array (reused).
local function med_sigma(a, n, scratch)
  n = n or #a
  local b = scratch or {}
  for i = 1, n do b[i] = a[i] end
  for i = #b, n + 1, -1 do b[i] = nil end
  table.sort(b)
  local med = median_sorted(b, n)
  for i = 1, n do b[i] = abs(b[i] - med) end
  table.sort(b)
  return med, 1.4826 * median_sorted(b, n)
end

-- 1. Stream the light curve and bin it. Returns {t, f, n} per bin (bin mean
-- time, mean flux, points kept) and stats.
-- Resumable: opts.from = {offset, t_first, stats} continues a walk that
-- stopped at a bin boundary; opts.stop() -> true stops at the next bin
-- boundary, and the third return value is then that resume point.
local BIN_SCRATCH = {}
function M.load_binned(path, o, opts)
  opts = opts or {}
  local size = assert(storage.size(path), "cannot open " .. path)
  local bw = o.bin_min / 1440
  local clip, good_flag = o.clip_point, o.good_flag
  local T, F, N = {}, {}, {}
  local cur, pt, pf, pe = nil, {}, {}, {}
  local from = opts.from or {}
  local st = from.stats or { lines = 0, good = 0, bad_flag = 0, rejected = 0 }
  local lines, good, bad, rejected = st.lines, st.good, st.bad_flag, st.rejected
  local t_first = from.t_first
  local stop = opts.stop
  local tonumber, floor_, abs_, max_ = tonumber, floor, abs, math.max
  local function close()
    local k = #pf
    if k == 0 then return end
    local med, sd = med_sigma(pf, k, BIN_SCRATCH)
    if k < 3 then sd = 0 end
    local st_, sf, n = 0, 0, 0
    for i = 1, k do
      local lim = clip * max_(pe[i] or 0, sd)
      if lim <= 0 or abs_(pf[i] - med) <= lim then
        st_ = st_ + pt[i]; sf = sf + pf[i]; n = n + 1
      else rejected = rejected + 1 end
    end
    if n > 0 then
      local j = #T + 1
      T[j] = st_ / n; F[j] = sf / n; N[j] = n
    end
    for i = k, 1, -1 do pt[i] = nil; pf[i] = nil; pe[i] = nil end
  end
  local off, rest = from.offset or 0, ""
  local resume
  while off < size and not resume do
    local base = off - #rest            -- file offset of text[1]
    local d = storage.read(path, off, 32768)
    off = off + #d
    local text = rest .. d
    local last = text:match(".*()\n")
    if off >= size then text = text .. "\n"; last = #text end
    if last then rest = text:sub(last + 1); text = text:sub(1, last) else rest = text; text = "" end
    -- (comment lines need no test of their own: their first field is not a number)
    for p0, line in text:gmatch("()([^\n]+)") do
      local a, b, c, e = line:match("^%s*(%S+)%s+(%S+)%s*(%S*)%s*(%S*)")
      local t, f = tonumber(a), tonumber(b)
      if t and f and t == t and f == f then
        local q = tonumber(c)
        if good_flag ~= nil and q ~= nil and q ~= good_flag then
          lines = lines + 1; bad = bad + 1
        else
          t_first = t_first or t
          local k = floor_((t - t_first) / bw)
          if k ~= cur then
            if cur ~= nil and stop and stop() then resume = base + p0 - 1; break end
            close(); cur = k
          end
          lines = lines + 1; good = good + 1
          local j = #pt + 1
          pt[j] = t; pf[j] = f; pe[j] = tonumber(e)
        end
      end
    end
    text = nil
    collectgarbage("collect")
  end
  close()
  st = { lines = lines, good = good, bad_flag = bad, rejected = rejected, bins = #T }
  return { t = T, f = F, n = N }, st, resume and { offset = resume, t_first = t_first, stats = st } or nil
end

-- Weighted local quadratic fit of y(x) around x0 over points lo..hi with
-- weights wm (the fit weight, 0 for a point outside the fit mask). A masked
-- point adds exact zeros, so the sums are those of the fit over the unmasked
-- points alone.
local function local_quad(x, y, wm, lo, hi, x0)
  local s0, s1, s2, s3, s4, t0, t1, t2 = 0, 0, 0, 0, 0, 0, 0, 0
  for i = lo, hi do
    local wi, dx = wm[i], x[i] - x0
    local dx2 = dx * dx
    local a = wi * dx2
    s0 = s0 + wi; s1 = s1 + wi * dx; s2 = s2 + a
    s3 = s3 + a * dx; s4 = s4 + a * dx2
    local wy = wi * y[i]
    t0 = t0 + wy; t1 = t1 + wy * dx; t2 = t2 + wy * dx2
  end
  if s0 <= 0 then return nil end
  -- solve [s0 s1 s2; s1 s2 s3; s2 s3 s4] c = [t0 t1 t2] for c0 (Cramer)
  local det = s0 * (s2 * s4 - s3 * s3) - s1 * (s1 * s4 - s3 * s2) + s2 * (s1 * s3 - s2 * s2)
  if abs(det) < 1e-300 * math.max(1, s0 * s0 * s0) or det == 0 then return t0 / s0 end
  local c0 = (t0 * (s2 * s4 - s3 * s3) - s1 * (t1 * s4 - s3 * t2) + s2 * (t1 * s3 - s2 * t2)) / det
  if c0 ~= c0 then return t0 / s0 end
  return c0
end

-- 2. Flatten: relative flux = flux / trend - 1. The trend is the weighted
-- local quadratic over +-window/2 around each node (every `node_step`-th
-- bin; linear interpolation between nodes), refit `fit_iter` times with
-- points beyond `sigma_fit` masked. Consumes `lc` (arrays reused in place).
-- Returns {t, y, w (points per bin)} and stats.
-- Resumable between fits: opts.from = {it, mask} continues after fit it-1
-- (mask: string, "1" for a point inside the fit mask); opts.stop(ms_per_fit)
-- -> true pauses before the next fit, and the third return value is then
-- {it, mask} (the first return values are nil).
function M.flatten(lc, o, opts)
  opts = opts or {}
  local t, f, n = lc.t, lc.f, lc.n
  local N = #t
  local h = o.window_days / 2
  local step = o.node_step or 3
  local nodes = {}
  for i = 1, N, step do nodes[#nodes + 1] = i end
  if nodes[#nodes] ~= N then nodes[#nodes + 1] = N end
  local r, scratch, tv = {}, {}, {}
  local wm = {}
  local from = opts.from
  local it0 = 1
  if from then
    it0 = from.it
    local mask = from.mask
    for i = 1, N do
      wm[i] = mask:byte(i) == 49 and n[i] or 0
    end
  else
    for i = 1, N do wm[i] = n[i] end
  end
  local sig
  collectgarbage("collect")
  local niter = o.fit_iter + 1
  for it = it0, niter do
    local tf = timer.now_ms()
    local lo, hi = 1, 1
    for m, i in ipairs(nodes) do
      while t[lo] < t[i] - h do lo = lo + 1 end
      while hi < N and t[hi + 1] <= t[i] + h do hi = hi + 1 end
      tv[m] = local_quad(t, f, wm, lo, hi, t[i]) or f[i]
    end
    for m = 1, #nodes - 1 do
      local a, b = nodes[m], nodes[m + 1]
      local ta, va, vb = t[a], tv[m], tv[m + 1]
      local dt = t[b] - ta
      for i = a, b do
        local tr = dt > 0 and va + (vb - va) * (t[i] - ta) / dt or va
        r[i] = f[i] / tr - 1
      end
    end
    if #nodes == 1 then r[1] = f[1] / tv[1] - 1 end
    local _
    _, sig = med_sigma(r, N, scratch)
    local thr = o.sigma_fit * sig
    for i = 1, N do
      local ri = r[i]
      wm[i] = (ri <= thr and ri >= -thr) and n[i] or 0
    end
    if it < niter and opts.stop and opts.stop(timer.now_ms() - tf) then
      local mk = {}
      for i = 1, N do mk[i] = wm[i] ~= 0 and "1" or "0" end
      return nil, nil, { it = it + 1, mask = table.concat(mk) }
    end
  end
  scratch, tv, nodes, wm = nil, nil, nil, nil
  lc.f = nil
  -- clip outliers of the flattened curve, compacting in place
  local j, clipped = 0, 0
  for i = 1, N do
    if r[i] <= o.sigma_upper * sig and r[i] >= -o.sigma_lower * sig then
      j = j + 1; t[j] = t[i]; r[j] = r[i]; n[j] = n[i]
    else clipped = clipped + 1 end
  end
  for i = N, j + 1, -1 do t[i] = nil; r[i] = nil; n[i] = nil end
  return { t = t, y = r, w = n }, { sigma = sig, clipped = clipped, kept = j }
end

-- Rebin a flattened curve to `bin_min` minutes (weighted means).
function M.rebin(fl, bin_min)
  local bw = bin_min / 1440
  local T, Y, W = {}, {}, {}
  local t, y, w = fl.t, fl.y, fl.w
  local cur, st_, sy, sw = nil, 0, 0, 0
  local t0 = t[1]
  for i = 1, #t do
    local k = floor((t[i] - t0) / bw)
    if k ~= cur then
      if sw > 0 then local j = #T + 1; T[j] = st_ / sw; Y[j] = sy / sw; W[j] = sw end
      cur, st_, sy, sw = k, 0, 0, 0
    end
    st_ = st_ + w[i] * t[i]; sy = sy + w[i] * y[i]; sw = sw + w[i]
  end
  if sw > 0 then local j = #T + 1; T[j] = st_ / sw; Y[j] = sy / sw; W[j] = sw end
  return { t = T, y = Y, w = W }
end

-- Normalise weights to sum 1 and subtract the weighted mean: BLS inputs.
local function bls_prep(c)
  local sw, sy = 0, 0
  for i = 1, #c.t do sw = sw + c.w[i]; sy = sy + c.w[i] * c.y[i] end
  local mean = sy / sw
  local x, wy, wn = {}, {}, {}
  local tref = c.t[1]
  for i = 1, #c.t do
    x[i] = c.t[i] - tref
    wn[i] = c.w[i] / sw
    wy[i] = wn[i] * (c.y[i] - mean)
  end
  return { x = x, w = wn, wy = wy, tref = tref, n = #c.t, span = c.t[#c.t] - c.t[1] }
end

-- BLS power at one period: best over durations and phases of Y^2/(W(1-W)) for
-- a dip (Y < 0). Returns power, duration, phase start (0..1), depth.
-- (The phase bin of a point is x*fr // 1 % nb, which equals the
-- floor((x*fr) % nb) it stands for: fmod is exact.)
local SW, SY = {}, {}
function M.bls_power(B, P, durations, phase_dt, max_q, min_q)
  min_q = min_q or 0
  local nb = math.max(20, math.ceil(P / phase_dt))
  local x, w, wy = B.x, B.w, B.wy
  local fr = nb / P
  local SW, SY = SW, SY
  for k = 1, nb do SW[k] = 0; SY[k] = 0 end
  for i = 1, B.n do
    local k = x[i] * fr // 1 % nb + 1
    SW[k] = SW[k] + w[i]; SY[k] = SY[k] + wy[i]
  end
  for k = 1, nb do SW[nb + k] = SW[k]; SY[nb + k] = SY[k] end
  local best, bd, bk, bdepth = 0, nil, nil, nil
  for di = 1, #durations do
    local D = durations[di]
    if D / P <= max_q and D / P >= min_q then
      local L = math.max(1, floor(D / P * nb + 0.5))
      local cw, cy = 0, 0
      for k = 1, L do cw = cw + SW[k]; cy = cy + SY[k] end
      for k = 1, nb do
        if cy < 0 then
          local den = cw * (1 - cw)
          local p = cy * cy / den
          if p > best and cw < 1 then best, bd, bk, bdepth = p, L * P / nb, k, -cy / den end
        end
        local kL = k + L
        cw = cw + SW[kL] - SW[k]; cy = cy + SY[kL] - SY[k]
      end
    end
  end
  return best, bd, bk and (bk - 1) / nb or nil, bdepth
end

-- Period grid: geometric steps dlnP = D(P) / (baseline * oversample), where
-- D(P) is the shortest duration searched at P (max(min duration, min_q * P)),
-- so a transit drifts by at most D/oversample across the baseline.
function M.next_period(P, o, baseline)
  local d = o.durations[1]
  for _, x in ipairs(o.durations) do if x < d then d = x end end
  if o.min_q * P > d then d = o.min_q * P end
  return P * exp(d / (baseline * o.oversample))
end

function M.grid_count(pmin, pmax, o, baseline)
  local n, P = 0, pmin
  while P <= pmax do n = n + 1; P = M.next_period(P, o, baseline) end
  return n
end

-- Intermediates are kept in binary rows (string.pack: doubles `d` and
-- integers `j`, little-endian), which read back to the very same values and
-- cost one C call per few hundred rows instead of a text parse.
local ROWS = 300
local function rows_pack(fmt1, cols)
  local n, nc = #cols[1], #cols
  local parts, vals = {}, {}
  for i = 1, n, ROWS do
    local j = math.min(n, i + ROWS - 1)
    local m = 0
    for r = i, j do for c = 1, nc do m = m + 1; vals[m] = cols[c][r] end end
    parts[#parts + 1] = string.pack("<" .. string.rep(fmt1, j - i + 1), table.unpack(vals, 1, m))
  end
  return table.concat(parts)
end

local function rows_read(path, fmt1)
  local data = assert(storage.read(path), "no file " .. path)
  local nc, size = #fmt1, string.packsize("<" .. fmt1)
  local n = #data // size
  local cols = {}
  for c = 1, nc do cols[c] = {} end
  local pos, r = 1, 0
  while r < n do
    local k = math.min(ROWS, n - r)
    local v = { string.unpack("<" .. string.rep(fmt1, k), data, pos) }
    pos = v[#v]
    local m = 0
    for _ = 1, k do
      r = r + 1
      for c = 1, nc do m = m + 1; cols[c][r] = v[m] end
    end
  end
  return cols
end

-- The prepared (flattened) curve is kept rounded as "%.6f %.4e %d" (time,
-- relative flux, points per bin): the searches run on these rounded values.
-- save_curve rounds `c` so, in place, and stores it (binary rows);
-- load_curve reads it back.
function M.save_curve(path, c)
  local T, Y = c.t, c.y
  local fmt = string.format
  for i = 1, #T do
    T[i] = tonumber(fmt("%.6f", T[i])); Y[i] = tonumber(fmt("%.4e", Y[i]))
    if i % 1000 == 0 then collectgarbage("step") end
  end
  storage.write(path, rows_pack("ddj", { T, Y, c.w }))
end

function M.load_curve(path)
  local c = rows_read(path, "ddj")
  return { t = c[1], y = c[2], w = c[3] }
end

local function peaks_of(cells, n)
  local list = {}
  for _, v in pairs(cells) do list[#list + 1] = v end
  table.sort(list, function(a, b) return a[2] > b[2] end)
  local peaks = {}
  for _, v in ipairs(list) do
    local ok = true
    for _, q in ipairs(peaks) do if abs(v[1] - q[1]) / q[1] < 0.02 then ok = false; break end end
    if ok then peaks[#peaks + 1] = v end
    if #peaks >= n then break end
  end
  return peaks
end

-- The whole pipeline, resumable. opts: input (light curve path), output
-- (period file, written when done), state (default
-- /spiffs/work/transit-search_state.json), budget_ms (default 20000, measured on
-- timer.now_ms, i.e. on the device clock), restart, and any M.DEFAULTS key.
-- Each call works until its budget is spent, saves its progress and returns
-- {done=false, stage, progress}; run the same script again until it returns
-- {done=true, period, period_str, t0, duration, depth, power, sde,
-- candidates, ...}. A finished job returns at once unless its output file
-- is gone, which starts a fresh job.
-- Work files next to the state: _bins.bin (the 10-min bins), _curve.bin (the
-- flattened curve, rounded as the method prescribes), _search.bin (the BLS
-- inputs of the coarse search), _cells.txt (the coarse spectrum's cell
-- maxima so far).
function M.run(opts)
  opts = opts or {}
  local t0 = timer.now_ms()
  local o = {}
  for k, v in pairs(M.DEFAULTS) do o[k] = v end
  for k, v in pairs(opts) do o[k] = v end
  local budget = o.budget_ms
  local statep = o.state or "/spiffs/work/transit-search_state.json"
  local stem = statep:gsub("%.json$", "")
  local binsp, curvep, searchp, cellsp = stem .. "_bins.bin", stem .. "_curve.bin", stem .. "_search.bin", stem .. "_cells.txt"
  local function spent() return timer.now_ms() - t0 end
  local function left() return budget - spent() end
  local st
  if not o.restart and storage.exists(statep) then st = json.decode(storage.read(statep)) end
  if st and st.input ~= o.input then st = nil end
  if st and st.stage == "done" then
    if o.output and not storage.exists(o.output) then st = nil      -- output removed: a new job
    else local r = st.result; r.runs = st.runs; r.note = "already complete"; return r end
  end
  st = st or { input = o.input, stage = "load", runs = 0 }
  st.runs = st.runs + 1
  local function save() storage.write(statep, json.encode(st)) end
  local function pause(progress)
    save()
    return { done = false, stage = st.stage, runs = st.runs, progress = progress, ms = spent(),
             note = "run the same script again to continue" }
  end

  -- 1. stream and bin (resumes at a bin boundary)
  if st.stage == "load" then
    local lc, ls, resume = M.load_binned(o.input, o, {
      from = st.load_from,
      stop = function() return spent() > 0.85 * budget end,   -- leaves time to write the bins
    })
    -- bins so far are appended to the bins file; a resumed walk continues it
    local rows = #lc.t > 0 and rows_pack("ddj", { lc.t, lc.f, lc.n }) or ""
    if st.load_from then storage.append(binsp, rows) else storage.write(binsp, rows) end
    rows, lc = nil, nil
    if resume then
      st.load_from = resume
      return pause(string.format("load: %d of %d bytes", resume.offset, storage.size(o.input)))
    end
    st.load_from = nil
    st.load_stats = ls
    st.load_stats.bins = nil
    st.stage = "flatten"
    collectgarbage("collect")
  end

  -- 2. flatten (resumes between fits)
  if st.stage == "flatten" and spent() > 0.3 * budget then
    return pause("binned")                       -- a fit and its set-up need most of a run
  end
  if st.stage == "flatten" then
    local c = rows_read(binsp, "ddj")
    local lc = { t = c[1], f = c[2], n = c[3] }
    c = nil
    collectgarbage("collect")
    if not st.load_stats.bins then st.load_stats.bins = #lc.t end
    local fit_ms = st.fit_ms
    local fl, fs, resume = M.flatten(lc, o, {
      from = st.flat_from,
      stop = function(ms)
        fit_ms = math.max(fit_ms or 0, ms)
        return left() < 1.15 * fit_ms + 0.05 * budget
      end,
    })
    st.fit_ms = fit_ms
    if resume then
      st.flat_from = resume
      return pause(string.format("flatten: fit %d of %d", resume.it, o.fit_iter + 1))
    end
    lc = nil
    collectgarbage("collect")
    st.flat_from = nil
    st.flat_stats = fs
    st.baseline = fl.t[#fl.t] - fl.t[1]            -- of the unrounded curve, as before
    M.save_curve(curvep, fl)                        -- fl is now the rounded curve
    collectgarbage("collect")
    -- the coarse search's inputs, from the saved (rounded) curve as before
    local B = bls_prep(M.rebin(fl, o.search_bin_min))
    fl = nil
    storage.write(searchp, rows_pack("ddd", { B.x, B.w, B.wy }))
    st.search_tref, st.search_span = B.tref, B.span
    B = nil
    st.stage = "search"; st.P = o.period_min; st.i = 0
    st.s1, st.s2, st.np = 0, 0, 0
    storage.write(cellsp, "")
    collectgarbage("collect")
    if left() < 0.2 * budget then return pause("prepared") end
  end

  local pmin = o.period_min
  local pmax = o.period_max or st.baseline / 2

  -- 3. coarse BLS over the period grid (resumes at any period)
  if st.stage == "search" then
    local c = rows_read(searchp, "ddd")
    local B = { x = c[1], w = c[2], wy = c[3], n = #c[1], tref = st.search_tref, span = st.search_span }
    c = nil
    collectgarbage("collect")
    local count = st.count or M.grid_count(pmin, pmax, o, st.baseline)
    st.count = count
    local ncell = 400
    local lstep = log(pmax / pmin) / ncell
    -- cells: index -> {P, power, duration}; kept as text rows "index P power duration"
    local cells = {}
    for line in (storage.read(cellsp) or ""):gmatch("[^\n]+") do
      local k, P, p, d = line:match("^(%S+) (%S+) (%S+) (%S+)")
      cells[k] = { tonumber(P), tonumber(p), tonumber(d) }
    end
    local P, i = st.P, st.i
    local s1, s2, np = st.s1, st.s2, st.np
    local per = st.per_ms or 0
    local tl, i0 = timer.now_ms(), i
    local margin = 0.05 * budget
    local durations, phase_dt, max_q, min_q, baseline = o.durations, o.phase_dt, o.max_q, o.min_q, st.baseline
    while P <= pmax do
      if left() < margin + 3 * per then break end
      local p, d = M.bls_power(B, P, durations, phase_dt, max_q, min_q)
      s1 = s1 + p; s2 = s2 + p * p; np = np + 1
      local c = tostring(math.min(ncell - 1, floor(log(P / pmin) / lstep)))
      local cv = cells[c]
      if not cv or p > cv[2] then cells[c] = { P, p, d } end
      i = i + 1
      P = M.next_period(P, o, baseline)
      if i - i0 >= 4 then per = math.max(per, (timer.now_ms() - tl) / (i - i0) * 1.0) end
    end
    st.P, st.i, st.s1, st.s2, st.np = P, i, s1, s2, np
    if i > i0 then st.per_ms = (timer.now_ms() - tl) / (i - i0) end
    if P <= pmax then
      local out = {}
      for k, v in pairs(cells) do
        out[#out + 1] = string.format("%s %.17g %.17g %s\n", k, v[1], v[2], v[3] and string.format("%.17g", v[3]) or "-")
      end
      storage.write(cellsp, table.concat(out))
      return pause(string.format("search: %d/%d periods", i, count))
    end
    local mean = s1 / np
    local sd = sqrt(math.max(0, s2 / np - mean * mean))
    st.peaks, st.mean_power, st.sd_power = peaks_of(cells, o.n_peaks), mean, sd
    st.stage = "refine"; st.ri = 1; st.refined = {}
    cells, B = nil, nil
    collectgarbage("collect")
  end

  -- 4. refine the strongest distinct peaks on the full curve (resumes at any period)
  if st.stage == "refine" then
    local B = bls_prep(M.load_curve(curvep))
    collectgarbage("collect")
    local ro = { durations = o.durations, min_q = o.min_q, oversample = o.refine_oversample }
    local per = st.rper_ms or 0
    local margin = 0.05 * budget
    local paused = false
    while st.ri <= #st.peaks do
      local pk = st.peaks[st.ri]
      local hi = pk[1] * (1 + o.refine_frac)
      local P = st.rP or pk[1] * (1 - o.refine_frac)
      local best = st.rbest or { pk[1], -1 }
      local tl, n0 = timer.now_ms(), 0
      while P <= hi do
        if left() < margin + 3 * per then paused = true; break end
        local p, d, ph, dep = M.bls_power(B, P, o.durations, o.refine_phase_dt, o.max_q, o.min_q)
        if p > best[2] then best = { P, p, d, ph, dep } end
        P = M.next_period(P, ro, st.baseline)
        n0 = n0 + 1
        if n0 >= 2 then per = math.max(per, (timer.now_ms() - tl) / n0) end
      end
      if n0 > 0 then st.rper_ms = math.max(st.rper_ms or 0, (timer.now_ms() - tl) / n0) end
      if paused then st.rP, st.rbest = P, best; break end
      st.refined[#st.refined + 1] = { period = best[1], power = best[2], duration = best[3],
        t0 = best[4] and (B.tref + best[4] * best[1] + best[3] / 2) or nil, depth = best[5],
        coarse_period = pk[1], coarse_power = pk[2] }
      st.ri = st.ri + 1
      st.rP, st.rbest = nil, nil
    end
    if st.ri <= #st.peaks then
      return pause(string.format("refine: peak %d of %d", st.ri, #st.peaks))
    end
    local bi = 1
    for k, c in ipairs(st.refined) do if c.power > st.refined[bi].power then bi = k end end
    local b = st.refined[bi]
    local cpk = st.peaks[1][2]
    local res = { done = true, stage = "done", period = b.period, period_str = string.format("%.5f", b.period),
      t0 = b.t0, duration = b.duration, depth = b.depth, power = b.power,
      sde = st.sd_power > 0 and (cpk - st.mean_power) / st.sd_power or nil,
      candidates = st.refined, grid_count = st.count, load = st.load_stats, flatten = st.flat_stats }
    if o.output then storage.write(o.output, res.period_str .. "\n") end
    st.stage = "done"; st.result = res
    save()
    res.runs = st.runs; res.ms = spent()
    return res
  end
end

return M
