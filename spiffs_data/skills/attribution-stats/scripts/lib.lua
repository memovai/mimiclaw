-- attribution-stats: small-sample time-series statistics in pure Lua.
-- CSV parsing, Mann-Kendall trend test with Sen's slope, ordinary least
-- squares by Gaussian elimination, and grouped variance-explained attribution
-- (the R^2 lost when a group of predictors is removed). Sized for tens of
-- rows and under ten predictors, which is what a device holds in RAM.
local M = {}

-- ---------------------------------------------------------------- csv
-- Parse CSV text into {header = {...}, rows = {{col = value}, ...}}; numeric
-- fields become numbers. Handles quoted fields with commas.
local function split_line(line)
  local fields = {}
  if not line:find('"', 1, true) then            -- fast path: no quoted fields
    for f in (line .. ","):gmatch("([^,]*),") do fields[#fields + 1] = f end
    return fields
  end
  local field, inq, i = "", false, 1
  while i <= #line do
    local c = line:sub(i, i)
    if inq then
      if c == '"' then
        if line:sub(i + 1, i + 1) == '"' then field = field .. '"'; i = i + 1 else inq = false end
      else field = field .. c end
    elseif c == '"' then inq = true
    elseif c == "," then fields[#fields + 1] = field; field = ""
    else field = field .. c end
    i = i + 1
  end
  fields[#fields + 1] = field
  return fields
end

function M.parse_csv(text)
  local rows, header = {}, nil
  for line in (text .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    if line:match("%S") then
      local fields = split_line(line)
      if false then
      local field, inq, i = {}, "", false, 1
      while i <= #line do
        local c = line:sub(i, i)
        if inq then
          if c == '"' then
            if line:sub(i + 1, i + 1) == '"' then field = field .. '"'; i = i + 1 else inq = false end
          else field = field .. c end
        elseif c == '"' then inq = true
        elseif c == "," then fields[#fields + 1] = field; field = ""
        else field = field .. c end
        i = i + 1
      end
      end
      if not header then header = fields
      else
        local r = {}
        for k, name in ipairs(header) do
          local v = fields[k]
          r[name] = tonumber(v) or v
        end
        rows[#rows + 1] = r
      end
    end
  end
  return { header = header or {}, rows = rows }
end

-- Join tables of rows on a key column (inner join).
function M.join(a, b, key)
  local idx = {}
  for _, r in ipairs(b.rows) do idx[r[key]] = r end
  local out = { header = {}, rows = {} }
  local seen = {}
  for _, h in ipairs(a.header) do out.header[#out.header + 1] = h; seen[h] = true end
  for _, h in ipairs(b.header) do if not seen[h] then out.header[#out.header + 1] = h end end
  for _, r in ipairs(a.rows) do
    local o = idx[r[key]]
    if o then
      local m = {}
      for k, v in pairs(r) do m[k] = v end
      for k, v in pairs(o) do m[k] = v end
      out.rows[#out.rows + 1] = m
    end
  end
  return out
end

function M.column(tbl, name)
  local v = {}
  for i, r in ipairs(tbl.rows) do v[i] = r[name] end
  return v
end

-- ---------------------------------------------------------------- basics
function M.mean(x) local s = 0 for _, v in ipairs(x) do s = s + v end return s / #x end
function M.sd(x)
  local m, s = M.mean(x), 0
  for _, v in ipairs(x) do s = s + (v - m) ^ 2 end
  return math.sqrt(s / (#x - 1))
end
function M.zscore(x)
  local m, s, z = M.mean(x), M.sd(x), {}
  for i, v in ipairs(x) do z[i] = s > 0 and (v - m) / s or 0 end
  return z
end

-- Standard normal CDF (Abramowitz-Stegun 7.1.26 via erf).
local function erf(x)
  local sign = x < 0 and -1 or 1
  x = math.abs(x)
  local t = 1 / (1 + 0.3275911 * x)
  local y = 1 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * math.exp(-x * x)
  return sign * y
end
function M.norm_cdf(z) return 0.5 * (1 + erf(z / math.sqrt(2))) end

-- ---------------------------------------------------------------- trend
-- Mann-Kendall test (no tie correction beyond the standard variance) with
-- Sen's slope estimator. Returns {slope, p_value, z, s, trend}.
function M.mann_kendall(y)
  local n = #y
  local s, slopes = 0, {}
  for i = 1, n - 1 do
    for j = i + 1, n do
      local d = y[j] - y[i]
      if d > 0 then s = s + 1 elseif d < 0 then s = s - 1 end
      slopes[#slopes + 1] = d / (j - i)
    end
  end
  local var = n * (n - 1) * (2 * n + 5) / 18
  local z = 0
  if s > 0 then z = (s - 1) / math.sqrt(var) elseif s < 0 then z = (s + 1) / math.sqrt(var) end
  local p = 2 * (1 - M.norm_cdf(math.abs(z)))
  table.sort(slopes)
  local m = #slopes
  local slope = (m % 2 == 1) and slopes[(m + 1) / 2] or (slopes[m / 2] + slopes[m / 2 + 1]) / 2
  return { slope = slope, p_value = p, z = z, s = s,
           trend = (p < 0.05) and (slope > 0 and "increasing" or "decreasing") or "no trend" }
end

-- Simple linear regression y ~ a + b*x with the t-test p-value of b.
function M.linreg(x, y)
  local n, mx, my = #x, M.mean(x), M.mean(y)
  local sxx, sxy = 0, 0
  for i = 1, n do sxx = sxx + (x[i] - mx) ^ 2; sxy = sxy + (x[i] - mx) * (y[i] - my) end
  local b = sxy / sxx
  local a = my - b * mx
  local ssr = 0
  for i = 1, n do ssr = ssr + (y[i] - a - b * x[i]) ^ 2 end
  local se = math.sqrt(ssr / (n - 2) / sxx)
  local t = b / se
  -- two-sided p from the t distribution via the normal approximation for
  -- n >= 10, with a small-sample correction (Wallace 1959)
  local df = n - 2
  local zt = math.sqrt(df * math.log(1 + t * t / df)) * (1 - 1 / (2 * df)) -- Wallace transform
  local p = 2 * (1 - M.norm_cdf(math.abs(t) >= 0 and zt or 0))
  return { slope = b, intercept = a, t = t, p_value = p, r2 = 1 - ssr / (function() local s = 0 for i = 1, n do s = s + (y[i] - my) ^ 2 end return s end)() }
end

-- ---------------------------------------------------------------- OLS
-- Solve least squares y ~ X (rows = observations) with an intercept, by
-- normal equations and Gaussian elimination with partial pivoting.
function M.ols(X, y)
  local n, p = #X, #X[1] + 1
  local A, b = {}, {}
  for i = 1, p do A[i] = {}; for j = 1, p do A[i][j] = 0 end; b[i] = 0 end
  for r = 1, n do
    local row = { 1 }
    for j = 1, p - 1 do row[j + 1] = X[r][j] end
    for i = 1, p do
      b[i] = b[i] + row[i] * y[r]
      for j = 1, p do A[i][j] = A[i][j] + row[i] * row[j] end
    end
  end
  -- elimination
  for c = 1, p do
    local piv = c
    for r = c + 1, p do if math.abs(A[r][c]) > math.abs(A[piv][c]) then piv = r end end
    A[c], A[piv] = A[piv], A[c]; b[c], b[piv] = b[piv], b[c]
    if math.abs(A[c][c]) < 1e-12 then A[c][c] = 1e-12 end
    for r = c + 1, p do
      local f = A[r][c] / A[c][c]
      for j = c, p do A[r][j] = A[r][j] - f * A[c][j] end
      b[r] = b[r] - f * b[c]
    end
  end
  local beta = {}
  for c = p, 1, -1 do
    local s = b[c]
    for j = c + 1, p do s = s - A[c][j] * beta[j] end
    beta[c] = s / A[c][c]
  end
  local my, sst, ssr = M.mean(y), 0, 0
  for r = 1, n do
    local pred = beta[1]
    for j = 1, p - 1 do pred = pred + beta[j + 1] * X[r][j] end
    ssr = ssr + (y[r] - pred) ^ 2; sst = sst + (y[r] - my) ^ 2
  end
  return { beta = beta, r2 = 1 - ssr / sst }
end

-- Attribution by groups: for each group, the R^2 lost when its predictors
-- are dropped from the full model, reported as a share of the total loss.
-- groups = { Heat = {"AirTempLake","NetRadiation"}, Flow = {...}, ... }
function M.group_attribution(tbl, ycol, groups)
  local names = {}
  for g, cols in pairs(groups) do for _, c in ipairs(cols) do names[#names + 1] = c end end
  table.sort(names)
  local y = M.column(tbl, ycol)
  local Z = {}
  for _, c in ipairs(names) do Z[c] = M.zscore(M.column(tbl, c)) end
  local function design(exclude)
    local X = {}
    for i = 1, #y do
      X[i] = {}
      for _, c in ipairs(names) do
        if not exclude[c] then X[i][#X[i] + 1] = Z[c][i] end
      end
    end
    return X
  end
  local full = M.ols(design({}), y).r2
  local loss, total = {}, 0
  for g, cols in pairs(groups) do
    local ex = {}
    for _, c in ipairs(cols) do ex[c] = true end
    local r2 = M.ols(design(ex), y).r2
    loss[g] = math.max(0, full - r2)
    total = total + loss[g]
  end
  local share, best, bestv = {}, nil, -1
  for g, l in pairs(loss) do
    share[g] = total > 0 and 100 * l / total or 0
    if share[g] > bestv then best, bestv = g, share[g] end
  end
  return { full_r2 = full, loss = loss, share = share, dominant = best, dominant_share = bestv }
end

-- One-call pipeline. opts = {
--   files = { "/spiffs/data/a.csv", ... },   -- all joined on `key` (default "Year")
--   key = "Year", target = "WaterTemperature",
--   derived = { NetRadiation = {"Longwave", "Shortwave"} },   -- new column = sum of listed columns
--   groups = { Heat = {...}, Flow = {...}, ... },
-- }
-- Returns { trend = mann_kendall result, attribution = group_attribution result,
--           trend_csv = "slope,p_value\n...", dominant_csv = "variable,contribution\n..." }
function M.attribution_report(opts, readf)
  readf = readf or function(p) return storage.read(p) end
  local key = opts.key or "Year"
  local tbl
  for _, path in ipairs(opts.files) do
    local t = M.parse_csv(readf(path))
    tbl = tbl and M.join(tbl, t, key) or t
  end
  for name, cols in pairs(opts.derived or {}) do
    for _, r in ipairs(tbl.rows) do
      local v = 0
      for _, c in ipairs(cols) do v = v + (tonumber(r[c]) or 0) end
      r[name] = v
    end
  end
  local y = M.column(tbl, opts.target)
  local trend = M.mann_kendall(y)
  -- keep only group columns that exist in the data
  local groups = {}
  for g, cols in pairs(opts.groups) do
    local keep = {}
    for _, c in ipairs(cols) do if tbl.rows[1] and tbl.rows[1][c] ~= nil then keep[#keep + 1] = c end end
    if #keep > 0 then groups[g] = keep end
  end
  local att = M.group_attribution(tbl, opts.target, groups)
  return {
    trend = trend, attribution = att,
    trend_csv = string.format("slope,p_value\n%.4f,%.4f\n", trend.slope, trend.p_value),
    dominant_csv = string.format("variable,contribution\n%s,%.1f\n", att.dominant, att.dominant_share),
  }
end

return M
