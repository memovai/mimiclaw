-- uc-heuristic: day-ahead unit commitment without a MILP solver.
-- Priority-list commitment (units ranked by full-load average cost) with
-- minimum up/down, initial-condition and must-run obligations enforced as
-- repairs; a forward economic dispatch per hour (merit order over the convex
-- piecewise cost segments, inside ramp, startup/shutdown-capability and
-- reserve-deliverability bounds; renewables at their maximum, curtailed only
-- to balance); units are added where an hour is short and removed where an
-- on-block does not pay for itself. Every schedule is checked by an
-- independent validator that recomputes all constraint families and the cost.
-- Input: the decoded pglib-uc style case {time_periods, demand, reserves,
-- thermal_generators = {name = {...}}, renewable_generators = {name = {...}}}.
-- Schedules are stored hour-major: S.a[t][g] is unit g's output above its
-- minimum in hour t (hours before a re-dispatch are shared, not copied).
local M = {}
local TOL = 1e-6
local unpack, concat, spack, sunpack = table.unpack, table.concat, string.pack, string.unpack
local mmin, mmax = math.min, math.max

-- data -------------------------------------------------------------------------------
-- Renewable series are stored packed (8 bytes a value): rr.hs / rr.ls
-- (rr.ls == rr.hs when the unit's minimum equals its maximum); M.series(P, rr)
-- unpacks one unit's maximum and minimum arrays.
function M.series(P, rr)
  local f = P.fT
  local hi = { sunpack(f, rr.hs) }; hi[P.T + 1] = nil
  if rr.ls == rr.hs then return hi, hi end
  local lo = { sunpack(f, rr.ls) }; lo[P.T + 1] = nil
  return hi, lo
end
local function finish_parse(P)
  P.fT = "<" .. string.rep("d", P.T)
  if P.rmin then return P end
  local rmin, rmax = {}, {}
  for t = 1, P.T do rmin[t], rmax[t] = 0, 0 end
  for _, rr in ipairs(P.rn) do
    local hi, lo = M.series(P, rr)
    for t = 1, P.T do rmin[t] = rmin[t] + lo[t]; rmax[t] = rmax[t] + hi[t] end
  end
  P.rmin, P.rmax = rmin, rmax
  return P
end

-- Normalizes the case; units are taken in sorted-name order (the report is
-- matched by name).
function M.parse_case(case)
  local T = case.time_periods
  local P = { T = T, demand = case.demand, reserves = case.reserves, th = {}, rn = {} }
  local function keys(tbl)
    local k = {}; for n in pairs(tbl) do k[#k + 1] = n end; table.sort(k); return k
  end
  for _, key in ipairs(keys(case.thermal_generators)) do
    local g = case.thermal_generators[key]
    local curve = {}
    for _, pt in ipairs(g.piecewise_production) do curve[#curve + 1] = { pt.mw + 0.0, pt.cost + 0.0 } end
    table.sort(curve, function(a, b) return a[1] < b[1] end)
    local segs = {}
    for i = 1, #curve - 1 do
      segs[i] = { w = curve[i + 1][1] - curve[i][1], slope = (curve[i + 1][2] - curve[i][2]) / (curve[i + 1][1] - curve[i][1]) }
    end
    local st = {}
    for _, s in ipairs(g.startup) do st[#st + 1] = { s.lag, s.cost + 0.0 } end
    table.sort(st, function(a, b) return a[1] < b[1] end)
    local pmin, pmax = g.power_output_minimum + 0.0, g.power_output_maximum + 0.0
    P.th[#P.th + 1] = {
      name = g.name or key, pmin = pmin, pmax = pmax, cap = pmax - pmin,
      ru = g.ramp_up_limit + 0.0, rd = g.ramp_down_limit + 0.0,
      su = g.ramp_startup_limit + 0.0, sd = g.ramp_shutdown_limit + 0.0,
      min_up = g.time_up_minimum, min_down = g.time_down_minimum,
      p0 = g.power_output_t0 + 0.0, u0 = math.floor(g.unit_on_t0 + 0.5),
      down0 = g.time_down_t0, up0 = g.time_up_t0, must_run = g.must_run or 0,
      segs = segs, startup = st, c0 = curve[1][2],
      avg = curve[#curve][2] / pmax,
    }
    local th = P.th[#P.th]
    th.h_start = th.cap - math.max(pmax - th.su, 0)
    th.h_stop = math.min(th.cap - math.max(pmax - th.sd, 0), th.rd)   -- 0 above min next hour
    th.a0 = th.u0 * (th.p0 - th.pmin)                                  -- output above min before hour 1
  end
  P.segorder = {}
  for g, th in ipairs(P.th) do
    local base = 0
    for _, sg in ipairs(th.segs) do P.segorder[#P.segorder + 1] = { sg.slope, g, base, sg.w }; base = base + sg.w end
  end
  table.sort(P.segorder, function(x, y) return x[1] < y[1] end)
  -- merit order kept as flat arrays: unit, segment start above minimum, width
  P.so_g, P.so_b, P.so_w = {}, {}, {}
  for k, it in ipairs(P.segorder) do P.so_g[k], P.so_b[k], P.so_w[k] = it[2], it[3], it[4] end
  P.segorder = nil
  for _, key in ipairs(keys(case.renewable_generators)) do
    local r = case.renewable_generators[key]
    -- a unit whose minimum equals its maximum shares one series
    local function packed(arr) return spack("<" .. string.rep("d", #arr), unpack(arr)) end
    local lo, hi = r.power_output_minimum, r.power_output_maximum
    local same = true
    for t = 1, T do if lo[t] ~= hi[t] then same = false; break end end
    local phi = packed(hi)
    P.rn[#P.rn + 1] = { name = r.name or key, hs = phi, ls = same and phi or packed(lo) }
    case.renewable_generators[key] = nil     -- let the decoded arrays go
  end
  return finish_parse(P)
end

-- M.decode(text): JSON text -> Lua value, as json.decode (numbers with an
-- integral value become integers, null is nil, a string with escapes is
-- decoded by json.decode itself), but faster where json.decode is written in
-- Lua: plain strings and arrays of numbers are cut out with one pattern each.
local sfind, ssub, sbyte, sgmatch, tonum = string.find, string.sub, string.byte, string.gmatch, tonumber
local mtype, toint = math.type, math.tointeger
local function jnum(tok)
  local d = tonum(tok)
  if d == nil then error("uc-heuristic: bad number '" .. tok .. "' in JSON") end
  if mtype(d) == "float" then
    local i = toint(d)
    if i and i >= -9007199254740992 and i <= 9007199254740992 then return i end
  end
  return d
end
function M.decode(text)
  local pos = 1
  local val
  local function ws() pos = sfind(text, "[^ \t\r\n]", pos) or #text + 1 end
  local function str()
    local _, q, v = sfind(text, '^"([^"\\]*)"', pos)
    if q then pos = q + 1; return v end
    local j = pos + 1                                  -- escapes: find the closing quote
    while true do
      local e = sfind(text, '["\\]', j)
      if not e then error("uc-heuristic: unterminated string in JSON") end
      if sbyte(text, e) == 92 then j = e + 2
      else
        local lit = ssub(text, pos, e); pos = e + 1
        return json.decode(lit)
      end
    end
  end
  function val()
    ws()
    local c = sbyte(text, pos)
    if c == 123 then                                   -- {
      local t = {}
      pos = pos + 1; ws()
      if sbyte(text, pos) == 125 then pos = pos + 1; return t end
      while true do
        ws()
        if sbyte(text, pos) ~= 34 then error("uc-heuristic: object key expected in JSON at " .. pos) end
        local k = str(); ws()
        if sbyte(text, pos) ~= 58 then error("uc-heuristic: ':' expected in JSON at " .. pos) end
        pos = pos + 1
        t[k] = val(); ws()
        local d = sbyte(text, pos); pos = pos + 1
        if d == 125 then return t end
        if d ~= 44 then error("uc-heuristic: ',' expected in JSON at " .. pos) end
      end
    elseif c == 91 then                                -- [
      local _, q, body = sfind(text, "^%[([%d%s,%.eE+%-]*)%]", pos)
      if q then                                        -- numbers only
        local t, n = {}, 0
        for tok in sgmatch(body, "[^%s,]+") do
          local d = tonum(tok)
          if mtype(d) ~= "integer" then d = jnum(tok) end
          n = n + 1; t[n] = d
        end
        pos = q + 1
        return t
      end
      local t, i = {}, 0
      pos = pos + 1; ws()
      if sbyte(text, pos) == 93 then pos = pos + 1; return t end
      while true do
        i = i + 1; t[i] = val(); ws()
        local d = sbyte(text, pos); pos = pos + 1
        if d == 93 then return t end
        if d ~= 44 then error("uc-heuristic: ',' expected in JSON at " .. pos) end
      end
    elseif c == 34 then return str()
    elseif sfind(text, "^true", pos) then pos = pos + 4; return true
    elseif sfind(text, "^false", pos) then pos = pos + 5; return false
    elseif sfind(text, "^null", pos) then pos = pos + 4; return nil
    else
      local _, q = sfind(text, "^-?%d+%.?%d*[eE]?[-+]?%d*", pos)
      if not q then error("uc-heuristic: unexpected character in JSON at " .. pos) end
      local tok = ssub(text, pos, q); pos = q + 1
      return jnum(tok)
    end
  end
  return val()
end

-- Compact binary form of a parsed case (so a resumed run need not decode the
-- JSON again): M.save_case(P) -> string, M.load_case(string) -> P.
local TH_F = { "pmin", "pmax", "cap", "ru", "rd", "su", "sd", "min_up", "min_down", "p0", "u0", "down0", "up0",
  "must_run", "c0", "avg", "h_start", "h_stop", "a0" }
local TH_INT = { min_up = true, min_down = true, u0 = true, down0 = true, up0 = true, must_run = true }
local function num_out(v) return v + 0.0 end
local function num_in(k, v) if TH_INT[k] then return math.tointeger(v) or v end; return v end
function M.save_case(P)
  local T, out = P.T, {}
  local fT = "<" .. string.rep("d", T)
  M.need_rn(P)
  out[#out + 1] = spack("<i4i4i4i4", T, #P.th, #P.rn, #P.so_g)
  out[#out + 1] = spack(fT, unpack(P.demand, 1, T)) .. spack(fT, unpack(P.reserves, 1, T))
    .. spack(fT, unpack(P.rmin, 1, T)) .. spack(fT, unpack(P.rmax, 1, T))
  local fth = "<" .. string.rep("d", #TH_F)
  for _, th in ipairs(P.th) do
    local v = {}
    for i, k in ipairs(TH_F) do v[i] = num_out(th[k]) end
    out[#out + 1] = spack("<s2", tostring(th.name)) .. spack(fth, unpack(v)) .. spack("<i4i4", #th.segs, #th.startup)
    for _, s in ipairs(th.segs) do out[#out + 1] = spack("<dd", s.w, s.slope) end
    for _, s in ipairs(th.startup) do out[#out + 1] = spack("<dd", s[1], s[2]) end
  end
  for k = 1, #P.so_g do out[#out + 1] = spack("<i4dd", P.so_g[k], P.so_b[k], P.so_w[k]) end
  local head = concat(out)
  out = {}
  for _, rr in ipairs(P.rn) do
    local same = rr.ls == rr.hs
    out[#out + 1] = spack("<s2Bs4", tostring(rr.name), same and 1 or 0, rr.hs)
    if not same then out[#out + 1] = spack("<s4", rr.ls) end
  end
  return head .. concat(out), #head          -- the binary, and the byte offset of the renewables
end
-- load_case(s, rn_src): with rn_src (the path s was read from) the renewable
-- series, needed only for the report, stay on flash until M.need_rn(P).
function M.load_case(s, rn_src)
  local T, G, R, NS, pos = sunpack("<i4i4i4i4", s)
  local fT = "<" .. string.rep("d", T)
  local function arr(fmt, n)
    local v = { sunpack(fmt, s, pos) }; pos = v[n + 1]; v[n + 1] = nil; return v
  end
  local P = { T = T, th = {}, so_g = {}, so_b = {}, so_w = {} }
  P.demand = arr(fT, T); P.reserves = arr(fT, T); P.rmin = arr(fT, T); P.rmax = arr(fT, T)
  local fth = "<" .. string.rep("d", #TH_F)
  for g = 1, G do
    local name; name, pos = sunpack("<s2", s, pos)
    local v = arr(fth, #TH_F)
    local th = { name = name }
    for i, k in ipairs(TH_F) do th[k] = num_in(k, v[i]) end
    local ns, nt; ns, nt, pos = sunpack("<i4i4", s, pos)
    th.segs, th.startup = {}, {}
    for i = 1, ns do local w, sl; w, sl, pos = sunpack("<dd", s, pos); th.segs[i] = { w = w, slope = sl } end
    for i = 1, nt do local l, c; l, c, pos = sunpack("<dd", s, pos); th.startup[i] = { math.tointeger(l) or l, c } end
    P.th[g] = th
  end
  for k = 1, NS do P.so_g[k], P.so_b[k], P.so_w[k], pos = sunpack("<i4dd", s, pos) end
  P.nrn = R
  if rn_src then P.rn_src, P.rn_off = rn_src, pos - 1
  else P.rn = M.load_rn(s, pos, R) end
  return finish_parse(P)
end
function M.load_rn(s, pos, R)
  local rn = {}
  for i = 1, R do
    local name, same, hi; name, same, hi, pos = sunpack("<s2Bs4", s, pos)
    local lo = hi
    if same == 0 then lo, pos = sunpack("<s4", s, pos) end
    rn[i] = { name = name, hs = hi, ls = lo }
  end
  return rn
end
-- Renewable series of a case loaded with rn_src (a windowed read of the file).
function M.need_rn(P)
  if not P.rn then P.rn = M.load_rn(storage.read(P.rn_src, P.rn_off, 256 * 1024), 1, P.nrn) end
  return P.rn
end

-- commitment repairs ------------------------------------------------------------------
-- Hours forced on / off by initial conditions and must-run.
local function forced(g, T)
  local on_until, off_until = 0, 0
  if g.u0 == 1 and g.up0 < g.min_up then on_until = math.min(T, g.min_up - g.up0) end
  if g.u0 == 0 and g.down0 < g.min_down then off_until = math.min(T, g.min_down - g.down0) end
  return on_until, off_until
end

-- Make u (1..T of 0/1) respect forced hours, min up after each start and min
-- down after each stop; violations are repaired by staying on (extending an
-- on-block forward, or filling a short off-gap), never by forcing off.
local function repair(g, u, T)
  local on_until, off_until = forced(g, T)
  for t = 1, T do
    if g.must_run == 1 or t <= on_until then u[t] = 1 end
    if t <= off_until then u[t] = 0 end
  end
  local changed = true
  while changed do
    changed = false
    local prev = g.u0
    local t = 1
    while t <= T do
      if u[t] == 1 and prev == 0 then
        for k = t, math.min(T, t + g.min_up - 1) do if u[k] == 0 then u[k] = 1; changed = true end end
      elseif u[t] == 0 and prev == 1 then
        -- a stop at t: the unit must stay off through t + min_down - 1
        local last = math.min(T, t + g.min_down - 1)
        local back = nil
        for k = t, last do if u[k] == 1 then back = k; break end end
        if back then for k = t, back - 1 do u[k] = 1 end; changed = true end
      end
      prev = u[t]; t = t + 1
    end
  end
  return u
end

-- dispatch ----------------------------------------------------------------------------
-- One forward pass of the hourly dispatch of commitment U (U[g][t]) with
-- optional per-unit floors F[g][t] / ceilings C[g][t] on the above-minimum
-- output. Returns the schedule, or nil, hour, kind, detail, partial output:
--   "short" (online capability below load + reserve; detail = deficit MW),
--   "floor" (unit detail cannot reach its floor from the previous hour),
--   "ceil"  (unit detail cannot come down to its ceiling / shut-down level),
--   "over"  (minimum thermal output exceeds load minus minimum renewables).
-- Hours before t0 are taken (shared, not copied) from `base`; on failure the
-- partial output a, renewable totals and reserves come back too, so that a
-- repaired pass can restart at the first hour its repair touched.
-- With `cmp` (the schedule U differs from only before hour cmin, dispatched
-- under the same floors / ceilings from cmin on), the pass stops at the first
-- hour t >= cmin whose outputs equal cmp's: every later hour then has the same
-- inputs as in cmp, so its outputs are cmp's too (S.conv = t).
local function pass(P, U, F, C, t0, base, keep_r, cmp, cmin)
  local T, G, ths = P.T, #P.th, P.th
  local a, r, rtot_t = {}, keep_r and {} or nil, {}  -- a[t][g] above minimum, r[t][g] reserve
  t0 = t0 or 1
  if base and t0 > 1 then
    local ba, bt, br = base.a, base.rtot, base.r
    for t = 1, t0 - 1 do a[t] = ba[t]; rtot_t[t] = bt[t] end
    if r and br then for t = 1, t0 - 1 do r[t] = br[t] end end
  end
  local lo, hi, lz = {}, {}, {}
  local so_g, so_b, so_w, nord = P.so_g, P.so_b, P.so_w, #P.so_g
  local demand, reserves, rminA, rmaxA = P.demand, P.reserves, P.rmin, P.rmax
  for t = t0, T do
    local ap = (t > 1) and a[t - 1] or nil
    local pminsum, lo_sum, hi_sum = 0, 0, 0
    for g = 1, G do
      local th = ths[g]
      local prev = ap and ap[g] or th.a0
      local Ug = U[g]
      if Ug[t] == 1 then
        local prev_u = (t == 1) and th.u0 or Ug[t - 1]
        local h = th.cap
        if prev_u == 0 then h = th.h_start end
        if t < T and Ug[t + 1] == 0 and th.h_stop < h then h = th.h_stop end
        local Cg = C[g]
        if Cg and Cg[t] and Cg[t] < h then h = Cg[t] end
        if h < 0 then h = 0 end
        local l = prev - th.rd
        if l < 0 then l = 0 end
        if l > h + TOL then return nil, t, "ceil", g, a, nil, rtot_t, r end
        if l > h then l = h end
        if prev + th.ru < h then h = prev + th.ru end
        local Fg = F[g]
        if Fg and Fg[t] and Fg[t] > l then
          if Fg[t] > h + TOL then return nil, t, "floor", g, a, h, rtot_t, r end
          l = Fg[t] < h and Fg[t] or h
        end
        lo[g], hi[g], lz[g] = l, h, l
        pminsum = pminsum + th.pmin; lo_sum = lo_sum + l; hi_sum = hi_sum + h
      else
        if prev > th.rd + TOL then return nil, t, "ceil", g, a, nil, rtot_t, r end   -- cannot ramp down to offline
        lo[g], lz[g] = false, 0.0
      end
    end
    local rmin, rmax = rminA[t], rmaxA[t]
    local D, R = demand[t], reserves[t]
    -- renewables as high as the thermal minimums allow
    local rtot = D - pminsum - lo_sum
    if rtot > rmax then rtot = rmax end
    if rtot < rmin - TOL then return nil, t, "over", rmin - rtot, a, nil, rtot_t, r end
    local need = D - pminsum - rtot            -- above-min thermal energy
    local deficit = math.max(need - hi_sum, need + R - hi_sum)
    if deficit > TOL then return nil, t, "short", deficit, a, nil, rtot_t, r end
    -- merit order over all units' cost segments (pre-sorted by slope)
    local row = { unpack(lz, 1, G) }
    a[t] = row
    local rem = need - lo_sum
    if rem > TOL then
      for k = 1, nord do
        local g = so_g[k]
        local l = lo[g]
        if l then
          local s0 = so_b[k]
          local s1 = s0 + so_w[k]
          if s0 < l then s0 = l end
          local hg = hi[g]
          if s1 > hg then s1 = hg end
          if s1 > s0 then
            local take = s1 - s0
            if take > rem then take = rem end
            row[g] = row[g] + take; rem = rem - take
            if rem <= 0 then break end
          end
        end
      end
    end
    if keep_r then local rr = {}; for g = 1, G do rr[g] = lo[g] and (hi[g] - row[g]) or 0.0 end; r[t] = rr end
    rtot_t[t] = rtot
    if cmin and t >= cmin and t < T then
      local ca = cmp.a[t]
      local same = true
      for g = 1, G do if row[g] ~= ca[g] then same = false; break end end
      if same then
        local cat, crt = cmp.a, cmp.rtot
        for h = t + 1, T do a[h] = cat[h]; rtot_t[h] = crt[h] end
        return { a = a, r = r, rtot = rtot_t, U = U, conv = t }
      end
    end
  end
  return { a = a, r = r, rtot = rtot_t, U = U }
end

-- Production cost of hour t of a schedule (piecewise, at actual output).
local function hour_cost(P, U, row, t)
  local c = 0
  local ths = P.th
  for g = 1, #ths do
    if U[g][t] == 1 then
      local th = ths[g]
      local x, cc, b = row[g], th.c0, 0
      local segs = th.segs
      -- as M.cost: take = min(max(x - b, 0), w) per segment; once x <= b every
      -- later take is 0 and adds nothing, so the loop stops there
      for k = 1, #segs do
        local d = x - b
        if d <= 0 then break end
        local s = segs[k]
        local w = s.w
        if w < d then d = w end
        cc = cc + d * s.slope; b = b + w
      end
      c = c + cc
    end
  end
  return c
end

-- Startup cost of one unit's row (tier chosen by the hours offline).
local function startup_cost(th, row, T)
  local total = 0
  local off = (th.u0 == 0) and th.down0 or 0
  local prev = th.u0
  local st = th.startup
  for t = 1, T do
    local u = row[t]
    if u == 1 then
      if prev == 0 then
        local c = st[1][2]
        for k = 1, #st do local s = st[k]; if s[1] <= off then c = s[2] else break end end
        total = total + c
      end
      off = 0
    else off = off + 1 end
    prev = u
  end
  return total
end

-- Per-hour production costs S.pc (hours before `from` taken from base) and
-- per-unit startup costs S.sc (only unit `skip` recomputed when base has them).
local function add_costs(P, S, from, base, skip)
  local pc, sc, T = {}, {}, P.T
  if base and base.pc and from > 1 then for t = 1, from - 1 do pc[t] = base.pc[t] end else from = 1 end
  local to = (base and base.pc and S.conv) or T
  for t = from, to do pc[t] = hour_cost(P, S.U, S.a[t], t) end
  for t = to + 1, T do pc[t] = base.pc[t] end
  if base and base.sc and skip then
    for g = 1, #P.th do sc[g] = base.sc[g] end
    sc[skip] = startup_cost(P.th[skip], S.U[skip], T)
  else
    for g = 1, #P.th do sc[g] = startup_cost(P.th[g], S.U[g], T) end
  end
  S.pc, S.sc = pc, sc
  return S
end
local function total_cost(S)
  local c = 0
  for t = 1, #S.pc do c = c + S.pc[t] end
  for g = 1, #S.sc do c = c + S.sc[g] end
  return c
end

-- Renewable outputs of a schedule: each unit at its maximum, curtailed in
-- listed order down to its minimum to match the dispatched total. Calls
-- fn(i, series, max, min) unit by unit, so all series need not be held at once;
-- with `from`, only for units from..n (the curtailment of the units before
-- is still taken off first); fn may return true to stop there.
function M.each_renewable(P, S, fn, from)
  local cut = {}
  from = from or 1
  for t = 1, P.T do cut[t] = P.rmax[t] - S.rtot[t] end
  for i, rr in ipairs(M.need_rn(P)) do
    local x = {}
    local his, los = M.series(P, rr)
    for t = 1, P.T do
      local hi, lo = his[t], los[t]
      local m, c = cut[t], hi - lo          -- c = min(hi - lo, max(cut, 0)), as math.min / math.max
      if 0 > m then m = 0 end
      if m < c then c = m end
      x[t] = hi - c; cut[t] = cut[t] - c
    end
    if i >= from and fn(i, x, his, los) then return end
  end
end

-- Dispatch with ramp look-ahead: run the forward pass; when an hour is short
-- because online units are held back by their ramp-up limit, raise those
-- units' floors in the previous hour (cheapest first); when a unit cannot
-- reach a floor or come down to a ceiling, move the floor / ceiling one hour
-- earlier. With `base` (a schedule of a commitment that differs from U only
-- in unit `skip`, from hour t0 on) the pass starts at t0 from base's outputs
-- and base's floors / ceilings (except skip's). Returns the schedule (with
-- its hourly and startup costs), or nil, hour, kind of the unresolved failure.
local function copy_bounds(B, skip)
  local out = {}
  if B then for g, row in pairs(B) do if g ~= skip then local r = {}; for t, v in pairs(row) do r[t] = v end; out[g] = r end end end
  return out
end

-- t1 (with base and skip): the last hour in which U[skip] differs from base's
-- row; the pass may then stop where the schedule rejoins base (see pass).
function M.dispatch(P, U, max_fix, t0, base, skip, keep_r, t1)
  -- warm start: the floors / ceilings the base schedule needed, except for unit `skip`
  local F, C, X = copy_bounds(base and base.F, skip), copy_bounds(base and base.C, skip), {}
  local G = #P.th
  local from = base and t0 or 1
  local cmin, cmp
  if t1 and base and base.a and skip and not keep_r then
    cmin, cmp = t1 + 1, base
    for _, B in ipairs({ base.F, base.C }) do
      local row = B and B[skip]
      if row then for h in pairs(row) do if h > cmin then cmin = h end end end
    end
  end
  -- a repair changes floors / ceilings at hour t - 1 (or t) only, and a pass is
  -- a forward recursion, so the next pass restarts there from this pass's
  -- output instead of at `from` (same result, fewer hours re-dispatched)
  local pre, rs = base, from
  for _ = 1, max_fix or 200 do
    local S, t, kind, det, a, hcap, rt, rr = pass(P, U, F, C, rs, pre, keep_r, cmp, cmin)
    if S then S.F, S.C = F, C; return add_costs(P, S, from, base, skip) end
    if t == 1 or kind == "over" then return nil, t, kind end
    pre, rs = { a = a, rtot = rt, r = rr }, t - 1
    local fixed_at = t - 1
    if kind == "floor" then
      local g, th = det, P.th[det]
      F[g] = F[g] or {}
      local want = F[g][t] - th.ru
      local prev_u = U[g][t - 1]
      local startup_prev = prev_u == 1 and ((t == 2 and th.u0 or U[g][t - 2]) == 0)
      if prev_u ~= 1 or startup_prev or (F[g][t - 1] or 0) >= want - TOL then
        -- cannot be moved earlier: hold the unit at what it can reach, and
        -- stop asking it for more at this hour
        F[g][t] = hcap
        X[t] = X[t] or {}; X[t][g] = true
        rs, fixed_at = t, t
      else
        F[g][t - 1] = want
        if t - 1 < from then from = t - 1 end
      end
    elseif kind == "ceil" then
      local g, th = det, P.th[det]
      if U[g][t - 1] ~= 1 then return nil, t, kind end
      local lim = U[g][t] == 1 and (math.min(th.cap, C[g] and C[g][t] or th.cap,
        (t < P.T and U[g][t + 1] == 0) and math.min(th.cap - math.max(th.pmax - th.sd, 0), th.rd) or th.cap)) or 0
      C[g] = C[g] or {}
      local want = math.max(lim, 0) + th.rd
      if U[g][t] == 0 then want = th.rd end
      if C[g][t - 1] and C[g][t - 1] <= want + TOL then return nil, t, kind end
      C[g][t - 1] = want
      if t - 1 < from then from = t - 1 end
    else -- short
      local deficit = det
      local cands = {}
      local ap = a[t - 1]
      for g = 1, G do
        local th = P.th[g]
        if U[g][t] == 1 and U[g][t - 1] == 1 and not (X[t - 1] and X[t - 1][g]) then
          local prev = ap[g]
          local cap_t = th.cap
          if t < P.T and U[g][t + 1] == 0 then cap_t = math.min(cap_t, th.cap - math.max(th.pmax - th.sd, 0), th.rd) end
          if C[g] and C[g][t] then cap_t = math.min(cap_t, C[g][t]) end
          local room = math.min(cap_t - (prev + th.ru), th.cap - prev)
          if room > TOL then cands[#cands + 1] = { th.segs[#th.segs].slope, g, room, prev } end
        end
      end
      if #cands == 0 then return nil, t, kind end
      table.sort(cands, function(p, q) return p[1] < q[1] end)
      for _, c in ipairs(cands) do
        if deficit <= TOL then break end
        local inc = math.min(c[3], deficit)
        F[c[2]] = F[c[2]] or {}
        F[c[2]][t - 1] = math.max(F[c[2]][t - 1] or 0, c[4] + inc)
        deficit = deficit - inc
        if t - 1 < from then from = t - 1 end
      end
      -- not enough ramp room: the floors still apply, the next pass decides
    end
    if cmin and fixed_at > cmin then cmin = fixed_at end   -- a new floor / ceiling at that hour
  end
  return nil, 0, "iterations"
end

-- Total cost of a schedule, exactly as the benchmark's accounting: piecewise
-- production cost at actual output while online plus the startup tier
-- selected by the offline duration before each start.
function M.cost(P, S)
  local total = 0
  for g, th in ipairs(P.th) do
    local off = (th.u0 == 0) and th.down0 or 0
    local prev = th.u0
    for t = 1, P.T do
      local u = S.U[g][t]
      if u == 1 and prev == 0 then
        local c = th.startup[1][2]
        for _, s in ipairs(th.startup) do if s[1] <= off then c = s[2] else break end end
        total = total + c
      end
      if u == 1 then
        local x, c, base = S.a[t][g], th.c0, 0
        for _, s in ipairs(th.segs) do
          local take = math.min(math.max(x - base, 0), s.w)
          c = c + take * s.slope; base = base + s.w
        end
        total = total + c
        off = 0
      else off = off + 1 end
      prev = u
    end
  end
  return total
end

-- Initial priority-list commitment: for each hour add units in order of
-- full-load average cost until online capability covers net load + reserve
-- with `margin` (fraction of load).
local function priority_order(P)
  local order = {}
  for g = 1, #P.th do order[g] = g end
  table.sort(order, function(x, y) return P.th[x].avg < P.th[y].avg end)
  return order
end
local function priority_commit(P, margin, seed)
  local T, G = P.T, #P.th
  local order = priority_order(P)
  local U = {}
  for g = 1, G do
    local init = 0
    if seed == "all_on" or (seed == "keep_on" and P.th[g].u0 == 1) then init = 1 end
    U[g] = {}; for t = 1, T do U[g][t] = init end; repair(P.th[g], U[g], T)
  end
  for t = 1, T do
    local rmax = P.rmax[t]
    local target = P.demand[t] - rmax + P.reserves[t] + margin * P.demand[t]
    local capsum = 0
    for g = 1, G do if U[g][t] == 1 then capsum = capsum + P.th[g].pmax end end
    for _, g in ipairs(order) do
      if capsum >= target then break end
      local _, off_until = forced(P.th[g], T)
      if U[g][t] == 0 and t > off_until then U[g][t] = 1; capsum = capsum + P.th[g].pmax end
    end
  end
  for g = 1, G do repair(P.th[g], U[g], T) end
  return U, order
end

-- Commit + repair until the dispatch is feasible. Returns sched, U; or nil
-- (no feasible commitment); or false, U, iter when stop() interrupted it (U
-- is then the commitment to continue from, after `iter` repairs).
local function make_feasible(P, U, order, max_iter, stop, iter0)
  local T = P.T
  for it = iter0 or 1, max_iter or 400 do
    if stop and it > (iter0 or 1) and stop() then return false, U, it end
    local S, t, kind = M.dispatch(P, U)
    if S then return S, U end
    if kind == "short" or kind == "ramp" then
      -- add the cheapest unit that is off at t (or t-1, to be warm at t)
      local done = false
      for _, g in ipairs(order) do
        local _, off_until = forced(P.th[g], T)
        if U[g][t] == 0 and t > off_until then
          U[g][t] = 1
          if t > 1 and U[g][t - 1] == 0 and t - 1 > off_until and P.th[g].su < P.th[g].pmax then U[g][t - 1] = 1 end
          repair(P.th[g], U[g], T); done = true; break
        elseif kind == "ramp" and U[g][t] == 1 and t < T and U[g][t + 1] == 0 then
          -- a unit could not ramp down to shut: keep it on one more hour
          U[g][t + 1] = 1; repair(P.th[g], U[g], T); done = true; break
        end
      end
      if not done then return nil end
    else
      -- over-generation: drop the most expensive removable unit at t
      local done = false
      for k = #order, 1, -1 do
        local g = order[k]
        local on_until = forced(P.th[g], T)
        if U[g][t] == 1 and P.th[g].must_run == 0 and t > on_until then
          U[g][t] = 0; repair(P.th[g], U[g], T)
          if U[g][t] == 0 then done = true; break end
        end
      end
      if not done then return nil end
    end
  end
  return nil
end

-- Candidate rows for one unit: each on-block removed, each off-gap filled
-- (saving a startup), and each block shortened or lengthened by 4 or 1 hours
-- at either end; every candidate is repaired to satisfy min up/down.
local function moves(th, row, T)
  local out, seen = {}, { [table.concat(row)] = true }
  local function add(r)
    repair(th, r, T)
    local k = table.concat(r)
    if not seen[k] then seen[k] = true; out[#out + 1] = r end
  end
  local function copy() local r = {}; for t = 1, T do r[t] = row[t] end; return r end
  local t = 1
  while t <= T do
    local v = row[t]
    local e = t
    while e < T and row[e + 1] == v do e = e + 1 end
    local x = 1 - v
    local r = copy(); for q = t, e do r[q] = x end; add(r)
    for _, k in ipairs({ 4, 1 }) do
      if e - t + 1 > k then
        r = copy(); for q = t, t + k - 1 do r[q] = x end; add(r)
        r = copy(); for q = e - k + 1, e do r[q] = x end; add(r)
      end
    end
    t = e + 1
  end
  return out
end

-- Local search over commitment rows: visit units (committed ones first, most
-- expensive first), try each move and keep the first that stays feasible
-- and lowers the cost, and repeat the unit while it improves. Stops after a
-- whole round of units without improvement (done), after opts.budget
-- dispatch evaluations, or when opts.stop() returns true. The position
-- (seq, cursor, idle, mi = next move of the current unit, gained) is
-- returned so a later call continues exactly where this one stopped.
local function unit_sequence(P, U, order)
  local seq = {}
  for pass_on = 1, 0, -1 do
    for k = #order, 1, -1 do
      local g, any = order[k], 0
      for t = 1, P.T do if U[g][t] == 1 then any = 1; break end end
      if any == pass_on then seq[#seq + 1] = g end
    end
  end
  return seq
end

local function improve(P, S, U, order, opts)
  local T = P.T
  local best = total_cost(S)
  local evals, budget = 0, opts.budget or math.huge
  local seq = opts.seq or unit_sequence(P, U, order)
  local cursor, idle = opts.cursor or 1, opts.idle or 0
  local mi, gained = opts.mi or 1, opts.gained or false
  local stop = opts.stop or function() return false end
  local on_better = opts.on_better
  local stopped = false
  while idle < #seq do
    if evals >= budget or stop() then stopped = true; break end
    local g = seq[cursor]
    local th = P.th[g]
    if th.must_run == 0 then
      local again = true
      while again do
        again = false
        local mv = moves(th, U[g], T)
        local k = mi
        while k <= #mv do
          if evals >= budget or stop() then stopped = true; break end
          local r = mv[k]
          local old = U[g]
          local t0 = 1
          while t0 <= T and old[t0] == r[t0] do t0 = t0 + 1 end
          local t1 = T
          while t1 > t0 and old[t1] == r[t1] do t1 = t1 - 1 end
          U[g] = r
          evals = evals + 1
          if opts.on_eval then opts.on_eval(evals) end
          local S2 = M.dispatch(P, U, nil, math.max(1, t0 - 1), S, g, nil, t1)
          local c2 = S2 and total_cost(S2)
          if c2 and c2 < best - 1e-6 then
            best, S, again, gained = c2, S2, true, true
            if on_better then on_better(evals, best) end
            break
          end
          U[g] = old
          k = k + 1
        end
        if stopped then mi = k; break end
        mi = 1
      end
      if stopped then break end
    end
    if gained then idle = 0 else idle = idle + 1 end
    gained, mi = false, 1
    cursor = cursor % #seq + 1
  end
  return S, U, best, { evals = evals, seq = seq, cursor = cursor, idle = idle, mi = mi, gained = gained,
    done = idle >= #seq }
end

-- Independent check of a schedule; returns a table of check -> "pass"/"fail"
-- plus the max demand-balance violation and reserve shortfall.
function M.validate(P, S)
  local T, TOLM = P.T, 1e-3
  local ok = { demand_balance = true, spinning_reserve = true, reserve_deliverability = true,
    generator_limits = true, must_run = true, ramping = true, minimum_up_down = true,
    startup_shutdown_logic = true, initial_conditions = true, renewable_limits = true, cost_consistency = true }
  local maxbal, maxshort = 0, 0
  local ths, SU, G = P.th, S.U, #P.th
  local su_cut, sd_cut = {}, {}                -- per unit: max(pmax - su, 0), max(pmax - sd, 0)
  for g = 1, G do local th = ths[g]; su_cut[g] = mmax(th.pmax - th.su, 0); sd_cut[g] = mmax(th.pmax - th.sd, 0) end
  for t = 1, T do
    local gen, res = 0, 0
    local at, rt, ap = S.a[t], S.r[t], (t > 1) and S.a[t - 1] or nil
    for g = 1, G do
      local th, Ug = ths[g], SU[g]
      local u = Ug[t]
      local ag, rg = at[g], rt[g]
      gen = gen + (u == 1 and th.pmin + ag or 0); res = res + rg
      if u == 0 and (ag > TOLM or rg > TOLM) then ok.generator_limits = false end
      if ag < -TOLM or ag > th.cap + TOLM or rg < -TOLM then ok.generator_limits = false end
      if th.must_run == 1 and u == 0 then ok.must_run = false end
      local prev_u = (t == 1) and th.u0 or Ug[t - 1]
      local v = (u == 1 and prev_u == 0) and 1 or 0
      local w_next = (t < T and u == 1 and Ug[t + 1] == 0) and 1 or 0
      local lhs = ag + rg
      local capu = th.cap * u
      if lhs > capu - su_cut[g] * v + TOLM then ok.reserve_deliverability = false end
      if t < T and lhs > capu - sd_cut[g] * w_next + TOLM then ok.reserve_deliverability = false end
      local prev = (t == 1) and th.u0 * (th.p0 - th.pmin) or ap[g]
      if lhs - prev > th.ru + TOLM or prev - ag > th.rd + TOLM then ok.ramping = false end
    end
    gen = gen + S.rtot[t]
    maxbal = math.max(maxbal, math.abs(gen - P.demand[t]))
    maxshort = math.max(maxshort, P.reserves[t] - res)
  end
  M.each_renewable(P, S, function(i, x, hi, lo)
    for t = 1, T do if x[t] < lo[t] - TOLM or x[t] > hi[t] + TOLM then ok.renewable_limits = false end end
  end)
  if maxbal > 1e-2 then ok.demand_balance = false end
  if maxshort > 1e-2 then ok.spinning_reserve = false end
  for g, th in ipairs(P.th) do
    local on_until, off_until = forced(th, T)
    for t = 1, on_until do if S.U[g][t] ~= 1 then ok.initial_conditions = false end end
    for t = 1, off_until do if S.U[g][t] ~= 0 then ok.initial_conditions = false end end
    local prev = th.u0
    for t = 1, T do
      local u = S.U[g][t]
      if u ~= 0 and u ~= 1 then ok.startup_shutdown_logic = false end
      if u == 1 and prev == 0 then for k = t, math.min(T, t + th.min_up - 1) do if S.U[g][k] ~= 1 then ok.minimum_up_down = false end end end
      if u == 0 and prev == 1 then for k = t, math.min(T, t + th.min_down - 1) do if S.U[g][k] ~= 0 then ok.minimum_up_down = false end end end
      prev = u
    end
  end
  local out = {}
  for k, v in pairs(ok) do out[k] = v and "pass" or "fail" end
  return out, math.max(maxbal, 0), math.max(maxshort, 0)
end

-- Canonical schedule of a commitment: a from-scratch dispatch warm-started
-- with the given floors / ceilings (falling back to none), with reserves.
local function canonical(P, U, F, C)
  local S = M.dispatch(P, U, nil, 1, { F = F, C = C }, nil, true)
  if not S and (F or C) then S = M.dispatch(P, U, nil, nil, nil, nil, true) end
  return S
end

-- Whole pipeline in one call. opts: margin (0.0: capability margin as a
-- load fraction for the first commitment), budget (dispatch evaluations of
-- the local search; default unlimited), stop (function -> true to stop).
-- Returns the schedule and info {cost_initial, cost, evals, done, ...}.
function M.solve(P, opts)
  opts = opts or {}
  local U, order = priority_commit(P, opts.margin or 0.0, opts.seed)
  local S
  S, U = make_feasible(P, U, order, opts.max_iter)
  assert(S, "uc-heuristic: could not reach a feasible commitment")
  local cost0 = M.cost(P, S)
  local st
  S, U, _, st = improve(P, S, U, order, opts)
  S = canonical(P, U, S.F, S.C) or S
  st.cost_initial, st.cost = cost0, M.cost(P, S)
  return S, st
end

-- checkpoint -------------------------------------------------------------------------
-- A small JSON header (phase, position, counters; rewritten every run) and a
-- binary body with the search state: commitment rows, the current schedule
-- (outputs, renewable totals, hourly and startup costs, reserves once the
-- report's dispatch is made) and its floors / ceilings, all as raw doubles,
-- so a resumed run continues from exactly the schedule the last one had.
-- The body is rewritten only when it changed, into the other of two slots,
-- before the header that names it: a run cut short between the two writes
-- leaves the last complete checkpoint in place.
local function bounds_list(B)
  local out, n = {}, 0
  for g, row in pairs(B or {}) do for t, v in pairs(row) do n = n + 1; out[n] = spack("<i4i4d", g, t, v) end end
  return spack("<i4", n) .. concat(out)
end
local function body_path(path, slot) return (path:gsub("%.json$", "")) .. "_body" .. slot .. ".bin" end
local function save_state(path, hdr, P, U, S, dirty)
  local T, G = P.T, #P.th
  if dirty or hdr.body == nil then
    local parts = {}
    if U then
      local rows = {}
      for g = 1, G do rows[g] = concat(U[g]) end
      parts[#parts + 1] = spack("<s4", concat(rows))
    else parts[#parts + 1] = spack("<s4", "") end
    if S then
      local fG, fT = "<" .. string.rep("d", G), "<" .. string.rep("d", T)
      local blk = {}
      for t = 1, T do blk[t] = spack(fG, unpack(S.a[t], 1, G)) end
      parts[#parts + 1] = spack("<B", S.r and 2 or 1) .. concat(blk) .. spack(fT, unpack(S.rtot, 1, T)) .. spack(fT, unpack(S.pc, 1, T))
        .. spack(fG, unpack(S.sc, 1, G)) .. bounds_list(S.F) .. bounds_list(S.C)
      if S.r then                              -- reserves (a schedule for the report)
        blk = {}
        for t = 1, T do blk[t] = spack(fG, unpack(S.r[t], 1, G)) end
        parts[#parts + 1] = concat(blk)
      end
    else parts[#parts + 1] = spack("<B", 0) end
    local slot = hdr.body == 0 and 1 or 0
    assert(storage.write(body_path(path, slot), concat(parts)))
    hdr.body = slot
  end
  return storage.write(path, json.encode(hdr))
end
-- load_state(path) -> header; load_body(path, hdr, P) -> U, S
local function load_state(path)
  local s = storage.exists(path) and storage.read(path)
  if not s or s == "" then return nil end
  local ok, hdr = pcall(json.decode, s)
  if not ok or type(hdr) ~= "table" then return nil end
  return hdr
end
local function load_body(path, hdr, P)
  local s = hdr.body and storage.read(body_path(path, hdr.body))
  if not s or #s < 4 then return nil end
  local rows, pos = sunpack("<s4", s)
  local T, G = P.T, #P.th
  local U
  if #rows == G * T then
    U = {}
    for g = 1, G do
      local r, o = {}, (g - 1) * T
      for t = 1, T do r[t] = rows:byte(o + t) - 48 end
      U[g] = r
    end
  end
  local has; has, pos = sunpack("<B", s, pos)
  local S
  if has == 1 or has == 2 then
    local function arr(fmt, n) local v = { sunpack(fmt, s, pos) }; pos = v[n + 1]; v[n + 1] = nil; return v end
    local fG, fT = "<" .. string.rep("d", G), "<" .. string.rep("d", T)
    local a = {}
    for t = 1, T do a[t] = arr(fG, G) end
    S = { a = a, U = U }
    S.rtot = arr(fT, T); S.pc = arr(fT, T); S.sc = arr(fG, G)
    for _, key in ipairs({ "F", "C" }) do
      local n; n, pos = sunpack("<i4", s, pos)
      local B = {}
      for _ = 1, n do
        local g, t, v; g, t, v, pos = sunpack("<i4i4d", s, pos)
        B[g] = B[g] or {}; B[g][t] = v
      end
      S[key] = B
    end
    if has == 2 then
      local r = {}
      for t = 1, T do r[t] = arr(fG, G) end
      S.r = r
    end
  end
  return U, S
end

-- Resumable pipeline for the device's 30 s script limit. Each call (a new
-- script run) continues where the last one stopped and budgets itself on the
-- device clock (timer.now_ms()), stopping `budget_ms` after `t_start`; a
-- step is also not started when twice its measured time (plus the time the
-- checkpoint write took in the last run) would take the run past `hard_ms`
-- (22 s), so a run stays well inside the limit even when a step takes twice
-- as long as the last one:
--   parse   decodes the case JSON and stores a compact binary copy
--           (/spiffs/work/uc-heuristic_case.bin);
--   init    priority-list commitment + repairs until the dispatch is
--           feasible (stops between repairs);
--   search  the local search (stops between evaluations), checkpointed in
--           /spiffs/work/uc-heuristic_state*; it ends when it has
--           converged, at `max_evals`, or when the runs left before
--           `max_runs` (8, counting this one) are only enough for the report
--           (its time is estimated from the search's own evaluation time);
--   report  the canonical dispatch of the best commitment (with reserves),
--           checkpointed; then the report JSON, head first (validator,
--           summaries) and the generator lists in parts, stopping between
--           generators; the last part returns done = true.
-- opts: case ("/spiffs/network.json"), report ("/spiffs/report.json"),
-- state, case_bin, t_start (timer.now_ms() at the top of the script),
-- budget_ms (14000), hard_ms (22000), max_runs (8), max_evals, report_evals
-- (the report's time in search evaluations, 50), margin, restart.
-- deadline_ms (host CPU time) is ignored unless use_deadline = true.
-- Returns {done, phase, cost, cost_initial, evals, evals_total, runs, ms}.
-- json.decode is used when it is native code (as on the device); a json.decode
-- written in Lua (a host emulator) is slower than M.decode, which gives the
-- same result.
local NATIVE_JSON = not pcall(string.dump, json.decode)
-- the unit visiting order is kept in the header as text ("12,7,..."): one JSON string
local function seq_of(v)
  if type(v) ~= "string" then return v end
  local out = {}
  for x in v:gmatch("%d+") do out[#out + 1] = math.tointeger(tonumber(x)) end
  return out
end
function M.run(a1, a2, a3, a4)
  local opts
  if type(a1) == "table" and a1.th then           -- legacy M.run(P, state_path, report_path, opts)
    opts = a4 or {}; opts.P = a1; opts.report = opts.report or a3
  else opts = a1 or {} end
  local t_start = opts.t_start or timer.now_ms()
  local budget = opts.budget_ms or 14000
  if opts.use_deadline and opts.deadline_ms then budget = opts.deadline_ms end
  local hard = opts.hard_ms or 22000
  local max_runs = opts.max_runs or 8
  local report_evals = opts.report_evals or 50
  local case_path = opts.case or "/spiffs/network.json"
  local report_path = opts.report or "/spiffs/report.json"
  local state_path = opts.state or "/spiffs/work/uc-heuristic_state.json"
  local case_bin = opts.case_bin or "/spiffs/work/uc-heuristic_case.bin"
  local function elapsed() return timer.now_ms() - t_start end
  -- the live set is a few hundred KB of a 1 MB heap: collect before it doubles
  collectgarbage("incremental", opts.gc_pause or 120, 200)

  local case_size = storage.size(case_path)
  local hdr = (not opts.restart) and load_state(state_path) or nil
  if hdr and hdr.case_size ~= case_size then hdr = nil end
  if hdr and hdr.phase == "done" and storage.exists(report_path) then
    return { done = true, phase = "done", cost = hdr.cost, cost_initial = hdr.cost_initial, evals = 0,
             evals_total = hdr.evals_total, runs = hdr.runs, note = "already complete; report at " .. report_path }
  end
  local resumed = hdr ~= nil
  hdr = hdr or { case_size = case_size, phase = "parse", runs = 0, evals_total = 0 }
  hdr.runs = hdr.runs + 1
  hdr.ms = hdr.ms or {}
  -- a step that cannot stop part way: start it only if twice its time (as
  -- measured when it last ran, else `guess`) still ends before `hard`
  -- the checkpoint write's time in the last run (it follows the budget):
  -- kept out of `hard` too
  local tail_path = (state_path:gsub("%.json$", "")) .. "_save_ms.txt"
  local tail = tonumber(storage.exists(tail_path) and storage.read(tail_path) or "") or 0
  local worked = false                 -- a step has run in this run
  local function fits(step, guess)
    local e = elapsed()
    return e < budget and (not worked or e + 2 * (hdr.ms[step] or guess) + tail < hard)
  end
  local function timed(step, f)
    local t0 = elapsed(); local r1, r2, r3 = f(); hdr.ms[step] = elapsed() - t0; worked = true; return r1, r2, r3
  end
  -- stop() for a loop of steps: at the budget, or when the next step (taken
  -- as long as the longest so far) could not end, twice over, before `hard`
  local function stopper(extra)
    local last, longest = elapsed(), 0
    return function()
      local e = elapsed()
      if e - last > longest then longest = e - last end
      last = e
      return e > budget or e + 2 * longest + tail > hard or (extra and extra(e)) or false
    end
  end

  local P = opts.P
  if hdr.phase == "parse" or not storage.exists(case_bin) then
    if not P then
      local raw = assert(storage.read(case_path), "cannot read " .. case_path)
      local case = (NATIVE_JSON and json.decode or M.decode)(raw); raw = nil
      P = M.parse_case(case); case = nil
      collectgarbage()
    end
    local bin, rn_off = M.save_case(P)
    storage.write(case_bin, bin); bin = nil
    -- the renewable series are needed again only for the report: leave them on flash
    P.nrn, P.rn, P.rn_src, P.rn_off = #P.rn, nil, case_bin, rn_off
    if hdr.phase == "parse" then hdr.phase = "init" end
    worked = true
  elseif not P then
    P = M.load_case(storage.read(case_bin), case_bin)
  end
  -- the search allocates short-lived rows: collect in bigger steps so a cycle
  -- ends before the heap has grown far past the live set
  collectgarbage("incremental", opts.gc_pause or 110, opts.gc_stepmul or 400)
  local U, S
  if resumed then U, S = load_body(state_path, hdr, P) end
  local dirty = false                  -- U / S changed: the checkpoint body is rewritten
  collectgarbage()                     -- drop the file images read above before the search starts
  if hdr.phase == "done" then hdr.phase, hdr.rep = "report", nil end   -- the report went missing: write it again
  local order = priority_order(P)
  local evals = 0
  local ovh = elapsed()                -- this run's fixed cost (library, case and checkpoint loads)

  -- commitment: priority list + repairs until the dispatch is feasible
  if hdr.phase == "init" and elapsed() < budget then
    if not U then U = priority_commit(P, opts.margin or 0.0, opts.seed); hdr.iter = 1 end
    dirty, worked = true, true
    local S0, U0, it = make_feasible(P, U, order, opts.max_iter, stopper(), hdr.iter)
    if S0 == nil then error("uc-heuristic: could not reach a feasible commitment") end
    if S0 then
      S, U = S0, U0
      hdr.cost_initial = M.cost(P, S)
      hdr.phase = "search"
      hdr.seq, hdr.cursor, hdr.idle, hdr.mi, hdr.gained = concat(unit_sequence(P, U, order), ","), 1, 0, 1, false
      hdr.trace = {}
    else U, hdr.iter = U0, it end
  end

  -- local search, checkpointed at the budget
  if hdr.phase == "search" and elapsed() < budget then
    dirty, worked = true, true
    local ts = elapsed()
    local st
    -- the report takes about report_evals evaluations' time; the runs after
    -- this one give (budget - this run's fixed cost) each
    local after = math.max(max_runs - hdr.runs, 0) * math.max(budget - ovh, 0)
    local function report_due(e)
      local n = (hdr.search_evals or 0) + evals
      if n < 5 then return false end
      local per = ((hdr.search_ms or 0) + (e - ts)) / n
      return (budget - e) + after < report_evals * per
    end
    S, U, _, st = improve(P, S, U, order, { stop = stopper(report_due), on_eval = function(n) evals = n end,
      budget = opts.max_evals and math.max(opts.max_evals - hdr.evals_total, 0) or nil,
      seq = seq_of(hdr.seq), cursor = hdr.cursor, idle = hdr.idle, mi = hdr.mi, gained = hdr.gained })
    evals = st.evals
    hdr.search_ms = (hdr.search_ms or 0) + (elapsed() - ts)
    hdr.search_evals = (hdr.search_evals or 0) + st.evals
    hdr.evals_total = hdr.evals_total + st.evals
    hdr.seq, hdr.cursor, hdr.idle, hdr.mi, hdr.gained = concat(st.seq, ","), st.cursor, st.idle, st.mi, st.gained
    hdr.search_cost = total_cost(S)
    hdr.cost = hdr.search_cost
    hdr.trace = hdr.trace or {}
    hdr.trace[#hdr.trace + 1] = { run = hdr.runs, evals_total = hdr.evals_total, cost = hdr.search_cost }
    if st.done or (opts.max_evals and hdr.evals_total >= opts.max_evals) or report_due(elapsed()) then
      hdr.phase = "report"; hdr.converged = st.done
    end
  end

  -- report: the canonical dispatch (with reserves) of the best commitment,
  -- then the report file in parts
  if hdr.phase == "report" then
    local per = (hdr.search_evals or 0) > 0 and hdr.search_ms / hdr.search_evals or 1000
    if not hdr.rep and fits("canonical", 5 * per) then
      timed("canonical", function()
        local R = canonical(P, U, S.F, S.C) or S
        if not R.r then R = assert(M.dispatch(P, U, nil, nil, nil, nil, true), "uc-heuristic: best commitment does not dispatch") end
        S = R; R = nil                             -- the search schedule can go before the report is built
      end)
      dirty = true
      collectgarbage()
      hdr.cost = M.cost(P, S)
      hdr.rep = {}
    end
    if hdr.rep and not hdr.rep.stage and fits("head", 10 * per) then
      timed("head", function() M.report_step(P, S, { cost = hdr.cost }, report_path, hdr.rep, function() return true end) end)
    end
    if hdr.rep and hdr.rep.stage and hdr.rep.stage ~= "done" and elapsed() < budget then
      M.report_step(P, S, { cost = hdr.cost }, report_path, hdr.rep, stopper())
    end
    if hdr.rep and hdr.rep.stage == "done" then hdr.phase = "done" end
  end
  local keep_S = hdr.phase ~= "init" and S or nil
  local t_save = elapsed()
  save_state(state_path, hdr, P, U, keep_S, dirty)
  storage.write(tail_path, tostring(elapsed() - t_save))
  local r = { done = hdr.phase == "done", phase = hdr.phase, cost = hdr.cost, cost_initial = hdr.cost_initial,
           evals = evals, evals_total = hdr.evals_total, runs = hdr.runs, converged = hdr.converged,
           ms = elapsed(), report = hdr.phase == "done" and report_path or nil }
  if not r.done then r.note = "not finished: run the same script again" end
  return r
end

-- One thermal generator's report entry.
local function thermal_entry(P, S, g)
  local th = P.th[g]
  local c, p, r, v, w = {}, {}, {}, {}, {}
  local prev = th.u0
  local Ug, A, Rs, pmin = S.U[g], S.a, S.r, th.pmin
  for t = 1, P.T do
    local u = Ug[t]
    c[t] = u; p[t] = u == 1 and pmin + A[t][g] or 0.0; r[t] = Rs[t][g]
    v[t] = (u == 1 and prev == 0) and 1 or 0; w[t] = (u == 0 and prev == 1) and 1 or 0
    prev = u
  end
  return { name = th.name, commitment = c, production_MW = p, reserve_MW = r, startup = v, shutdown = w }
end

-- Everything in the report except the generator lists: summary, hourly
-- summary and constraint checks (recomputed by M.validate). No MIP gap is
-- known, so reported_mip_gap is the placeholder "__null__".
local function report_head(P, S, info)
  local T = P.T
  local checks, maxbal, maxshort = M.validate(P, S)
  local starts, stops = 0, 0
  local hourly = {}
  for t = 1, T do
    hourly[t] = { hour = t, demand_MW = P.demand[t], thermal_generation_MW = 0.0, renewable_generation_MW = S.rtot[t],
                  reserve_requirement_MW = P.reserves[t], scheduled_spinning_reserve_MW = 0.0 }
  end
  for g, th in ipairs(P.th) do
    local prev = th.u0
    for t = 1, T do
      local u = S.U[g][t]
      if u == 1 and prev == 0 then starts = starts + 1 elseif u == 0 and prev == 1 then stops = stops + 1 end
      prev = u
      local h = hourly[t]
      if u == 1 then h.thermal_generation_MW = h.thermal_generation_MW + th.pmin + S.a[t][g] end
      h.scheduled_spinning_reserve_MW = h.scheduled_spinning_reserve_MW + S.r[t][g]
    end
  end
  return {
    case_name = "unit_commitment_schedule",
    summary = { solver_status = "heuristic_feasible", objective_cost = info.cost, reported_mip_gap = "__null__",
      time_periods = T, num_thermal_generators = #P.th, num_renewable_generators = #M.need_rn(P),
      total_startups = starts, total_shutdowns = stops,
      max_demand_balance_violation_MW = maxbal, max_reserve_shortfall_MW = maxshort },
    hourly_summary = hourly, constraint_check = checks,
  }
end

-- The whole report as one table (for small cases; M.write_report streams).
function M.report(P, S, info)
  local rep = report_head(P, S, info)
  rep.thermal_generators, rep.renewable_generators = {}, {}
  for g = 1, #P.th do rep.thermal_generators[g] = thermal_entry(P, S, g) end
  M.each_renewable(P, S, function(i, x) rep.renewable_generators[i] = { name = P.rn[i].name, production_MW = x } end)
  return rep
end

-- Write the report JSON to `path` (reported_mip_gap null) in a few appends
-- of ~24 KB, so the whole text never sits in memory at once. The
-- generator lists are the bulk: their numeric arrays are joined with
-- table.concat (one C call per array) instead of going through json.encode.
-- M.report_step(P, S, info, path, W, stop) writes it in parts: W = the
-- progress ({} to start; then {stage = "th" | "rn" | "done", g, i, len}),
-- stop() is checked between generators; call again with the same W until
-- W.stage == "done" (the file is the same bytes as one write_report call).
local function read_upto(path, len)
  local parts, off = {}, 0
  while off < len do
    local c = storage.read(path, off, math.min(65536, len - off))
    if not c or c == "" then break end
    parts[#parts + 1] = c; off = off + #c
  end
  return concat(parts)
end
function M.report_step(P, S, info, path, W, stop)
  stop = stop or function() return false end
  if not W.stage then
    local head = json.encode(report_head(P, S, info)):gsub('"reported_mip_gap":"__null__"', '"reported_mip_gap":null')
    head = head:sub(1, -2) .. ',"thermal_generators":['
    assert(storage.write(path, head))
    W.stage, W.g, W.len = "th", 1, #head
    head = nil
  end
  -- a run stopped by the script limit after an append may have left more
  if (storage.size(path) or 0) ~= W.len then assert(storage.write(path, read_upto(path, W.len))) end
  local buf, n, size = {}, 0, 0
  local function flush()
    if n > 0 then
      local txt = concat(buf, "", 1, n)
      assert(storage.append(path, txt)); W.len = W.len + #txt
      buf, n, size = {}, 0, 0
    end
  end
  local function put(txt)                      -- appended ~24 KB at a time
    n = n + 1; buf[n] = txt; size = size + #txt
    if size >= 24576 then flush() end
  end
  if W.stage == "th" then
    while W.g <= #P.th do
      if stop() then flush(); return W end
      local g = W.g
      local e = thermal_entry(P, S, g)
      put((g > 1 and ',{"name":' or '{"name":') .. json.encode(e.name)
        .. ',"commitment":[' .. concat(e.commitment, ",") .. '],"production_MW":[' .. concat(e.production_MW, ",")
        .. '],"reserve_MW":[' .. concat(e.reserve_MW, ",") .. '],"startup":[' .. concat(e.startup, ",")
        .. '],"shutdown":[' .. concat(e.shutdown, ",") .. ']}')
      W.g = g + 1
    end
    put('],"renewable_generators":[')
    flush()
    W.stage, W.i = "rn", 1
  end
  if W.stage == "rn" then
    local stopped = false
    M.each_renewable(P, S, function(i, x)
      if stop() then stopped = true; return true end
      put((i > 1 and ',{"name":' or '{"name":') .. json.encode(P.rn[i].name) .. ',"production_MW":[' .. concat(x, ",") .. ']}')
      W.i = i + 1
    end, W.i)
    if stopped then flush(); return W end
    put("]}")
    flush()
    W.stage = "done"
  end
  return W
end
function M.write_report(P, S, info, path)
  M.report_step(P, S, info, path, {})
  return true
end

-- The report as JSON text, with reported_mip_gap = null.
function M.report_json(P, S, info)
  local txt = json.encode(M.report(P, S, info))
  return (txt:gsub('"reported_mip_gap":"__null__"', '"reported_mip_gap":null'))
end

return M
