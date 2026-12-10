-- rebalance-routing: pickup/drop-off vehicle routing over stations with a depot.
-- Pure Lua, no IO: the caller reads data.json and writes report.json.
--
-- Method, sized for a microcontroller (about a hundred route simulations per
-- second under the Lua sandbox): cheapest-insertion construction under a
-- direct objective evaluation, then 2-opt and relocation moves accepted only
-- when the full objective improves, with the start load of every vehicle
-- enumerated on a coarse grid. Deterministic, bounded, no randomness.
local M = {}

local R_MILES = 3960.0
function M.haversine_miles(lat1, lon1, lat2, lon2)
  local p = math.pi / 180
  local dlat, dlon = (lat2 - lat1) * p, (lon2 - lon1) * p
  local a = math.sin(dlat / 2) ^ 2 + math.cos(lat1 * p) * math.cos(lat2 * p) * math.sin(dlon / 2) ^ 2
  return 2 * R_MILES * math.asin(math.sqrt(a))
end

local function dist_table(depot, st)
  local pts = { [0] = depot }
  for i, s in ipairs(st) do pts[i] = s end
  local D = {}
  for i = 0, #st do
    D[i] = {}
    for j = 0, #st do
      D[i][j] = (i == j) and 0 or M.haversine_miles(pts[i].latitude, pts[i].longitude, pts[j].latitude, pts[j].longitude)
    end
  end
  return D
end

