"""threejs-structure-parser on the device.

The task gives a three.js scene module (/root/data/object.js) and asks for its
part structure as OBJ files: /root/output/part_meshes/<part>/<mesh>.obj for
every primitive mesh and /root/output/links/<part>.obj for every part (named
THREE.Group) with its meshes merged. The device has no JavaScript engine, so
the luaskill arm ships `threejs-scene` (a Lua interpreter for the scene
module's JavaScript subset, a three.js runtime with the primitive geometry
generators, part partitioning by nearest named group, and a resumable
streamed OBJ exporter). The output is about 2 MB of OBJ text, so the export
may need more than one script run; the library records its progress and
continues where it stopped.

Verifier adaptation: the task's test.sh generates the ground truth with node
and three.js (the image pins three@0.170.0) just before pytest runs. The
harness runs pytest only, so verifier_env() performs that same step on the
host with the task's own verifier/gen_ground_truth.mjs, /root/ remapped to the
workspace, three@0.170.0 under ~/.cache/sb-three. Nothing from the ground
truth reaches the device.
"""
import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _threejs_gt import ground_truth  # noqa: E402

TASK = "threejs-structure-parser"
SPEC = dict(roots=["/root/"], out_dirs=["output/"],
            note="7.4 KB three.js scene module; part_meshes/<part>/<mesh>.obj and links/<part>.obj; verifier compares with a node/three.js export by Chamfer distance")
LIBS = ["threejs-scene"]
THREE_VERSION = "0.170.0"


def verifier_env(workspace):
    ground_truth(TASK, workspace, THREE_VERSION)
    return {}
