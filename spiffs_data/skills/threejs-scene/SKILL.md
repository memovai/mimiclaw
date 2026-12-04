---
name: threejs-scene
description: Load a three.js scene module (JavaScript that builds an Object3D tree, e.g. `export function createScene()`) without a JavaScript engine, bake world transforms into the primitive meshes, and export Wavefront OBJ - whole scene, per mesh, or per part (named THREE.Group). Large exports are resumable: run the same script again until it returns done = true.
---

# three.js scene -> OBJ

The device has no JavaScript engine, so this library evaluates the scene
module itself: a JavaScript subset interpreter plus a three.js runtime written
from the three.js sources (Vector3, Euler, Quaternion, Matrix4, Object3D,
Group, Mesh, InstancedMesh, and the primitive geometries). Geometry is
generated in three.js vertex/triangle order and stored as float32 like a
three.js BufferAttribute, so exported vertices match a three.js export.

Scene-graph rules (as the three.js export workflow uses them):
- world transform of a mesh = `parent.matrixWorld * matrix`, with
  `matrix = compose(position, quaternion, scale)`; geometry-level calls
  (`geometry.rotateZ/translate/scale/applyMatrix4/center`) are applied to the
  vertices first, in call order;
- an InstancedMesh contributes one copy per instance:
  `matrixWorld * instanceMatrix(i)`;
- Blender Z-up = rotate -90 degrees about X after baking (`axis = "zup"`);
- parts/links = named `THREE.Group` nodes at any depth; each mesh belongs to
  its nearest named Group ancestor; nested named groups are separate parts;
  parts without meshes are skipped; names are sorted.

## Library
- `local T = skill.load("threejs-scene")`
- `T.export_file(src_path, out_path, opts)` -> `{done, meshes, vertices,
  faces, next, total, elapsed_ms}`: the whole scene of a module file in one
  OBJ, world transforms baked (every instance of an InstancedMesh).
  `opts.axis = "zup"` for Blender Z-up; `opts.indexed` (default true; false
  writes three vertices per triangle, like `toNonIndexed()`). **Resumable.**
- `T.export_parts(src_path, opts)` -> `{done, files_written, next,
  total_meshes, parts_done, total_parts, parts, elapsed_ms}`: each mesh to
  `<parts_dir>/<part>/<mesh name>.obj` and each part's meshes merged to
  `<links_dir>/<part>.obj` (defaults `/spiffs/output/part_meshes`,
  `/spiffs/output/links`; unnamed meshes are `mesh_<n>`). Expanded
  triangles by default (`opts.indexed = true` for indexed); `opts.axis` as
  above. **Resumable.**
- Resumable means: one run writes until its budget is spent
  (`opts.budget_ms`, default 20000, counted from `opts.t_start`, which the
  script sets to `timer.now_ms()` on its first line), saves its position in
  `/spiffs/work/threejs-scene/` and returns `done = false`. **Run the same
  script again, unchanged, until it returns `done = true`** (a large scene
  takes several runs on this MCU; each run continues where the last one
  stopped). The scene module is interpreted only in the first run and
  cached; later runs start writing at once. A finished export returns
  `done = true` immediately. It starts over by itself when the source or the
  options change or an output file it wrote is missing; `opts.restart =
  true` forces that. Leave `/spiffs/work/` alone between runs.
- Lower level (one run, scene in memory):
  `T.load_scene(src, opts)` -> `root, entry`: runs the module source (a
  string, e.g. `storage.read("/spiffs/data/object.js")`), calls
  `opts.entry` or `createScene` (else the default export / first exported
  function returning an Object3D) and updates world matrices.
  `T.meshes(root)` -> every Mesh / InstancedMesh (traversal order).
  `T.parts(root, opts)` -> sorted `{ {name=, group=, meshes={...}}, ... }`
  (`opts.include_root = false` drops the root group).
  `T.tree(root)` -> nested `{name, type, geometry, children}` summary.
  `T.export_obj(path, meshes, opts)` -> `{vertices, faces}` in one go (small
  scenes only; use `T.export_file` on the device).
  `T.export_parts(root, opts)` also accepts a loaded root (no cache).
  `T.bake(mesh, opts, i)` -> packed float32 vertices of instance `i`,
  `T.positions(geometry, matrices)` -> flat float32 vertex array,
  `T.faces(geometry, emit)` streams triangles `emit(a, b, c)` (0-based),
  `T.obj_writer(path, opts)` streams an OBJ, `T.world(obj)` -> world matrix
  (16 numbers, column-major), `T.build(geometry)` -> flat vertex list.

## Example: whole object, Blender Z-up (run until done)
```lua
local t0 = timer.now_ms()
local T = skill.load("threejs-scene")
return T.export_file("/spiffs/data/object.js", "/spiffs/output/object.obj",
                     { axis = "zup", t_start = t0 })
```

## Example: per-part and per-mesh OBJ files (run until done)
```lua
local t0 = timer.now_ms()
local T = skill.load("threejs-scene")
return T.export_parts("/spiffs/data/object.js", {
  parts_dir = "/spiffs/output/part_meshes",
  links_dir = "/spiffs/output/links",
  t_start = t0 })
```
Set `timeout_ms = 30000` on `lua_run_script`. Every run stops by itself
after about 20 s and returns `done`, `next` and the totals; if `done` is
false, call `lua_run_script` again with the same script. A 7-mesh object
(~5000 vertices) takes one or two runs; a scene of ~140 meshes that writes
2.5 MB of OBJ takes about six. Do not edit the script between runs and do
not write the output files yourself.

## Supported input
JavaScript: `import`/`export`, `const/let/var` (with destructuring),
functions, arrows, default/rest parameters, `for`/`for...of`/`for...in`,
`while`, `do`, `if`, `switch`, `try`, ternaries, template literals, spread,
arrays and objects with the usual methods, `Math`, `Number`, `Array.from`,
`Object.keys/values/entries/assign`. No classes, generators, regex, async.
three.js: Object3D, Group, Scene, Mesh, InstancedMesh (setMatrixAt /
getMatrixAt), Vector2/3, Euler (all orders), Quaternion, Matrix4, Box3,
BufferGeometry (setAttribute/setIndex/setFromPoints), Box, Cylinder, Cone,
Sphere, Torus, Plane, Circle, Ring and Lathe geometries; materials, colours,
lights and cameras are accepted and ignored. Capsule, Tube, Extrude, Shape,
TorusKnot, polyhedra and text geometries raise a clear error.

## Origin
packaged
