# Mesh Analysis

Process a (noisy) 3D scan STL in pure Lua: parse binary STL including the
2-byte per-triangle attribute word (often a material ID or colour), split the
mesh into connected components by shared vertices, keep the largest component
by volume (the main part; the rest is scanning debris), and compute its
volume and mass from a Markdown density table.

## Library
- `local G = skill.load("mesh-analysis")`
- `G.parse(bytes)` — binary STL when the size is 84 + 50*count, else ASCII
  (ASCII has no attributes: attr 0). Returns `{count, tris}`, each triangle
  `{x1,y1,z1,x2,y2,z2,x3,y3,z3,attr}`. `G.parse_binary` / `G.parse_ascii` force one.
- `G.components(mesh[, digits])` — arrays of triangle indices; triangles that
  share a vertex (coordinates rounded to `digits` decimals, default 5) are in
  one component.
- `G.volume(mesh[, indices])` — |sum v1·(v2×v3)|/6, in coordinate units cubed.
- `G.largest_component(mesh[, digits])` → `{volume, material_id, triangles,
  total_components, components}` (material id = attribute of the component's
  first triangle; `components` sorted by volume, descending).
- `G.parse_density_table(md)` → `{[id] = density}` from a Markdown table whose
  header has an "ID" column and a "Density" column (bold markup is stripped).
- `G.mass_report(stl_bytes, table_md[, opts])` → `{main_part_mass, material_id}`
  and details `{volume, density, total_components, triangles}`.
  mass = volume × density. The volume is in the STL's own units cubed; do not
  assume millimetres: if the coordinates are in the table's length unit (e.g. cm
  with g/cm³) multiply directly (the default). `opts.unit_scale` converts
  coordinate units to the table's unit (0.1 for mm coordinates with g/cm³).

## Example
```lua
local G = skill.load("mesh-analysis")
local stl = storage.read("/spiffs/scan_data.stl")
local md = storage.read("/spiffs/material_density_table.md")
local report, info = G.mass_report(stl, md)
storage.write("/spiffs/mass_report.json", json.encode(report))
return { report = report, info = info }
```
Files over 256 KB must be read in windows (`storage.read(path, offset, len)`)
and concatenated in chunks of whole 50-byte records; a mesh of more than about
10 000 triangles does not fit the 1 MB Lua heap.

## Origin
packaged
