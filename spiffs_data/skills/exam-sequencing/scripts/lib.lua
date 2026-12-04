-- exam-sequencing: block-to-slot sequencing under back-to-back, triple-window
-- and four-slot pressure costs with front-loading (large block -> early slot).
-- Simulated annealing over feasible swaps and insertions with incremental
-- (windowed) cost deltas; time-budgeted so it fits the sandbox timeout.
local M = {}

local function now() return timer.now_ms() end

-- The library is loaded at the start of the script that uses it, so this is
-- (close to) the script's start. The sandbox kills a script at its timeout
-- (30 s at most); every search in this script must finish before that.
M._t0 = now()
M.SCRIPT_TIMEOUT_MS = 30000
M.MARGIN_MS = 6000   -- SPIFFS writes after the search take seconds and cannot be interrupted
function M.remaining_ms()
  return M.SCRIPT_TIMEOUT_MS - (now() - M._t0)
end

-- Accept a schedule in either form: the internal position -> block-index
-- list, or the {slot=, block=} list that run() returns.
local function as_seq(D, s)
  if type(s) ~= "table" then return nil end
  if type(s[1]) == "table" then
    local seq = {}
    for _, row in ipairs(s) do
      local p, b = D.idx[tonumber(row.slot)], D.idx[tonumber(row.block)]
      if p and b then seq[p] = b end
    end
    return seq
  end
  return s
end

-- ---------- input ----------
-- Reads instance.json, pair_counts.csv, triplet_counts.csv from `dir`.
function M.load(dir, readf)
  readf = readf or function(p) return storage.read(p) end
  local inst = json.decode(readf(dir .. "/instance.json"))
  local blocks = inst.all_blocks
  local n = #blocks
  local idx = {}                      -- block label -> 1..n
  for i, b in ipairs(blocks) do idx[b] = i end
  -- slot order is the order of all_blocks; window lists are slot labels
  local function posflags(list)
    local f = {}
    for p = 1, n do f[p] = false end
    for _, s in ipairs(list or {}) do if idx[s] then f[idx[s]] = true end end
    return f
  end
  local D = {
    n = n, blocks = blocks, idx = idx,
    eve = posflags(inst.eve_morn_start), other = posflags(inst.other_b2b_start),
    tday = posflags(inst.triple_day_start), t24 = posflags(inst.triple_24_start),
    early = posflags(inst.early_slots),
    large = {},
    alpha = inst.alpha or 10, beta = inst.beta or 10,
    gamma1 = inst.gamma1 or 1, gamma2 = inst.gamma2 or 1, delta = inst.delta or 5,
  }
  for i = 1, n do D.large[i] = false end
  for _, b in ipairs(inst.large_blocks or {}) do if idx[b] then D.large[idx[b]] = true end end
  D.tri = {}
  for p = 1, n do D.tri[p] = D.tday[p] or D.t24[p] end
  D.zpos = {}
  for p = 1, n do D.zpos[p] = D.tri[p] and D.tri[(p % n) + 1] end
  -- dense count tables over block indices
  local pair, trip = {}, {}
  for i = 1, n * n do pair[i] = 0 end
  for i = 1, n * n * n do trip[i] = 0 end
  local txt = readf(dir .. "/pair_counts.csv")
  for a, b, c in txt:gmatch("(%d+),(%d+),(%d+)") do
    local ia, ib = idx[tonumber(a)], idx[tonumber(b)]
    if ia and ib then pair[(ia - 1) * n + ib] = tonumber(c) end
  end
  txt = readf(dir .. "/triplet_counts.csv")
  local nn = n * n
  for a, b, c, v in txt:gmatch("(%d+),(%d+),(%d+),(%d+)") do
    local ia, ib, ic = idx[tonumber(a)], idx[tonumber(b)], idx[tonumber(c)]
    if ia and ib and ic then trip[(ia - 1) * nn + (ib - 1) * n + ic] = tonumber(v) end
  end
  D.pair, D.trip = pair, trip
  return D
end

