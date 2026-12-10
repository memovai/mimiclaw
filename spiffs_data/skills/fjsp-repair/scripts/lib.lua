-- fjsp-repair: repair a flexible job-shop baseline into a schedule that is
-- precedence-feasible, machine-feasible, and clear of downtime windows, by
-- right-shifting operations in precedence-aware order and changing machines
-- only within a policy budget. Pure Lua; the caller does the file IO.
local M = {}

-- Parse the instance text: "J M" then, per job, "n_ops" and per op
-- "k m1 d1 m2 d2 ...". Returns {J, M, jobs = {[j] = {[o] = {[m] = dur}}}} with
-- zero-based job, op and machine ids as the task uses them.
function M.parse_instance(text)
  local tok = {}
  for line in (text .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    if not line:match("^%s*#") then for t in line:gmatch("%S+") do tok[#tok + 1] = tonumber(t) end end
  end
  local i = 1
  local function nxt() local v = tok[i]; i = i + 1; return v end
  local J, Mn = nxt(), nxt()
  local jobs = {}
  for j = 0, J - 1 do
    local nops = nxt()
    jobs[j] = {}
    for o = 0, nops - 1 do
      local k = nxt()
      jobs[j][o] = {}
      for _ = 1, k do local m = nxt(); local d = nxt(); jobs[j][o][m] = d end
    end
  end
  return { J = J, M = Mn, jobs = jobs }
end

-- Parse downtime CSV "machine,start,end,..." into {[m] = {{s,e}, ...}} sorted.
function M.parse_downtime(text)
  local dt, first = {}, true
  for line in (text .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    if line:match("%S") then
      if first then first = false
      else
        local m, s, e = line:match("^(%d+),(%d+),(%d+)")
        if m then
          m, s, e = tonumber(m), tonumber(s), tonumber(e)
          dt[m] = dt[m] or {}
          dt[m][#dt[m] + 1] = { s, e }
        end
      end
    end
  end
  for _, w in pairs(dt) do table.sort(w, function(a, b) return a[1] < b[1] end) end
  return dt
end

local function overlap(s, e, a, b) return s < b and a < e end

local function conflicts(m, st, en, busy, dt)
  for _, iv in ipairs(busy[m] or {}) do if overlap(st, en, iv[1], iv[2]) then return true end end
  for _, iv in ipairs(dt[m] or {}) do if overlap(st, en, iv[1], iv[2]) then return true end end
  return false
end

local function earliest(m, anchor, dur, busy, dt)
  local t = anchor
  for _ = 1, 200000 do
    if not conflicts(m, t, t + dur, busy, dt) then return t end
    t = t + 1
  end
  return t
end

-- Repair. baseline = decoded baseline_solution.json; policy = decoded
-- policy.json (change_budget.max_machine_changes, max_total_start_shift_L1).
-- opts.thresh: shift beyond which an alternate machine is considered (6).
function M.repair(inst, baseline, dt, policy, opts)
  opts = opts or {}
  local thresh = opts.thresh or 6
  local budget = (policy and policy.change_budget) or {}
  local max_mc = budget.max_machine_changes or 1000000000
  local base = {}
  for idx, r in ipairs(baseline.schedule) do
    base[#base + 1] = { job = r.job, op = r.op, machine = r.machine, start = r.start, idx = idx }
  end
  -- precedence-aware order: op asc, baseline start asc, baseline index asc
  table.sort(base, function(a, b)
    if a.op ~= b.op then return a.op < b.op end
    if a.start ~= b.start then return a.start < b.start end
    return a.idx < b.idx
  end)
  local busy, job_end, out, mc_used, shift_total = {}, {}, {}, 0, 0
  for _, r in ipairs(base) do
    local allowed = inst.jobs[r.job][r.op]
    local base_m = r.machine
    if allowed[base_m] == nil then           -- illegal baseline machine: cheapest legal one
      local bm, bd
      for m, d in pairs(allowed) do if not bd or d < bd then bm, bd = m, d end end
      base_m = bm
    end
    local anchor = math.max(r.start, job_end[r.job] or 0)
    local st = earliest(base_m, anchor, allowed[base_m], busy, dt)
    local chosen_m, chosen_st = base_m, st
    if (st - r.start) >= thresh and mc_used < max_mc then
      for m, d in pairs(allowed) do
        if m ~= base_m then
          local s2 = earliest(m, anchor, d, busy, dt)
          if s2 < chosen_st then chosen_m, chosen_st = m, s2 end
        end
      end
    end
    if chosen_m ~= r.machine then mc_used = mc_used + 1 end
    local dur = allowed[chosen_m]
    busy[chosen_m] = busy[chosen_m] or {}
    busy[chosen_m][#busy[chosen_m] + 1] = { chosen_st, chosen_st + dur }
    job_end[r.job] = chosen_st + dur
    shift_total = shift_total + math.abs(chosen_st - r.start)
    out[#out + 1] = { job = r.job, op = r.op, machine = chosen_m, start = chosen_st, ["end"] = chosen_st + dur, dur = dur }
  end
  -- present in job, op order for readability
  table.sort(out, function(a, b) if a.job ~= b.job then return a.job < b.job end return a.op < b.op end)
  local makespan = 0
  for _, r in ipairs(out) do if r["end"] > makespan then makespan = r["end"] end end
  return { status = "FEASIBLE_REPAIRED", makespan = makespan, schedule = out },
         { machine_changes = mc_used, total_start_shift_L1 = shift_total,
           within_budget = (mc_used <= max_mc) and (shift_total <= (budget.max_total_start_shift_L1 or 1e18)) }
end

-- CSV with the columns the task asks for.
function M.schedule_csv(solution)
  local lines = { "job,op,machine,start,end,dur" }
  for _, r in ipairs(solution.schedule) do
    lines[#lines + 1] = string.format("%d,%d,%d,%d,%d,%d", r.job, r.op, r.machine, r.start, r["end"], r.dur)
  end
  return table.concat(lines, "\n") .. "\n"
end

return M