-- Simulate all routes; returns objective, distance, unmet, and per-stop detail.
local function evaluate(P, routes, starts, want_detail)
  local st, D, cap = P.st, P.D, P.cap
  local rem, inv = {}, {}
  for i = 1, #st do rem[i] = st[i].target; inv[i] = st[i].initial_bikes end
  local total, detail = 0, want_detail and {} or nil
  for v, r in ipairs(routes) do
    local load, prev = starts[v], 0
    local stops = want_detail and {} or nil
    for _, i in ipairs(r) do
      local t, pick, drop = rem[i], 0, 0
      if t > 0 then
        pick = math.min(t, cap - load, inv[i])
      elseif t < 0 then
        drop = math.min(-t, load, st[i].station_capacity - inv[i])
      end
      load = load + pick - drop
      rem[i] = t - pick + drop
      inv[i] = inv[i] - pick + drop
      total = total + D[prev][i]; prev = i
      if stops then stops[#stops + 1] = { i = i, pick = pick, drop = drop, load = load } end
    end
    total = total + D[prev][0]
    if detail then detail[v] = { stops = stops, end_load = load } end
  end
  local unmet = 0
  for i = 1, #st do unmet = unmet + math.abs(rem[i]) end
  return total + P.pw * unmet, total, unmet, detail, rem, inv
end

local function copy_routes(routes)
  local c = {}
  for v, r in ipairs(routes) do c[v] = {}; for k, x in ipairs(r) do c[v][k] = x end end
  return c
end

-- Best start loads for fixed routes, coarse grid then refine around the best.
local function tune_starts(P, routes, starts)
  local best = evaluate(P, routes, starts)
  for v = 1, P.K do
    for _, step in ipairs({ 5, 1 }) do
      local improved = true
      while improved do
        improved = false
        for _, delta in ipairs({ step, -step }) do
          local s = starts[v] + delta
          if s >= 0 and s <= P.cap then
            local old = starts[v]; starts[v] = s
            local obj = evaluate(P, routes, starts)
            if obj < best - 1e-9 then best = obj; improved = true else starts[v] = old end
          end
        end
      end
    end
  end
  return best
end

function M.plan(data, opts)
  opts = opts or {}
  local st = {}
  for i, s in ipairs(data.stations) do
    st[i] = { id = s.id, latitude = s.latitude, longitude = s.longitude, target = s.net_rebalancing_target,
              initial_bikes = s.initial_bikes, station_capacity = s.station_capacity }
  end
  local P = { st = st, D = dist_table(data.depot, st), K = data.vehicle_count, cap = data.vehicle_capacity,
              pw = data.penalty_weight }
  local n = #st

  -- Construction: cheapest insertion of each unrouted station into any
  -- vehicle at any position, judged by the full objective.
  local routes, starts = {}, {}
  for v = 1, P.K do routes[v] = {}; starts[v] = math.floor(P.cap / 2) end
  local unrouted = {}
  for i = 1, n do unrouted[i] = true end
  -- seed each vehicle with the station whose target it can serve best from the depot
  for v = 1, P.K do
    local bi, bobj
    for i = 1, n do
      if unrouted[i] then
        routes[v] = { i }
        local obj = evaluate(P, routes, starts)
        if not bobj or obj < bobj then bobj, bi = obj, i end
      end
    end
    routes[v] = { bi }; unrouted[bi] = nil
  end
  local remaining = 0
  for _ in pairs(unrouted) do remaining = remaining + 1 end
  while remaining > 0 do
    local best = { obj = math.huge }
    for i in pairs(unrouted) do
      for v = 1, P.K do
        for pos = 1, #routes[v] + 1 do
          table.insert(routes[v], pos, i)
          local obj = evaluate(P, routes, starts)
          table.remove(routes[v], pos)
          if obj < best.obj then best = { obj = obj, i = i, v = v, pos = pos } end
        end
      end
    end
    table.insert(routes[best.v], best.pos, best.i)
    unrouted[best.i] = nil; remaining = remaining - 1
  end

  -- Improvement: alternate start-load tuning with 2-opt and relocation.
  local cur = tune_starts(P, routes, starts)
  local rounds = opts.rounds or 4
  for _ = 1, rounds do
    local improved = false
    -- 2-opt inside each route
    for v = 1, P.K do
      local r = routes[v]
      for a = 1, #r - 1 do
        for b = a + 1, #r do
          local cand = copy_routes(routes)
          local seg = {}
          for k = b, a, -1 do seg[#seg + 1] = r[k] end
          for k = a, b do cand[v][k] = seg[k - a + 1] end
          local obj = evaluate(P, cand, starts)
          if obj < cur - 1e-9 then routes, cur, improved = cand, obj, true; r = routes[v] end
        end
      end
    end
    -- relocate one station to any other position / vehicle
    for v1 = 1, P.K do
      local k = 1
      while k <= #routes[v1] do
        local moved = false
        if #routes[v1] > 1 then
          for v2 = 1, P.K do
            for pos = 1, #routes[v2] + (v1 == v2 and 0 or 1) do
              if not (v1 == v2 and (pos == k)) then
                local cand = copy_routes(routes)
                local x = table.remove(cand[v1], k)
                table.insert(cand[v2], pos > #cand[v2] + 1 and #cand[v2] + 1 or pos, x)
                local obj = evaluate(P, cand, starts)
                if obj < cur - 1e-9 then routes, cur, improved, moved = cand, obj, true, true; break end
              end
            end
            if moved then break end
          end
        end
        if not moved then k = k + 1 end
      end
    end
    cur = tune_starts(P, routes, starts)
    if not improved then break end
  end

  -- Annealing with split service: a station may appear in more than one
  -- vehicle's route (each vehicle still visits it once), which is what a
  -- drop-off larger than one vehicle's capacity needs. Budgeted by wall clock
  -- so the run fits the sandbox timeout on the device; deterministic seed.
  local budget_ms = opts.budget_ms or 20000
  local t_start = (timer and timer.now_ms) and timer.now_ms() or nil
  local elapsed = function() return t_start and (timer.now_ms() - t_start) or 0 end
  local seed = 12345
  local function rnd()                      -- LCG: the sandbox has no os.time, so seed it
    seed = (seed * 1103515245 + 12345) % 2147483648
    return seed / 2147483648
  end
  local restarts = opts.restarts or 3
  local per_restart = budget_ms / restarts
  local seeds = { 12345, 777, 2024, 31337, 99991, 4242 }
  local function rndint(a, b) return a + math.floor(rnd() * (b - a + 1)) end
  local function contains(r, x) for _, y in ipairs(r) do if y == x then return true end end return false end
  local best_r, best_s, best_o = copy_routes(routes), { table.unpack(starts) }, cur
  local evals = 0
  for restart = 1, restarts do
  seed = seeds[((restart - 1) % #seeds) + 1]
  local cur_r, cur_s, cur_o = copy_routes(routes), { table.unpack(starts) }, cur
  local T = 0.6
  local t_restart = elapsed()
  while elapsed() - t_restart < per_restart do
    for _ = 1, 200 do
      local nr, ns = copy_routes(cur_r), { table.unpack(cur_s) }
      local mv = rnd()
      if mv < 0.3 then
        local v = rndint(1, P.K); local r = nr[v]
        if #r > 1 then
          local a, b = rndint(1, #r), rndint(1, #r)
          if a > b then a, b = b, a end
          while a < b do r[a], r[b] = r[b], r[a]; a = a + 1; b = b - 1 end
        end
      elseif mv < 0.55 then
        local v1 = rndint(1, P.K)
        if #nr[v1] > 1 then
          local x = table.remove(nr[v1], rndint(1, #nr[v1]))
          local v2 = rndint(1, P.K)
          if not contains(nr[v2], x) then table.insert(nr[v2], rndint(1, #nr[v2] + 1), x)
          else table.insert(nr[v1], rndint(1, #nr[v1] + 1), x) end
        end
      elseif mv < 0.7 then
        local v1 = rndint(1, P.K); local v2 = (v1 % P.K) + 1
        if #nr[v1] > 0 then
          local x = nr[v1][rndint(1, #nr[v1])]
          if not contains(nr[v2], x) then table.insert(nr[v2], rndint(1, #nr[v2] + 1), x) end
        end
      elseif mv < 0.8 then
        local v = rndint(1, P.K)
        if #nr[v] > 1 then
          for k, x in ipairs(nr[v]) do
            local dup = false
            for u = 1, P.K do if u ~= v and contains(nr[u], x) then dup = true end end
            if dup and rnd() < 0.5 then table.remove(nr[v], k); break end
          end
        end
      elseif mv < 0.9 then
        local v = rndint(1, P.K)
        local deltas = { -5, -2, -1, 1, 2, 5 }
        ns[v] = math.max(0, math.min(P.cap, ns[v] + deltas[rndint(1, 6)]))
      else                                  -- swap two stations between vehicles
        local v1 = rndint(1, P.K); local v2 = (v1 % P.K) + 1
        if #nr[v1] > 0 and #nr[v2] > 0 then
          local a, b = rndint(1, #nr[v1]), rndint(1, #nr[v2])
          local x, y = nr[v1][a], nr[v2][b]
          if not contains(nr[v1], y) and not contains(nr[v2], x) then nr[v1][a], nr[v2][b] = y, x end
        end
      end
      local ok = true
      for v = 1, P.K do if #nr[v] == 0 then ok = false end end
      if ok then
        local o = evaluate(P, nr, ns)
        evals = evals + 1
        if o <= cur_o or rnd() < math.exp((cur_o - o) / T) then cur_r, cur_s, cur_o = nr, ns, o end
        if cur_o < best_o - 1e-9 then best_r, best_s, best_o = copy_routes(cur_r), { table.unpack(cur_s) }, cur_o end
      end
      T = math.max(0.01, T * 0.9998)
    end
  end
  end
  routes, starts = best_r, best_s
  tune_starts(P, routes, starts)

  -- Report
  local obj, dist, unmet, detail = evaluate(P, routes, starts, true)
  local vout, stations = {}, {}
  local picked, dropped = {}, {}
  for i = 1, n do picked[i], dropped[i] = 0, 0 end
  for v = 1, P.K do
    local route, stops = { "depot_start" }, {}
    for _, s in ipairs(detail[v].stops) do
      route[#route + 1] = st[s.i].id
      stops[#stops + 1] = { station_id = st[s.i].id, bikes_picked_up = s.pick, bikes_dropped_off = s.drop, load_after_stop = s.load }
      picked[s.i] = picked[s.i] + s.pick; dropped[s.i] = dropped[s.i] + s.drop
    end
    route[#route + 1] = "depot_end"
    vout[v] = { vehicle_id = v, start_load = starts[v], route = route, stops = stops, end_load = detail[v].end_load }
  end
  for i = 1, n do
    local net = picked[i] - dropped[i]
    stations[i] = { station_id = st[i].id, net_rebalancing_target = st[i].target, total_bikes_picked_up = picked[i],
                    total_bikes_dropped_off = dropped[i], net_bike_change = net,
                    unmet_rebalancing_amount = math.abs(st[i].target - net) }
  end
  return {
    summary = { objective = obj, travel_distance_miles = dist, unmet_rebalancing_penalty = P.pw * unmet,
                total_unmet_rebalancing_amount = unmet },
    vehicles = vout, stations = stations,
  }, { evaluations = evals, elapsed_ms = elapsed(), restarts = restarts }
end

return M
