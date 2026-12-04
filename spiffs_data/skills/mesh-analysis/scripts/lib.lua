-- mesh-analysis: binary STL parsing with per-triangle attribute words,
-- connected components by shared (quantized) vertices, signed-tetrahedron
-- volume per component, and a density-table lookup for mass. Pure Lua; the
-- caller reads the file (storage.read returns the raw bytes).
local M = {}

-- Parse a binary STL string. Returns {header, count, tris}, where tris[i] =
-- {x1,y1,z1, x2,y2,z2, x3,y3,z3, attr}. Raises if the size does not match
-- 84 + 50*count (not a binary STL).
function M.parse_binary(data)
  assert(type(data) == "string" and #data >= 84, "parse_binary: need the file bytes")
  local count = string.unpack("<I4", data, 81)
  assert(#data == 84 + 50 * count,
    string.format("parse_binary: size %d does not match 84+50*%d (ASCII STL?)", #data, count))
  local tris, pos = {}, 85
  for i = 1, count do
    -- skip the 12-byte normal, read 9 vertex floats and the 2-byte attribute
    local x1, y1, z1, x2, y2, z2, x3, y3, z3, attr = string.unpack("<fffffffffI2", data, pos + 12)
    tris[i] = { x1, y1, z1, x2, y2, z2, x3, y3, z3, attr }
    pos = pos + 50
  end
  return { header = data:sub(1, 80), count = count, tris = tris }
end

-- Parse ASCII STL text (no attributes: attr = 0).
function M.parse_ascii(text)
  local tris, cur = {}, {}
  for line in (text .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    local a, b, c = line:match("^%s*vertex%s+(%S+)%s+(%S+)%s+(%S+)")
    if a then
      cur[#cur + 1] = tonumber(a); cur[#cur + 1] = tonumber(b); cur[#cur + 1] = tonumber(c)
    elseif line:match("^%s*endfacet") then
      if #cur == 9 then cur[10] = 0; tris[#tris + 1] = cur end
      cur = {}
    end
  end
  return { count = #tris, tris = tris }
end

-- Parse either form: binary when the size matches, otherwise ASCII.
function M.parse(data)
  if #data >= 84 then
    local count = string.unpack("<I4", data, 81)
    if #data == 84 + 50 * count then return M.parse_binary(data) end
  end
  return M.parse_ascii(data)
end

-- Vertex key rounded to `digits` decimals (default 5); -0 folds onto 0 so
-- that the key behaves like a rounded-number tuple.
local function q1(x, fmt)
  local s = string.format(fmt, x)
  if s:match("^%-0%.0+$") then s = s:sub(2) end
  return s
end
local function qkey(x, y, z, fmt)
  return q1(x, fmt) .. "," .. q1(y, fmt) .. "," .. q1(z, fmt)
end

-- Connected components: triangles are connected when they share a vertex
-- (after rounding). Returns an array of arrays of triangle indices, in order
-- of first appearance.
function M.components(mesh, digits)
  digits = digits or 5
  local fmt = "%." .. digits .. "f"
  local tris = mesh.tris
  local vmap = {}
  local tkeys = {}
  for i = 1, #tris do
    local t = tris[i]
    local ks = {}
    for v = 0, 2 do
      local k = qkey(t[3 * v + 1], t[3 * v + 2], t[3 * v + 3], fmt)
      ks[v + 1] = k
      local l = vmap[k]; if not l then l = {}; vmap[k] = l end
      l[#l + 1] = i
    end
    tkeys[i] = ks
  end
  local seen, comps = {}, {}
  for i = 1, #tris do
    if not seen[i] then
      seen[i] = true
      local q, head, comp = { i }, 1, {}
      while head <= #q do
        local cur = q[head]; head = head + 1
        comp[#comp + 1] = cur
        for _, k in ipairs(tkeys[cur]) do
          for _, n in ipairs(vmap[k]) do
            if not seen[n] then seen[n] = true; q[#q + 1] = n end
          end
        end
      end
      comps[#comps + 1] = comp
    end
  end
  return comps
end

-- Enclosed volume of a set of triangles (indices into mesh.tris, or all when
-- nil): |sum v1 . (v2 x v3)| / 6, in the STL's coordinate units cubed.
function M.volume(mesh, idx)
  local tris, s = mesh.tris, 0.0
  local n = idx and #idx or #tris
  for j = 1, n do
    local t = tris[idx and idx[j] or j]
    local ax, ay, az, bx, by, bz, cx, cy, cz = t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9]
    s = s + ax * (by * cz - bz * cy) + ay * (bz * cx - bx * cz) + az * (bx * cy - by * cx)
  end
  return math.abs(s) / 6.0
end

-- Largest component by volume. Returns {volume, material_id (attribute of the
-- component's first triangle), triangles, total_components, components =
-- {{volume, material_id, triangles}, ...} sorted by volume descending}.
function M.largest_component(mesh, digits)
  local comps = M.components(mesh, digits)
  local list = {}
  for _, c in ipairs(comps) do
    list[#list + 1] = { volume = M.volume(mesh, c), material_id = mesh.tris[c[1]][10], triangles = #c }
  end
  table.sort(list, function(a, b) return a.volume > b.volume end)
  local top = list[1] or { volume = 0.0, material_id = 0, triangles = 0 }
  return { volume = top.volume, material_id = top.material_id, triangles = top.triangles,
           total_components = #list, components = list }
end

-- Parse a Markdown table of materials into {[id] = density}. Finds the header
-- columns whose names contain "id" and "density" (case-insensitive); strips
-- ** and other markup from the cells.
function M.parse_density_table(md)
  local idc, dc, out = nil, nil, {}
  for line in (md .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    if line:match("^%s*|") then
      local cells = {}
      for c in line:gmatch("|([^|]*)") do cells[#cells + 1] = c:gsub("[%*`]", ""):match("^%s*(.-)%s*$") end
      if not idc then
        for i, c in ipairs(cells) do
          local l = c:lower()
          if not idc and l:find("id") then idc = i end
          if not dc and l:find("densit") then dc = i end
        end
        if not (idc and dc) then idc, dc = nil, nil end
      elseif not cells[idc]:match("^:?%-+:?$") then
        local id, d = tonumber(cells[idc]), tonumber((cells[dc] or ""):match("[-%d%.eE+]+"))
        if id and d then out[math.tointeger(id) or id] = d end
      end
    end
  end
  return out
end

-- Whole method: parse the STL, take the largest component, look up its
-- density, mass = volume * density * scale^3 (opts.unit_scale converts
-- coordinate units to the density table's length unit; default 1, i.e. the
-- coordinates are already in the table's unit, e.g. cm with g/cm^3).
function M.mass_report(stl_bytes, table_md, opts)
  opts = opts or {}
  local mesh = M.parse(stl_bytes)
  local r = M.largest_component(mesh, opts.digits)
  local dens = M.parse_density_table(table_md)
  local d = dens[r.material_id]
  assert(d, "no density for material id " .. tostring(r.material_id))
  local s = opts.unit_scale or 1
  local mass = r.volume * s * s * s * d
  return { main_part_mass = mass, material_id = r.material_id },
         { volume = r.volume, density = d, total_components = r.total_components, triangles = r.triangles }
end

return M
