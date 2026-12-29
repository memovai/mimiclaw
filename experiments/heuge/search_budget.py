"""Host feasibility study. Search packed linear heads on a fixed HOG extractor."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "heuge/models/mnist"))
from evaluate import SHA256
from train import features
from harness import Harness
from evaluate import encode


# Experimental host envelope. Digest detects corruption, not publisher identity.
HEADER = struct.Struct("<4sBBBBHHI16s")


def round_trip(codes, offsets, bits):
    rows, classes = codes.shape
    shifts = np.arange(bits - 1, -1, -1)
    planes = (codes.astype(int).reshape(-1, 1) >> shifts) & 1
    payload = np.packbits(planes).tobytes() + offsets.astype("<i2").tobytes()
    head = HEADER.pack(b"HGE0", 1, bits, classes, 8, rows, 392, len(payload), b"mnist-hog-v1")
    blob = head + hashlib.sha256(head + payload).digest() + payload

    tag, version, width, n, frac, dim, size, length, op = HEADER.unpack(blob[:32])
    if ((tag, version, n, dim, size, op.rstrip(b"\0")) !=
            (b"HGE0", 1, classes, rows, 392, b"mnist-hog-v1")
            or length != len(blob)-64
            or blob[32:64] != hashlib.sha256(blob[:32] + blob[64:]).digest()):
        raise ValueError("invalid envelope")
    count = dim * n
    raw = np.unpackbits(np.frombuffer(blob, np.uint8, offset=64))[:count*width]
    unsigned = raw.reshape(count, width) @ (1 << np.arange(width-1, -1, -1))
    sign = 1 << (width-1)
    recovered = ((unsigned ^ sign) - sign).reshape(dim, n)
    bias = np.frombuffer(blob, "<i2", count=n, offset=len(blob)-2*n)
    np.testing.assert_array_equal(recovered, codes)
    np.testing.assert_array_equal(bias, offsets)
    return recovered.astype(float), bias / (1 << frac), blob


def candidates(x, labels, valid, truth):
    # Ridge regression with unregularized intercept. Reuse the Gram matrix.
    y = np.eye(10)[labels]
    mean, prior = x.mean(0), y.mean(0)
    x = x - mean
    gram, rhs = x.T @ x, x.T @ (y - prior)
    for reg in (.1, 1., 10.):
        weights = np.linalg.solve(gram + reg * np.eye(200), rhs)
        bias = prior - mean @ weights
        # A shared score shift preserves the argmax before quantization.
        # Store nine differences and reconstruct the reference class as zero.
        for ref in (None, 0):
            if ref is None:
                w, b = weights, bias
            else:
                w = weights[:, 1:] - weights[:, :1]
                b = bias[1:] - bias[0]
            yield from quantize(w, b, reg, ref, valid, truth)


def quantize(weights, bias, reg, ref, valid, truth):
    for bits in (2, 3, 4, 6, 8):
        bound = 2**(bits - 1) - 1
        for clip in (.35, .6, 1.):
            scale = bound / (np.abs(weights).max() * clip)
            codes = np.clip(np.rint(weights * scale), -bound, bound)
            # Common scale cancels in argmax. Signed Q8 biases.
            offsets = np.rint(256 * scale * bias)
            if np.abs(offsets).max() > 32767:
                continue
            decoded, intercept, blob = round_trip(codes, offsets, bits)
            scores = valid @ decoded + intercept
            if ref is not None:
                scores = np.column_stack([np.zeros(len(valid)), scores])
            pred = scores.argmax(axis=1)
            yield dict(reference=ref, bits=bits, clip=clip, ridge=reg,
                       parameter_bytes=len(blob)-64, package_bytes=len(blob),
                       correct=int(np.sum(pred == truth)), total=len(truth)), blob, pred


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("archive", type=Path)
    parser.add_argument("--export", type=Path, help="write the best compatible 982-byte HGE0 package")
    parser.add_argument("--replay", action="store_true", help="compare all validation predictions to Lua")
    parser.add_argument("--port", help="replay on a board instead of the host")
    args = parser.parse_args()
    if hashlib.sha256(args.archive.read_bytes()).hexdigest() != SHA256:
        parser.error("expected canonical Keras MNIST archive")
    with np.load(args.archive) as data:
        images, y = data["x_train"], data["y_train"]
        x = features(images)
    results = list(candidates(x[:50000], y[:50000], x[50000:], y[50000:]))
    trials = [r for r, _, _ in results]
    if args.export or args.replay:
        _, package, expected = max((row for row in results if row[0]["package_bytes"] == 982),
                                   key=lambda row: row[0]["correct"])
        if args.replay:
            with Harness(args.port) as runner:
                reply = runner.request({"op": "stage", "package": package.hex()})
                if not reply.get("staged"):
                    raise RuntimeError(reply)
                try:
                    for i, image in enumerate(images[50000:]):
                        reply = runner.request({"op": "trial", "model": "mnist", "input": encode(image)})
                        if reply.get("value") != expected[i]:
                            raise RuntimeError(f"prediction mismatch at {i}: {reply}")
                    print(f"Matched all {len(expected)} Lua predictions", file=sys.stderr)
                finally:
                    runner.request({"op": "discard"})
        if args.export:
            args.export.write_bytes(package)
    best = [max((r for r in trials if r["parameter_bytes"] == size),
                key=lambda r: r["correct"])
            for size in sorted({r["parameter_bytes"] for r in trials})]
    print(json.dumps(dict(trials=len(trials), validation=best), indent=2))
