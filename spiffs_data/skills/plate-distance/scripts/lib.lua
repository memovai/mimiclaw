-- plate-distance: which point events fall inside a tectonic plate, and how far
-- each lies from that plate's boundary, the GeoPandas way: point-in-polygon on
-- the WGS84 lon/lat geometry (shapely `within`), distances in the metric
-- EPSG:4087 World Equidistant Cylindrical projection (planar distance from a
-- point to the union of boundary line strings). Inputs larger than the 256 KB
-- storage.read cap are streamed: a JSON array is walked element by element
-- over read windows and each element is decoded on its own.
local M = {}

M.WGS84_A = 6378137.0                 -- EPSG:4087 uses the WGS84 semi-major axis
local D2R = math.pi / 180

-- EPSG:4087 (proj=eqc, lat_ts=0, lon_0=0): x = a*lon, y = a*lat (radians).
function M.eqc(lon, lat)
  return M.WGS84_A * lon * D2R, M.WGS84_A * lat * D2R
end

-- True when no JSON string in `text` contains a brace, so that every brace in
-- it is structure (and a %b{} match over it is the object's true extent).
-- Without backslashes the strings are exactly the spans between successive
-- quote pairs, walked with plain finds; with escapes, the escape pairs and
-- then the strings are removed and the rest must be one balanced object.
local function braces_structural(text)
  if text:find("\\", 1, true) then
    return text:gsub("\\.", ""):gsub('"[^"]*"', ""):find("^%b{}$") ~= nil
  end
  local find = string.find
  local o, c, i = find(text, "{", 1, true), find(text, "}", 1, true), 1
  while true do
    local a = find(text, '"', i, true)
    if not a then return true end
    local b = find(text, '"', a + 1, true)
    if not b then return false end
    while o and o < a do o = find(text, "{", o + 1, true) end
    while c and c < a do c = find(text, "}", c + 1, true) end
    if (o and o < b) or (c and c < b) then return false end
    i = b + 1
  end
end

-- Stream the elements of the JSON array stored under `"key": [` in `path`.
-- fn(element) is called for each decoded element; return false to stop there
-- (that element is not consumed).
-- opts.filter (plain substring): decode only elements whose raw text holds it.
-- opts.raw: pass the element's raw JSON text to fn instead of decoding it.
-- opts.window: read window in bytes (default 32 KB, at most 256 KB).
-- opts.offset: resume at this byte offset (a value returned earlier) instead
-- of searching for the key.
-- Returns the number of elements handled and, when fn stopped the walk, the
-- byte offset of the element it stopped at (pass it back as opts.offset).
-- An object element's extent is found with the C-level balanced match %b{};
-- the match is accepted only if no string inside it holds a brace (so braces
-- in strings cannot mislead it), else the element is walked structural
-- character by structural character.
function M.stream_array(path, key, fn, opts)
  opts = opts or {}
  local win = opts.window or 32768
  local size = assert(storage.size(path), "cannot open " .. path)
  local base, off, buf, pos = 0, 0, "", 1   -- base: file offset of buf[1]
  local function more()
    if off >= size then return false end
    local d = storage.read(path, off, win)
    off = off + #d
    base = base + pos - 1
    buf = buf:sub(pos) .. d
    pos = 1
    return true
  end
  if opts.offset then
    base, off = opts.offset, opts.offset
  else
    local pat = '"' .. key .. '"%s*:%s*%['
    while true do
      local _, e = buf:find(pat, pos)
      if e then pos = e + 1; break end
      pos = math.max(1, #buf - #key - 16)
      if not more() then error("stream_array: key '" .. key .. "' not found in " .. path) end
    end
  end
  local count, filter, raw = 0, opts.filter, opts.raw
  while true do
    local s = buf:find("[^%s,]", pos)
    while not s do
      pos = #buf + 1
      if not more() then return count end
      s = buf:find("[^%s,]", pos)
    end
    local c = buf:sub(s, s)
    if c == "]" then return count end
    local stop
    if c == "{" then
      while true do
        local _, e = buf:find("^%b{}", s)
        if e then
          if braces_structural(buf:sub(s, e)) then stop = e end
          break
        end
        pos = s
        if not more() then error("stream_array: truncated element in " .. path) end
        s = 1
      end
    end
    -- extent of the element: jump between structural characters
    local depth, i, instr = 0, s, false
    while not stop do
      local j
      if instr then j = buf:find('["\\]', i) else j = buf:find('[{}%[%]"]', i) end
      if not j then
        pos = s
        local rel = i - s
        if not more() then error("stream_array: truncated element in " .. path) end
        s = 1; i = rel + 1
      else
        local ch = buf:sub(j, j)
        if instr then
          if ch == "\\" then i = j + 2 else instr = false; i = j + 1 end
        elseif ch == '"' then instr = true; i = j + 1
        elseif ch == "{" or ch == "[" then depth = depth + 1; i = j + 1
        else
          depth = depth - 1; i = j + 1
          if depth == 0 then stop = j end
        end
      end
    end
    local text = buf:sub(s, stop)
    if not filter or text:find(filter, 1, true) then
      if fn(raw and text or json.decode(text)) == false then return count, base + s - 1 end
      count = count + 1
    end
    pos = stop + 1
  end
end

-- Polygons of the plate whose property `field` (default "Code") equals `code`:
-- list of polygons, each a list of rings {xs, ys} in lon/lat; ring 1 is the
-- exterior, further rings are holes.
function M.load_plate(path, code, field)
  field = field or "Code"
  local polys = {}
  M.stream_array(path, "features", function(f)
    if f.properties and f.properties[field] == code then
      local g = f.geometry
      local parts = g.type == "Polygon" and { g.coordinates } or g.coordinates
      for _, p in ipairs(parts) do
        local rings = {}
        for _, r in ipairs(p) do
          local xs, ys = {}, {}
          for k, q in ipairs(r) do xs[k] = q[1]; ys[k] = q[2] end
          rings[#rings + 1] = { xs, ys }
        end
        polys[#polys + 1] = rings
      end
    end
  end, { filter = '"' .. code .. '"' })
  assert(#polys > 0, "load_plate: no plate with " .. field .. " = " .. code)
  return polys
end

-- Horizontal-band index of a ring's edges: band k holds every edge whose
-- y-range meets band k. The crossing test only toggles on edges with
-- min(yi, yj) <= y < max(yi, yj), all of which are in the band holding y, so
-- testing that band's edges gives exactly the answer of testing all edges
-- (band numbers are a monotone function of y, so an edge's bands cover y's).
local NBANDS = 64
local function ring_index(r)
  local xs, ys = r[1], r[2]
  local n = #xs
  local y0, y1 = math.huge, -math.huge
  for i = 1, n do local y = ys[i]; if y < y0 then y0 = y end; if y > y1 then y1 = y end end
  local h = (y1 - y0) / NBANDS
  if h <= 0 then h = 1 end
  local bands = {}
  for k = 1, NBANDS do bands[k] = {} end
  local j = n
  for i = 1, n do
    local a, b = ys[i], ys[j]
    if a > b then a, b = b, a end
    local ka = math.max(1, math.min(NBANDS, math.floor((a - y0) / h) + 1))
    local kb = math.max(1, math.min(NBANDS, math.floor((b - y0) / h) + 1))
    for k = ka, kb do local t = bands[k]; t[#t + 1] = i end
    j = i
  end
  r.bands, r.y0, r.y1, r.h = bands, y0, y1, h
end

local function in_ring(r, x, y)
  local xs, ys, inside = r[1], r[2], false
  local n = #xs
  if not r.bands then ring_index(r) end
  if y < r.y0 or y > r.y1 then return false end   -- no edge spans y
  local k = math.max(1, math.min(NBANDS, math.floor((y - r.y0) / r.h) + 1))
  for _, i in ipairs(r.bands[k]) do
    local j = i == 1 and n or i - 1
    local yi, yj = ys[i], ys[j]
    if (yi > y) ~= (yj > y) then
      local xi, xj = xs[i], xs[j]
      if x < (xj - xi) * (y - yi) / (yj - yi) + xi then inside = not inside end
    end
  end
  return inside
end

-- Bounding box of a ring, widened by a hair so that the pre-test below can
-- only reject points the crossing test would reject too.
local function ring_box(r)
  local xs, ys = r[1], r[2]
  local x0, x1, y0, y1 = math.huge, -math.huge, math.huge, -math.huge
  for i = 1, #xs do
    local x, y = xs[i], ys[i]
    if x < x0 then x0 = x end
    if x > x1 then x1 = x end
    if y < y0 then y0 = y end
    if y > y1 then y1 = y end
  end
  local e = 1e-9
  r.box = { x0 - e, x1 + e, y0 - e, y1 + e }
  return r.box
end

-- Point in (multi)polygon, planar in lon/lat as shapely does on EPSG:4326.
-- A point outside a polygon's exterior bounding box is outside it (the
-- crossing test gives the same answer, only slower).
function M.within(polys, lon, lat)
  for _, rings in ipairs(polys) do
    local b = rings[1].box or ring_box(rings[1])
    if lon >= b[1] and lon <= b[2] and lat >= b[3] and lat <= b[4] and in_ring(rings[1], lon, lat) then
      local hole = false
      for k = 2, #rings do if in_ring(rings[k], lon, lat) then hole = true; break end end
      if not hole then return true end
    end
  end
  return false
end

-- Boundary line strings whose `field` (default "Name") contains the plate code
-- (the skill's `Name.str.contains("PA")`), projected to EPSG:4087.
-- opts.match(properties) -> bool replaces the default test.
-- Returns {xs, ys, n, lines} with lines = list of {first, last} vertex indices.
function M.load_boundaries(path, code, opts)
  opts = opts or {}
  local field = opts.field or "Name"
  local match = opts.match or function(p) return type(p[field]) == "string" and p[field]:find(code, 1, true) ~= nil end
  local xs, ys, lines = {}, {}, {}
  M.stream_array(path, "features", function(f)
    if f.properties and match(f.properties) then
      local g = f.geometry
      local parts = g.type == "LineString" and { g.coordinates } or g.coordinates
      for _, line in ipairs(parts) do
        local first = #xs + 1
        for _, q in ipairs(line) do
          local x, y = M.eqc(q[1], q[2])
          xs[#xs + 1] = x; ys[#ys + 1] = y
        end
        lines[#lines + 1] = { first, #xs }
      end
    end
  end, { filter = opts.filter or code })
  assert(#lines > 0, "load_boundaries: no boundary matches " .. tostring(code))
  return { xs = xs, ys = ys, n = #xs, lines = lines }
end

-- Planar distance (metres) from (x, y) to the boundary set. With `floor`, stops
-- early and returns a value below `floor` as soon as one segment is closer.
function M.distance(B, x, y, floor)
  local xs, ys = B.xs, B.ys
  local best2 = math.huge
  local f2 = floor and floor * floor or -1
  for _, ln in ipairs(B.lines) do
    local a, b = ln[1], ln[2]
    if a == b then
      local dx, dy = x - xs[a], y - ys[a]
      local d2 = dx * dx + dy * dy
      if d2 < best2 then best2 = d2 end
    end
    for i = a, b - 1 do
      local x1, y1 = xs[i], ys[i]
      local vx, vy = xs[i + 1] - x1, ys[i + 1] - y1
      local wx, wy = x - x1, y - y1
      local L = vx * vx + vy * vy
      local t = L > 0 and (wx * vx + wy * vy) / L or 0
      if t < 0 then t = 0 elseif t > 1 then t = 1 end
      local dx, dy = wx - t * vx, wy - t * vy
      local d2 = dx * dx + dy * dy
      if d2 < best2 then
        best2 = d2
        if best2 < f2 then return math.sqrt(best2) end
      end
    end
  end
  return math.sqrt(best2)
end

-- Upper bound on the distance: nearest of every `step`-th vertex.
local function vertex_bound(B, x, y, step)
  local xs, ys, b = B.xs, B.ys, math.huge
  for i = 1, B.n, step do
    local dx, dy = x - xs[i], y - ys[i]
    local d2 = dx * dx + dy * dy
    if d2 < b then b = d2 end
  end
  return math.sqrt(b)
end

-- Epoch milliseconds to "YYYY-MM-DDTHH:MM:SSZ" (UTC, seconds truncated).
function M.iso_time(ms)
  local secs = ms // 1000
  local days, rem = secs // 86400, secs % 86400
  -- civil from days (Howard Hinnant)
  local z = days + 719468
  local era = z // 146097
  local doe = z - era * 146097
  local yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
  local y = yoe + era * 400
  local doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
  local mp = (5 * doy + 2) // 153
  local d = doy - (153 * mp + 2) // 5 + 1
  local m = mp < 10 and mp + 3 or mp - 9
  if m <= 2 then y = y + 1 end
  return string.format("%04d-%02d-%02dT%02d:%02d:%02dZ", y, m, d, rem // 3600, rem % 3600 // 60, rem % 60)
end

-- Value of `"field": <string>` in raw JSON text (last occurrence when `last`),
-- decoded with json.decode so escapes are honoured; nil when absent.
function M.raw_string(text, field, last)
  local pat = '"' .. field .. '"%s*:%s*"'
  local s, e = text:find(pat)
  if last then
    while s do
      local s2, e2 = text:find(pat, e + 1)
      if not s2 then break end
      s, e = s2, e2
    end
  end
  if not s then return nil end
  local i = e + 1
  while true do
    local j = text:find('["\\]', i)
    if not j then return nil end
    if text:sub(j, j) == "\\" then i = j + 2 else return json.decode(text:sub(e, j)) end
  end
end

-- Value of `"field": <number>` in raw JSON text.
function M.raw_number(text, field)
  local v = text:match('"' .. field .. '"%s*:%s*(%-?[%d%.eE+%-]+)')
  return v and tonumber(v)
end

-- Events (GeoJSON Point features) inside the plate: list of
-- {id, place, time_ms, mag, lon, lat, x, y}. Fields are read from each
-- feature's raw text (USGS layout: properties.mag/place/time, geometry
-- Point coordinates [lon, lat, depth], top-level id), which is far cheaper
-- than decoding every feature.
-- opts.offset resumes a walk; opts.stop() -> true ends it early. Returns the
-- events and, when stopped early, the offset to resume from.
function M.events_within(path, polys, opts)
  opts = opts or {}
  local out, stop = {}, opts.stop
  local _, next_off = M.stream_array(path, "features", function(t)
    if stop and stop() then return false end
    local c = t:find('"coordinates"', 1, true)
    local lon, lat
    if c then lon, lat = t:match('^"coordinates"%s*:%s*%[%s*([^,%]%s]+)%s*,%s*([^,%]%s]+)', c) end
    lon, lat = tonumber(lon), tonumber(lat)
    if lon and lat and M.within(polys, lon, lat) then
      local x, y = M.eqc(lon, lat)
      out[#out + 1] = { id = M.raw_string(t, "id", true), place = M.raw_string(t, "place"),
        time_ms = math.tointeger(M.raw_number(t, "time")) or M.raw_number(t, "time"),
        mag = M.raw_number(t, "mag"), lon = lon, lat = lat, x = x, y = y }
    end
  end, { raw = true, offset = opts.offset, window = opts.window })
  return out, next_off
end

-- The event farthest from the boundary set, with exact distance; prunes with a
-- vertex-subsample upper bound and early exit. Returns event, distance_m.
function M.farthest(events, B)
  local step = math.max(1, B.n // 64)
  for _, e in ipairs(events) do e.ub = vertex_bound(B, e.x, e.y, step) end
  table.sort(events, function(a, b) return a.ub > b.ub end)
  local best, bestd = nil, -1
  for _, e in ipairs(events) do
    if e.ub <= bestd then break end
    local d = M.distance(B, e.x, e.y, bestd > 0 and bestd or nil)
    if d > bestd then best, bestd = e, d end
  end
  return best, bestd
end

-- The whole task in one call: events inside plate `code` farthest from its
-- boundary. opts: plates, boundaries, events (paths), code (default "PA").
-- Returns the answer table {id, place, time, magnitude, latitude, longitude,
-- distance_km} and stats. On the device this is longer than one script run;
-- use M.run there.
local function answer_of(e, d)
  return {
    id = e.id, place = e.place, time = M.iso_time(e.time_ms), magnitude = e.mag,
    latitude = e.lat, longitude = e.lon,
    distance_km = tonumber(string.format("%.2f", d / 1000)),
  }
end

function M.solve(opts)
  opts = opts or {}
  local code = opts.code or "PA"
  local polys = M.load_plate(opts.plates, code)
  collectgarbage("collect")
  local B = M.load_boundaries(opts.boundaries, code)
  collectgarbage("collect")
  local ev = M.events_within(opts.events, polys)
  local e, d = M.farthest(ev, B)
  assert(e, "no event inside plate " .. code)
  return answer_of(e, d), { inside = #ev, boundary_vertices = B.n, boundary_lines = #B.lines }
end

-- Compact text intermediates in the work directory. Numbers are written with
-- 17 significant digits, which read back to the same doubles.
local function numline(tag, t, n)
  local o = { tag }
  for i = 1, n or #t do o[#o + 1] = string.format("%.17g", t[i]) end
  return table.concat(o, " ")
end

local function nums(line)
  local t = {}
  for v in line:gmatch("%S+") do t[#t + 1] = tonumber(v) end
  return t
end

-- polygons: "P" starts a polygon, "X ..."/"Y ..." give one ring's lon / lat
local function save_polys(path, polys)
  local o = {}
  for _, rings in ipairs(polys) do
    o[#o + 1] = "P"
    for _, r in ipairs(rings) do o[#o + 1] = numline("X", r[1]); o[#o + 1] = numline("Y", r[2]) end
  end
  storage.write(path, table.concat(o, "\n") .. "\n")
end

local function load_polys(path)
  local polys, xs = {}, nil
  for line in assert(storage.read(path), "no " .. path):gmatch("[^\n]+") do
    local tag = line:sub(1, 1)
    if tag == "P" then polys[#polys + 1] = {}
    elseif tag == "X" then xs = nums(line:sub(3))
    else local p = polys[#polys]; p[#p + 1] = { xs, nums(line:sub(3)) } end
  end
  return polys
end

-- boundary set: "X ...", "Y ..." (projected vertices), "L a1 b1 a2 b2 ..."
local function save_bnd(path, B)
  local l = {}
  for _, ln in ipairs(B.lines) do l[#l + 1] = ln[1]; l[#l + 1] = ln[2] end
  local o = { numline("X", B.xs), numline("Y", B.ys), "L " .. table.concat(l, " ") }
  storage.write(path, table.concat(o, "\n") .. "\n")
end

local function load_bnd(path)
  local B = {}
  for line in assert(storage.read(path), "no " .. path):gmatch("[^\n]+") do
    local tag, t = line:sub(1, 1), nums(line:sub(3))
    if tag == "X" then B.xs = t elseif tag == "Y" then B.ys = t
    else
      B.lines = {}
      for i = 1, #t, 2 do B.lines[#B.lines + 1] = { math.tointeger(t[i]), math.tointeger(t[i + 1]) } end
    end
  end
  B.n = #B.xs
  return B
end

-- The whole task, resumable across script runs (the device runs each script
-- for at most 30 s; streaming the 1.1 MB event file takes longer than that).
-- opts: plates, boundaries, events (paths), code (default "PA"), output
-- (answer file, written as JSON when done), state (default
-- /spiffs/work/plate-distance_state.json), budget_ms (default 20000, measured
-- on timer.now_ms), restart. Each call works until its budget is spent, saves
-- its progress and returns {done=false, stage, progress}; the call that
-- finishes returns {done=true, answer, stats} and writes `output`. Run the
-- same script again until done. A finished job returns at once unless its
-- output file is gone, which starts a fresh job.
function M.run(opts)
  opts = opts or {}
  local t0 = timer.now_ms()
  local budget = opts.budget_ms or 20000
  local function spent() return timer.now_ms() - t0 end
  local code = opts.code or "PA"
  local statep = opts.state or "/spiffs/work/plate-distance_state.json"
  local stem = statep:gsub("%.json$", "")
  local polyp, bndp, evp = stem .. "_plate.txt", stem .. "_bnd.txt", stem .. "_events.txt"
  local job = table.concat({ opts.plates, opts.boundaries, opts.events, code,
    storage.size(opts.events) or -1 }, "|")
  local st
  if not opts.restart and storage.exists(statep) then st = json.decode(storage.read(statep)) end
  if st and st.job ~= job then st = nil end
  if st and st.stage == "done" then
    if opts.output and not storage.exists(opts.output) then st = nil       -- output removed: a new job
    else return { done = true, answer = st.answer, stats = st.stats, runs = st.runs, note = "already complete" } end
  end
  st = st or { job = job, stage = "plate", runs = 0 }
  st.runs = st.runs + 1
  local function save() storage.write(statep, json.encode(st)) end
  local function pause(progress)
    save()
    return { done = false, stage = st.stage, runs = st.runs, progress = progress, ms = spent(),
             note = "run the same script again to continue" }
  end

  if st.stage == "plate" then
    save_polys(polyp, M.load_plate(opts.plates, code))
    collectgarbage("collect")
    st.stage = "boundaries"
    if spent() > 0.6 * budget then return pause("plate loaded") end
  end
  if st.stage == "boundaries" then
    local B = M.load_boundaries(opts.boundaries, code)
    save_bnd(bndp, B)
    st.boundary_vertices, st.boundary_lines = B.n, #B.lines
    B = nil
    collectgarbage("collect")
    st.stage = "events"; st.offset = nil; st.inside = 0
    storage.write(evp, "")
    if spent() > 0.8 * budget then return pause("boundaries loaded") end
  end
  if st.stage == "events" then
    local polys = load_polys(polyp)
    local ev, next_off = M.events_within(opts.events, polys, {
      offset = st.offset,
      stop = function() return spent() > budget end,
    })
    if #ev > 0 then
      local o = {}
      for k, e in ipairs(ev) do
        o[k] = json.encode({ e.id, e.place, e.time_ms, e.mag, e.lon, e.lat })
      end
      storage.append(evp, table.concat(o, "\n") .. "\n")
    end
    st.inside = st.inside + #ev
    if next_off then
      st.offset = next_off
      return pause(string.format("events: %d of %d bytes, %d inside", next_off, storage.size(opts.events), st.inside))
    end
    st.stage = "farthest"
    polys, ev = nil, nil
    collectgarbage("collect")
    if spent() > budget then return pause("events done") end
  end
  -- farthest: every event inside the plate against the boundary set
  local B = load_bnd(bndp)
  local ev = {}
  for line in (storage.read(evp) or ""):gmatch("[^\n]+") do
    local r = json.decode(line)
    local x, y = M.eqc(r[5], r[6])
    ev[#ev + 1] = { id = r[1], place = r[2], time_ms = r[3], mag = r[4], lon = r[5], lat = r[6], x = x, y = y }
  end
  local e, d = M.farthest(ev, B)
  assert(e, "no event inside plate " .. code)
  local ans = answer_of(e, d)
  if opts.output then storage.write(opts.output, json.encode(ans)) end
  st.stage, st.answer, st.offset = "done", ans, nil
  st.stats = { inside = #ev, boundary_vertices = B.n, boundary_lines = #B.lines }
  save()
  return { done = true, answer = ans, stats = st.stats, runs = st.runs, ms = spent() }
end

return M
