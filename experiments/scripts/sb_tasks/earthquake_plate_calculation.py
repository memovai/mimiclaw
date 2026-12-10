"""earthquake-plate-calculation: the 2024 M5+ earthquake inside the Pacific plate
farthest from the Pacific plate boundary.

Inputs are staged unchanged at the /spiffs root (earthquakes_2024.json 1.1 MB,
PB2002_plates.json 328 KB, PB2002_boundaries.json 226 KB); all three exceed or
approach the 256 KB storage.read cap, so the library streams them. The task says
"use GeoPandas projections": there is no GeoPandas on the device, so the library
implements what the skill prescribes -- shapely-style planar point-in-polygon on
EPSG:4326 and planar point-to-line distance in EPSG:4087 (World Equidistant
Cylindrical, x = a*lon, y = a*lat on the WGS84 semi-major axis) over the
boundaries whose Name contains "PA". Output: /spiffs/answer.json. Streaming the
events takes longer than one 30 s run on the device, so P.run checkpoints in
/spiffs/work/plate-distance_state.json and the model runs the same script again
until it returns done=true (2-3 runs)."""
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="1.1 MB + 328 KB + 226 KB GeoJSON streamed; answer.json; verifier compares id/place/time and distance within 0.01 km")
LIBS = ["plate-distance"]
