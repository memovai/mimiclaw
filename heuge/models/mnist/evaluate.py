"""Score Lua predictions on the canonical MNIST test split."""
import argparse
import hashlib
import json
from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "experiments/heuge"))
from harness import Harness

SHA256 = "731c5ac602752760c8e48fbffcf8c3b850d9dc2a2aedcf2cc48468fc17b673d1"


def encode(image):
    return "".join(format(int(p) >> 4, "x") for p in image.flat)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("data", type=Path)
    parser.add_argument("--port")
    parser.add_argument("--package", type=Path, help="stage and score a compact HGE0 candidate")
    parser.add_argument("--limit", type=int, default=10000)
    args = parser.parse_args()
    if not 1 <= args.limit <= 10000 or hashlib.sha256(args.data.read_bytes()).hexdigest() != SHA256:
        parser.error("expected canonical mnist.npz and limit between 1 and 10000")
    with np.load(args.data) as data:
        x, y = data["x_test"][:args.limit], data["y_test"][:args.limit]
    matrix = np.zeros((10, 10), dtype=int)
    elapsed, peaks = [], []
    with Harness(args.port) as runner:
        model = next(m for m in runner.request({"op": "list"})["models"] if m["model"] == "mnist")
        if model["encoding"] != "gray4-28x28":
            raise ValueError("unexpected model encoding")
        if args.package:
            blob = args.package.read_bytes()
            result = runner.request({"op": "stage", "package": blob.hex()})
            if not result.get("staged"):
                raise RuntimeError(result)
            model["trial_package_bytes"] = len(blob)
            model["trial_sha256"] = hashlib.sha256(blob).hexdigest()
        try:
            for image, label in zip(x, y):
                result = runner.request({"op": "trial" if args.package else "run", "model": "mnist", "input": encode(image)})
                if result.get("value") not in range(10) or result["version"] != model["version"]:
                    raise RuntimeError(result)
                matrix[label, int(result["value"])] += 1
                elapsed.append(result["elapsed_us"])
                peaks.append(result["peak_lua_bytes"])
        finally:
            if args.package:
                runner.request({"op": "discard"})
    print(json.dumps(dict(backend="usb" if args.port else "host", model=model,
                          total=len(y), correct=int(matrix.trace()), accuracy=matrix.trace()/len(y),
                          median_us=float(np.median(elapsed)), p95_us=float(np.percentile(elapsed, 95)),
                          peak_lua_bytes=max(peaks), confusion=matrix.tolist()), indent=2))