-- ---------- cost ----------
-- seq[p] = block index placed at position p (1..n). The window cost is built
-- once per instance so the hot loop reads upvalues, not table fields.
local function make_local_cost(D)
  local n, nn = D.n, D.n * D.n
  local eve, other, tday, t24, zpos = D.eve, D.other, D.tday, D.t24, D.zpos
  local pair, trip = D.pair, D.trip
  local g1, g2, al, be, de = D.gamma1, D.gamma2, D.alpha, D.beta, D.delta
  return function(seq, p)
    local a = seq[p]
    local b = seq[(p % n) + 1]
    local ai = (a - 1) * nn + (b - 1) * n
    local cost = 0
    if eve[p] then cost = cost + g1 * pair[(a - 1) * n + b] end
    if other[p] then cost = cost + g2 * pair[(a - 1) * n + b] end
    local c
    if tday[p] or t24[p] or zpos[p] then
      c = seq[((p + 1) % n) + 1]
      local t = trip[ai + c]
      if tday[p] then cost = cost + al * t end
      if t24[p] then cost = cost + be * t end
      if zpos[p] then
        local d = seq[((p + 2) % n) + 1]
        cost = cost + de * (t + trip[(a - 1) * nn + (c - 1) * n + d])
      end
    end
    return cost
  end
end

local function local_cost(D, seq, p)
  D.lc = D.lc or make_local_cost(D)
  return D.lc(seq, p)
end

function M.objective(D, seq)
  seq = as_seq(D, seq)
  local s = 0
  for p = 1, D.n do s = s + local_cost(D, seq, p) end
  return s
end

function M.metrics(D, seq)
  seq = as_seq(D, seq)
  local n, nn = D.n, D.n * D.n
  local eve, other, same, cross, z = 0, 0, 0, 0, 0
  for p = 1, n do
    local a, b = seq[p], seq[(p % n) + 1]
    local c, d = seq[((p + 1) % n) + 1], seq[((p + 2) % n) + 1]
    local pr = D.pair[(a - 1) * n + b]
    local tr = D.trip[(a - 1) * nn + (b - 1) * n + c]
    if D.eve[p] then eve = eve + pr end
    if D.other[p] then other = other + pr end
    if D.tday[p] then same = same + tr end
    if D.t24[p] then cross = cross + tr end
    if D.zpos[p] then z = z + tr + D.trip[(a - 1) * nn + (c - 1) * n + d] end
  end
  return {
    objective = D.gamma1 * eve + D.gamma2 * other + D.alpha * same + D.beta * cross + D.delta * z,
    eve_morn_b2b_count = eve, other_b2b_count = other,
    same_day_triple_count = same, cross_day_triple_count = cross,
    z_three_in_four_count = z,
  }
end

function M.feasible(D, seq)
  seq = as_seq(D, seq)
  if not seq then return false, "no schedule" end
  local seen = {}
  for p = 1, D.n do
    local b = seq[p]
    if not b or seen[b] then return false, "block repeated or missing at position " .. p end
    seen[b] = true
    if D.large[b] and not D.early[p] then return false, "large block " .. D.blocks[b] .. " in late slot " .. D.blocks[p] end
  end
  return true
end

-- ---------- search ----------
local function affected(D, i, j, out)
  local n = D.n
  local k = 0
  local mark = {}
  for _, p in ipairs({ i, j }) do
    for off = 0, 3 do
      local q = ((p - 1 - off) % n) + 1
      if not mark[q] then mark[q] = true; k = k + 1; out[k] = q end
    end
  end
  return k
end

