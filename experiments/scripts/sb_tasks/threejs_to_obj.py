"""threejs-to-obj on the device.

The task gives a three.js scene module (/root/data/object.js) and asks for one
OBJ of the whole object in Blender Z-up space. The device has no JavaScript
engine, so the luaskill arm ships `threejs-scene`, a Lua library that
interprets the scene module (a JavaScript subset plus a three.js runtime and
the primitive geometry generators), bakes world transforms, expands
InstancedMesh instances, applies the -90 deg X axis conversion and streams the
OBJ to SPIFFS.

Verifier adaptation: the task's test.sh generates the ground truth with node
and three.js (the image pins three@0.175.0) just before pytest runs. The
harness runs pytest only, so verifier_env() performs that same step on the
host: it runs the task's own verifier/gen_ground_truth.mjs against the staged
input, with /root/ remapped to the workspace, using three@0.175.0 installed
under ~/.cache/sb-three. Nothing from the ground truth reaches the device.
"""
import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _threejs_gt import ground_truth  # noqa: E402

TASK = "threejs-to-obj"
SPEC = dict(roots=["/root/"], out_dirs=["output/"],
            note="5.6 KB three.js scene module; object.obj (Z-up); verifier compares vertices with a node/three.js export by Chamfer distance")
LIBS = ["threejs-scene"]
THREE_VERSION = "0.175.0"


def verifier_env(workspace):
    ground_truth(TASK, workspace, THREE_VERSION)
    return {}
