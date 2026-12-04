-- lab-harmonize: clinical lab unit harmonization over a CSV of any size.
-- Method (the lab-unit-harmonization skill): drop rows with any missing value;
-- parse every value (scientific notation, comma decimals, whitespace); a value
-- outside the feature's expected range is taken to be in an alternative unit
-- and each conversion factor from the reference is tried in order, the first
-- that lands in range wins; values still just outside the range after
-- conversion (within a 5% tolerance) are clamped to the boundary; everything
-- is written with two decimals. Ranges and factors are read from the
-- reference table shipped with the skill (reference/ckd_lab_features.md).
-- The CSV is streamed in windows and the work is resumable across runs.
local M = {}

M.REFERENCE = "/spiffs/skills/lab-harmonize/reference/ckd_lab_features.md"
M.MISSING = { [""] = true, nan = true, none = true, null = true, na = true, ["n/a"] = true, ["-999"] = true }

local function trim(s) return (s:gsub("^%s+", ""):gsub("%s+$", "")) end

-- Normalise a unit string for comparison: lower case, no spaces, µ/μ -> u.
local function unorm(u)
  u = u:gsub("\194\181", "u"):gsub("\206\188", "u")
  return (u:lower():gsub("%s+", ""))
end

-- Factors that take a value in some alternative unit to the conventional unit
-- `conv`, from statements "1 A = f B [= g C ...]" separated by ';'.
-- Direction: B is conventional -> factor f; A is conventional -> 1/f; neither
-- (qualified units such as "mmol/L urea") -> both f and 1/f, after the rest.
function M.parse_factors(text, conv)
  local cu = unorm(conv)
  local function is_conv(u)
    local n = unorm(u)
    return n == cu or n:sub(1, #cu) == cu
  end
  local main, extra = {}, {}
  for stmt in (text .. ";"):gmatch("([^;]*);") do
    local lhs, rhs = stmt:match("^%s*1%s+([^=]-)%s*=%s*(.+)$")
    if lhs then
      for part in (rhs .. "="):gmatch("([^=]*)=") do
        local num, unit = part:match("^%s*([%d%.]+)%s+(.-)%s*$")
        local f = tonumber(num)
        if f and f > 0 and f ~= 1 and unit ~= "" then
          if is_conv(unit) and not is_conv(lhs) then main[#main + 1] = f
          elseif is_conv(lhs) and not is_conv(unit) then main[#main + 1] = 1 / f
          elseif not is_conv(lhs) and not is_conv(unit) then extra[#extra + 1] = f; extra[#extra + 1] = 1 / f end
        end
      end
    end
  end
  local out = {}
  local function add(f)
    for _, g in ipairs(out) do if math.abs(g - f) / g < 0.01 then return end end
    out[#out + 1] = f
  end
  for _, f in ipairs(main) do add(f) end
  for _, f in ipairs(extra) do add(f) end
  return out
end

-- Reference table: rows "| Key | Name | Description | Min | Max | Unit | Conversion |".
-- Returns ref[key] = {min, max, unit, factors, conversion}.
function M.load_reference(path)
  local text = assert(storage.read(path or M.REFERENCE), "no reference table")
  local ref = {}
  for line in text:gmatch("[^\n]+") do
    if line:match("^|") then
      local cells = {}
      for c in line:gmatch("|([^|]*)") do cells[#cells + 1] = trim(c) end
      local key, lo, hi, unit, conv = cells[1], tonumber(cells[4]), tonumber(cells[5]), cells[6], cells[7]
      if key and lo and hi and key ~= "Key" then
        ref[key] = { min = lo, max = hi, unit = unit, conversion = conv or "",
                     factors = M.parse_factors(conv or "", unit or "") }
      end
    end
  end
  return ref
end

-- Parse one raw value: whitespace, scientific notation, comma decimals
-- ("12,34" -> 12.34), thousands separators when a '.' is also present or
-- several commas occur ("1,234.5", "1,234,567"). Returns the number and the
-- half-unit of its last reported digit (its rounding uncertainty), or nil
-- when missing/unparsable.
function M.parse_value(raw)
  local s = trim(trim(raw):gsub('^"(.*)"$', "%1"))
  if M.MISSING[s:lower()] then return nil end
  if s:find(",", 1, true) and not tonumber(s) then
    local _, ncomma = s:gsub(",", "")
    if s:find(".", 1, true) or ncomma > 1 then s = s:gsub(",", "") else s = s:gsub(",", ".") end
  end
  local v = tonumber(s)
  if not v then return nil end
  local mant, ex = s:match("^[+-]?([%d%.]+)[eE]([+-]?%d+)$")
  mant = mant or s:match("^[+-]?([%d%.]+)$") or ""
  local frac = mant:match("%.(%d*)$") or ""
  return v, 0.5 * 10 ^ ((tonumber(ex) or 0) - #frac)
end

-- Harmonize one value against its reference row. `h` is the value's rounding
-- uncertainty (parse_value's second result). Returns value, how:
--  "ok"         in range as reported
--  "converted"  a listed conversion factor brings it into range
--  "clamped"    a listed conversion (or none) brings it to within its rounding
--               uncertainty or `tol` (default 5%) of a boundary: floating point /
--               decimal-place edge case, clamped to that boundary
--  "reversed"   only the reciprocal of a listed factor brings it into range (a
--               reference statement written in the other direction)
--  "unresolved" left as is (no clamping)
function M.harmonize_value(v, r, h, tol)
  if not r then return v, "ok" end
  tol = tol or 0.05
  h = h or 0
  local lo, hi = r.min, r.max
  if v >= lo and v <= hi then return v, "ok" end
  local fs = r.factors
  for _, f in ipairs(fs) do
    local c = v * f
    if c >= lo and c <= hi then return c, "converted" end
  end
  local tlo = tol * math.max(math.abs(lo), (hi - lo) * 0.01)
  for k = 0, #fs do
    local f = k == 0 and 1 or fs[k]
    local c, u = v * f, h * f
    if c < lo and c + u >= lo or c < lo and c >= lo - tlo then return lo, "clamped" end
    if c > hi and c - u <= hi or c > hi and c <= hi * (1 + tol) then return hi, "clamped" end
  end
  for _, f in ipairs(fs) do
    local c = v / f
    if c >= lo and c <= hi then return c, "reversed" end
  end
  return v, "unresolved"
end

-- Split one CSV line into fields (double-quoted fields may hold commas).
function M.split_csv(line)
  local out, i, n = {}, 1, #line
  while i <= n + 1 do
    if line:sub(i, i) == '"' then
      local j = i + 1
      local buf = {}
      while true do
        local k = line:find('"', j, true)
        if not k then buf[#buf + 1] = line:sub(j); i = n + 2; break end
        buf[#buf + 1] = line:sub(j, k - 1)
        if line:sub(k + 1, k + 1) == '"' then buf[#buf + 1] = '"'; j = k + 2
        else i = k + 1; break end
      end
      out[#out + 1] = table.concat(buf)
      local c = line:find(",", i, true)
      i = c and c + 1 or n + 2
    else
      local c = line:find(",", i, true)
      if c then out[#out + 1] = line:sub(i, c - 1); i = c + 1
      else out[#out + 1] = line:sub(i); i = n + 2 end
    end
  end
  return out
end

-- Harmonize a parsed row. `id_cols` (set of column indices) are copied as is.
-- Returns the output field list, or nil and the reason when the row is dropped.
function M.harmonize_row(fields, header, ref, id_cols, stats)
  if #fields ~= #header then return nil, "width" end
  local out = {}
  for c = 1, #header do
    local raw = fields[c]
    if id_cols[c] then
      local s = trim(raw)
      if M.MISSING[s:lower()] then return nil, "missing" end
      out[c] = s
    else
      local v, h = tonumber(raw), nil
      if not v then
        v, h = M.parse_value(raw)
        if v == nil then return nil, "missing" end
      end
      local how, r = "ok", ref[header[c]]
      if r and (v < r.min or v > r.max) then
        if not h then _, h = M.parse_value(raw) end
        v, how = M.harmonize_value(v, r, h)
      end
      if stats then stats[how] = (stats[how] or 0) + 1 end
      if how == "unresolved" and stats then
        stats.unresolved_cols = stats.unresolved_cols or {}
        stats.unresolved_cols[header[c]] = (stats.unresolved_cols[header[c]] or 0) + 1
      end
      local s = string.format("%.2f", v)
      if s == "-0.00" then s = "0.00" end
      out[c] = s
    end
  end
  return out
end

-- Resumable driver. opts: input, output, state (default
-- /spiffs/work/lab_harmonize_state.json), reference, id_cols (list of column
-- names copied verbatim; default the first column when it is not in the
-- reference), budget_ms (default 20000), window (default 32768).
-- Each call continues where the last stopped; returns a status table with
-- done = true once the whole input has been written.
function M.run(opts)
  opts = opts or {}
  local t0 = timer.now_ms()
  local budget = opts.budget_ms or 20000
  local statep = opts.state or "/spiffs/work/lab_harmonize_state.json"
  local ref = M.load_reference(opts.reference)
  local size = assert(storage.size(opts.input), "cannot open " .. tostring(opts.input))
  local st
  if storage.exists(statep) then st = json.decode(storage.read(statep)) end
  if st and (st.input ~= opts.input or st.size ~= size or st.output ~= opts.output) then st = nil end
  if st and st.done and not opts.restart and storage.exists(opts.output) then
    return { done = true, runs = st.runs, rows = st.rows, written = st.written, dropped = st.dropped,
             offset = st.offset, size = size, stats = st.stats, ms = 0, note = "already complete" }
  end
  if st and (st.done or opts.restart or not storage.exists(opts.output)) then st = nil end
  if not st then
    -- fresh start: header
    local head = storage.read(opts.input, 0, 16384)
    local nl = head:find("\n", 1, true)
    local hline = head:sub(1, nl - 1):gsub("\r$", "")
    local header = M.split_csv(hline)
    for c = 1, #header do header[c] = trim(header[c]) end
    storage.write(opts.output, table.concat(header, ",") .. "\n")
    st = { input = opts.input, output = opts.output, size = size, offset = nl, header = header, rows = 0, written = 0,
           dropped = 0, stats = {}, runs = 0 }
  end
  st.runs = st.runs + 1
  local header = st.header
  local id_cols = {}
  local ids = opts.id_cols
  if not ids then ids = {}; if not ref[header[1]] then ids[1] = header[1] end end
  for c, h in ipairs(header) do for _, n in ipairs(ids) do if n == h then id_cols[c] = true end end end
  local win = opts.window or 32768
  local pend = {}
  local plen = 0
  local function flush()
    if #pend > 0 then storage.append(opts.output, table.concat(pend)); pend = {}; plen = 0 end
  end
  while st.offset < size do
    if timer.now_ms() - t0 > budget then break end
    local chunk = storage.read(opts.input, st.offset, win)
    local last = chunk:match(".*()\n")          -- position of the last newline
    if not last then
      if st.offset + #chunk >= size then last = #chunk + 1; chunk = chunk .. "\n"
      else error("line longer than the read window") end
    end
    for line in chunk:sub(1, last):gmatch("([^\n]*)\n") do
      line = line:gsub("\r$", "")
      if line:find("%S") then
        st.rows = st.rows + 1
        local out = M.harmonize_row(M.split_csv(line), header, ref, id_cols, st.stats)
        if out then
          local s = table.concat(out, ",") .. "\n"
          pend[#pend + 1] = s; plen = plen + #s
          st.written = st.written + 1
          if plen > 16384 then flush() end
        else st.dropped = st.dropped + 1 end
      end
    end
    flush()
    st.offset = st.offset + math.min(last, #chunk)
  end
  flush()
  st.done = st.offset >= size
  storage.write(statep, json.encode(st))
  return { done = st.done, runs = st.runs, rows = st.rows, written = st.written, dropped = st.dropped,
           offset = st.offset, size = size, stats = st.stats, ms = timer.now_ms() - t0 }
end

return M
