---
name: plate-distance
description: Point events (earthquakes) inside a tectonic plate and their distance to the plate boundary, GeoPandas-style - point-in-polygon on EPSG:4326, planar distance in EPSG:4087 - with GeoJSON inputs of any size streamed.
---

# Plate Distance

Find which point events fall inside a plate polygon and how far each lies
from that plate's boundary, as the GeoPandas workflow does: `within` on the
lon/lat (EPSG:4326) geometry, then distances in the metric EPSG:4087 World
Equidistant Cylindrical projection (x = a*lon, y = a*lat in radians,
a = 6378137 m) from the point to the union of the boundary line strings.
Boundaries are those whose `Name` contains the plate code (the skill's
`Name.str.contains("PA")`). GeoJSON files larger than the 256 KB
`storage.read` cap are streamed in windows; each array element is handled
on its own.

## Library
- `local P = skill.load("plate-distance")`
- `P.run{plates=, boundaries=, events=, code="PA", output=}` - the whole
  task, **resumable**. Streaming the inputs takes longer than one 30 s
  script run on the device, so each call works for `budget_ms` (default
  20000, on the device clock), saves its progress in
  `/spiffs/work/plate-distance_state.json` (`state=` to change) and returns
  `{done=false, stage, progress}`. **Run the same script again
  (lua_run_script, timeout_ms 30000) until it returns `done = true`**:
  about 2 to 3 runs. The finishing call returns `{done=true, answer,
  stats}` and writes the answer as JSON to `output`. The answer is `{id,
  place, time, magnitude, latitude, longitude, distance_km}` (time as
  `YYYY-MM-DDTHH:MM:SSZ`, distance rounded to 2 decimals); stats are
  `{inside, boundary_vertices, boundary_lines}`. A finished job returns at
  once; if `output` is missing it starts over; `restart=true` starts over.
- `P.solve{plates=, boundaries=, events=, code=}` - the same in one call,
  returning `answer, stats`; too long for one run on the device.
- The pieces:
  - `P.load_plate(path, code[, field="Code"])` - polygons (lon/lat rings).
  - `P.load_boundaries(path, code[, {field="Name", match=fn}])` - boundary
    lines projected to EPSG:4087.
  - `P.events_within(path, polys[, {offset=, stop=fn}])` - USGS GeoJSON
    point features inside the polygons: `{id, place, time_ms, mag, lon,
    lat, x, y}` (and the offset to resume from when `stop()` ended it).
  - `P.farthest(events, B)` - the event with the largest distance to the
    boundary set, and that distance in metres.
  - `P.within(polys, lon, lat)`, `P.distance(B, x, y)`, `P.eqc(lon, lat)`,
    `P.iso_time(ms)`.
  - `P.stream_array(path, key, fn[, {filter=, raw=, window=, offset=}])` -
    iterate the elements of the JSON array under `"key"` in a file of any
    size; `fn` returning false stops, and the offset to resume from is
    returned.

## Example
```lua
local P = skill.load("plate-distance")
return P.run({
  plates = "/spiffs/PB2002_plates.json",
  boundaries = "/spiffs/PB2002_boundaries.json",
  events = "/spiffs/earthquakes_2024.json",
  code = "PA",
  output = "/spiffs/answer.json",
})   -- done=false: run this script again; done=true: answer.json written
```

## Origin
packaged