local function random_feasible(D, rng)
  local n = D.n
  local larges, smalls, earlys, lates = {}, {}, {}, {}
  for b = 1, n do if D.large[b] then larges[#larges + 1] = b else smalls[#smalls + 1] = b end end
  for p = 1, n do if D.early[p] then earlys[#earlys + 1] = p else lates[#lates + 1] = p end end
  assert(#larges <= #earlys, "more large blocks than early slots")
  local function shuffle(t)
    for i = #t, 2, -1 do local j = rng(i); t[i], t[j] = t[j], t[i] end
  end
  shuffle(larges); shuffle(smalls); shuffle(earlys)
  local seq = {}
  for k, b in ipairs(larges) do seq[earlys[k]] = b end
  local free = {}
  for k = #larges + 1, #earlys do free[#free + 1] = earlys[k] end
  for _, p in ipairs(lates) do free[#free + 1] = p end
  shuffle(free)
  for k, b in ipairs(smalls) do seq[free[k]] = b end
  return seq
end

-- Best-improvement descent over feasible swaps; stops at a local minimum
-- or when the deadline passes. Returns the (in-place) sequence and its cost.
function M.descent(D, seq, cost, deadline)
  local n = D.n
  local lc = D.lc or make_local_cost(D); D.lc = lc
  local aff = {}
  while true do
    local best_delta, bi, bj = 0, nil, nil
    for i = 1, n - 1 do
      for j = i + 1, n do
        local a, b = seq[i], seq[j]
        if (not D.large[a] or D.early[j]) and (not D.large[b] or D.early[i]) then
          local k = affected(D, i, j, aff)
          local old = 0
          for q = 1, k do old = old + lc(seq, aff[q]) end
          seq[i], seq[j] = b, a
          local new = 0
          for q = 1, k do new = new + lc(seq, aff[q]) end
          seq[i], seq[j] = a, b
          if new - old < best_delta then best_delta, bi, bj = new - old, i, j end
        end
      end
    end
    if not bi then return seq, cost end
    seq[bi], seq[bj] = seq[bj], seq[bi]
    cost = cost + best_delta
    if deadline and now() >= deadline then return seq, cost end
  end
end

-- Insertion: take the block at position i and re-insert it at position j.
local function apply_insert(seq, i, j)
  local x = seq[i]
  if i < j then
    for p = i, j - 1 do seq[p] = seq[p + 1] end
  else
    for p = i, j + 1, -1 do seq[p] = seq[p - 1] end
  end
  seq[j] = x
end

local function range_feasible(D, seq, lo, hi)
  for p = lo, hi do
    if D.large[seq[p]] and not D.early[p] then return false end
  end
  return true
end

-- cost of the windows that can see positions lo..hi
local function range_cost(D, seq, lo, hi)
  local n = D.n
  local lc = D.lc or make_local_cost(D); D.lc = lc
  local c = 0
  local from = lo - 3
  if hi - from + 1 >= n then
    for p = 1, n do c = c + lc(seq, p) end
    return c
  end
  for p = from, hi do c = c + lc(seq, ((p - 1) % n) + 1) end
  return c
end

-- First-improvement descent over swaps and insertions until a local minimum.
function M.descent2(D, seq, cost, deadline, evals)
  local n = D.n
  local lc = D.lc or make_local_cost(D); D.lc = lc
  local aff = {}
  local improved = true
  while improved do
    improved = false
    for i = 1, n do
      for j = 1, n do
        if i ~= j then
          -- swap (only once per unordered pair)
          if i < j then
            local a, b = seq[i], seq[j]
            if (not D.large[a] or D.early[j]) and (not D.large[b] or D.early[i]) then
              local k = affected(D, i, j, aff)
              local old = 0
              for q = 1, k do old = old + lc(seq, aff[q]) end
              seq[i], seq[j] = b, a
              local new = 0
              for q = 1, k do new = new + lc(seq, aff[q]) end
              evals.n = evals.n + 1
              if new < old then cost = cost + new - old; improved = true
              else seq[i], seq[j] = a, b end
            end
          end
          -- insertion
          local lo, hi = math.min(i, j), math.max(i, j)
          local old = range_cost(D, seq, lo, hi)
          apply_insert(seq, i, j)
          evals.n = evals.n + 1
          if range_feasible(D, seq, lo, hi) then
            local new = range_cost(D, seq, lo, hi)
            if new < old then cost = cost + new - old; improved = true
            else apply_insert(seq, j, i) end
          else
            apply_insert(seq, j, i)
          end
        end
      end
      if deadline and now() >= deadline then return seq, cost end
    end
  end
  return seq, cost
end

-- Iterated local search: descend to a local minimum, perturb with a few
-- random feasible swaps, descend again; keep the walk on the better of the
-- two (ties and small worsenings accepted with a fixed probability).
-- opts: budget_ms, seed, kick (swaps per perturbation, default 3), worse_p
function M.ils(D, opts)
  opts = opts or {}
  local n = D.n
  local budget = opts.budget_ms or 20000
  local t_start = now()
  local deadline = t_start + budget
  -- never run past the script's own quantum
  local hard = t_start + M.remaining_ms() - M.MARGIN_MS
  if hard < deadline then deadline = hard end
  math.randomseed(opts.seed or 12345)
  local rng = math.random
  local evals = { n = 0 }
  local seq = opts.init or random_feasible(D, rng)
  local cost = M.objective(D, seq)
  seq, cost = M.descent2(D, seq, cost, deadline, evals)
  local best, best_cost = { table.unpack(seq) }, cost
  local stats = { rounds = 0, improvements = 0, accepted = 0 }
  local kick0 = opts.kick or 3
  local kick, stale = kick0, 0
  local worse_p = opts.worse_p or 0.1
  while now() < deadline and not (opts.max_evals and evals.n >= opts.max_evals) do
    stats.rounds = stats.rounds + 1
    -- diversify: a longer stretch without a new best earns a bigger kick
    stale = stale + 1
    if stale % 40 == 0 and kick < kick0 + 4 then kick = kick + 1 end
    local trial = { table.unpack(seq) }
    local done = 0
    while done < kick do
      local i, j = rng(n), rng(n)
      local a, b = trial[i], trial[j]
      if i ~= j and (not D.large[a] or D.early[j]) and (not D.large[b] or D.early[i]) then
        trial[i], trial[j] = b, a
        done = done + 1
      end
    end
    local tcost = M.objective(D, trial)
    trial, tcost = M.descent2(D, trial, tcost, deadline, evals)
    if tcost < cost or (tcost == cost) or rng() < worse_p then
      seq, cost = trial, tcost
      stats.accepted = stats.accepted + 1
      if cost < best_cost then
        best_cost = cost; best = { table.unpack(seq) }; stats.improvements = stats.improvements + 1
        kick, stale = kick0, 0
      end
    end
  end
  stats.evals = evals.n
  stats.elapsed_ms = now() - t_start
  return best, best_cost, stats
end

-- opts: budget_ms (default 20000), seed, t0 (start temperature), t1 (end), restarts
-- Returns best_seq (block indices), best_cost, stats
function M.anneal(D, opts)
  opts = opts or {}
  local n = D.n
  local lc = D.lc or make_local_cost(D); D.lc = lc
  local budget = opts.budget_ms or 20000
  local t_start = now()
  local deadline = t_start + budget
  math.randomseed(opts.seed or 12345)
  local rng = math.random
  local best, best_cost = nil, math.huge
  local aff = {}
  local stats = { restarts = 0, moves = 0, accepted = 0, improvements = 0 }
  local t0 = opts.t0 or 60
  local t1 = opts.t1 or 0.5
  local per_restart = opts.restart_ms or budget
  while now() < deadline do
    stats.restarts = stats.restarts + 1
    local seq = (stats.restarts == 1 and opts.init) or random_feasible(D, rng)
    local cost = M.objective(D, seq)
    if cost < best_cost then best_cost = cost; best = { table.unpack(seq) } end
    local r_start = now()
    local r_end = math.min(deadline, r_start + per_restart)
    local span = r_end - r_start
    if span <= 0 then break end
    local T = t0
    local it = 0
    while true do
      it = it + 1
      if it % 128 == 0 then
        local t = now()
        if t >= r_end or (opts.max_moves and stats.moves >= opts.max_moves) then break end
        local frac = opts.max_moves and (stats.moves / opts.max_moves) or ((t - r_start) / span)
        T = t0 * (t1 / t0) ^ frac
      end
      local i, j = rng(n), rng(n)
      if i ~= j then
        local bi, bj = seq[i], seq[j]
        -- swap keeps feasibility iff each block lands in an allowed slot
        if (not D.large[bi] or D.early[j]) and (not D.large[bj] or D.early[i]) then
          local k = affected(D, i, j, aff)
          local old = 0
          for q = 1, k do old = old + lc(seq, aff[q]) end
          seq[i], seq[j] = bj, bi
          local new = 0
          for q = 1, k do new = new + lc(seq, aff[q]) end
          local delta = new - old
          stats.moves = stats.moves + 1
          if delta <= 0 or rng() < math.exp(-delta / T) then
            stats.accepted = stats.accepted + 1
            cost = cost + delta
            if cost < best_cost then
              best_cost = cost; stats.improvements = stats.improvements + 1
              for p = 1, n do best[p] = seq[p] end
            end
          else
            seq[i], seq[j] = bi, bj
          end
        end
      end
    end
    if opts.max_moves and stats.moves >= opts.max_moves then break end
  end
  -- polish the incumbent with a deterministic descent
  local seq2 = { table.unpack(best) }
  local _, c2 = M.descent(D, seq2, best_cost, deadline + (opts.descent_ms or 3000))
  if c2 < best_cost then best, best_cost = seq2, c2; stats.descent_gain = best_cost - c2 end
  stats.elapsed_ms = now() - t_start
  return best, best_cost, stats
end

-- ---------- output ----------
function M.schedule_csv(D, seq)
  seq = as_seq(D, seq)
  local out = { "slot,block" }
  for p = 1, D.n do out[#out + 1] = D.blocks[p] .. "," .. D.blocks[seq[p]] end
  return table.concat(out, "\n") .. "\n"
end

function M.metrics_json(m)
  return string.format(
    '{\n  "objective": %d,\n  "eve_morn_b2b_count": %d,\n  "other_b2b_count": %d,\n  "same_day_triple_count": %d,\n  "cross_day_triple_count": %d,\n  "z_three_in_four_count": %d\n}\n',
    m.objective, m.eve_morn_b2b_count, m.other_b2b_count, m.same_day_triple_count,
    m.cross_day_triple_count, m.z_three_in_four_count)
end

-- Parse a schedule.csv (slot,block) back into a position -> block-index list.
function M.parse_schedule(D, text)
  local seq, count = {}, 0
  for slot, block in text:gmatch("(%d+)%s*,%s*(%d+)") do
    local p, b = D.idx[tonumber(slot)], D.idx[tonumber(block)]
    if p and b then seq[p] = b; count = count + 1 end
  end
  if count ~= D.n then return nil end
  return seq
end

-- One call: load data, search within the budget, write schedule.csv and
-- metrics.json into out_dir. If out_dir already holds a schedule.csv the
-- search warms up from it, so repeated calls keep improving one incumbent
-- across sandbox invocations (each call is bounded by the script timeout).
-- opts: data_dir, out_dir, budget_ms (default 20000), seed, kick, worse_p
-- Returns metrics, stats (rounds, evals, elapsed_ms, start_objective,
-- warm_start) and the schedule as a list of {slot, block}.
function M.run(opts)
  opts = opts or {}
  local readf = opts.readf or function(p) return storage.read(p) end
  local writef = opts.writef or function(p, s) return storage.write(p, s) end
  local out = opts.out_dir or "/spiffs/output"
  local D = M.load(opts.data_dir or "/spiffs/data", readf)
  local warm = false
  if not opts.init and not opts.cold then
    local ok, text = pcall(readf, out .. "/schedule.csv")
    if ok and type(text) == "string" then
      local prev = M.parse_schedule(D, text)
      if prev and M.feasible(D, prev) then opts.init = prev; warm = true end
    end
  end
  local start_cost = opts.init and M.objective(D, opts.init) or nil
  if not opts.seed then opts.seed = (timer.now_ms() % 100000) + 1 end
  local seq, cost, stats
  if M.remaining_ms() - M.MARGIN_MS < 3000 and opts.init then
    -- not enough of the script's quantum left to search: report the incumbent
    seq, cost = opts.init, start_cost
    stats = { rounds = 0, evals = 0, elapsed_ms = 0, skipped = "out of script time; run the script again" }
  else
    seq, cost, stats = M.ils(D, opts)
  end
  local ok, why = M.feasible(D, seq)
  if not ok then error("search produced an infeasible schedule: " .. why) end
  local m = M.metrics(D, seq)
  assert(m.objective == cost, "incremental cost drifted from full recomputation")
  stats.warm_start = warm
  stats.start_objective = start_cost
  local schedule = {}
  for p = 1, D.n do schedule[p] = { slot = D.blocks[p], block = D.blocks[seq[p]] } end
  if opts.write ~= false then
    writef(out .. "/schedule.csv", M.schedule_csv(D, seq))
    writef(out .. "/metrics.json", M.metrics_json(m))
  end
  return m, stats, schedule
end

return M
