"""Fit a compact MNIST classifier. Only the training split enters the fit."""
from pathlib import Path
import sys

import numpy as np
from scipy.optimize import minimize
from scipy.special import softmax

SCRIPT = Path(__file__).with_name("model.lua")


def features(images):
    # Bilinear spatial votes into 5x5 cells. Axial and diagonal components
    # approximate unsigned magnitude with *signed* gradient orientation.
    w = np.maximum(0, 10 - abs(2*np.arange(1, 27)[:, None] - np.arange(7, 48, 10)))
    result = []
    for start in range(0, len(images), 512):
        p = images[start:start+512].astype(np.int16) // 16
        x = p[:, 1:-1, 2:] - p[:, 1:-1, :-2]
        y = p[:, 2:, 1:-1] - p[:, :-2, 1:-1]
        d = np.minimum(abs(x), abs(y))
        hist = []
        for i, value in enumerate([x, y, -x, -y]):
            axis = 5*np.maximum(0, value-d)
            diag = 7*d*(value > 0)*([y, -x, -y, x][i] > 0)
            for votes in (axis, diag):
                hist.append(w.T.astype(np.float32) @ votes @ w.astype(np.float32))
        h = np.stack(hist, axis=-1).reshape(len(p), 200)
        result.append(np.sqrt(h / np.maximum(1, h.sum(axis=1, keepdims=True))))
    return np.concatenate(result).astype(np.float64)


def fit(x, labels):
    x = np.column_stack([x, np.full(len(x), .1)])
    rows = np.arange(len(x))

    def objective(flat):
        weights = flat.reshape(201, 10)
        probs = softmax(x @ weights, axis=1)
        loss = -np.log(probs[rows, labels]).sum() + .005 * (flat @ flat)
        probs[rows, labels] -= 1
        return loss, (x.T @ probs).ravel() + .01 * flat

    opt = minimize(objective, np.zeros(2010), jac=True, method="L-BFGS-B",
                   options={"maxiter": 180})
    weights = opt.x.reshape(201, 10)
    scale = 45 / abs(weights[:-1]).max()
    return np.rint(weights[:-1].T*scale).astype(int), weights[-1]*scale*.1


if __name__ == "__main__":
    with np.load(sys.argv[1]) as data:
        weights, bias = fit(features(data["x_train"]), data["y_train"])
    # Printable signed bytes, separated by class. Lua long strings avoid escaping.
    lines = ["local weights = {"]
    for row in weights:
        text = bytes((row+79).astype(np.uint8)).decode("ascii")
        assert "]===]" not in text
        lines.append("    [===[" + text + "]===],")
    lines.append("}")
    lines.append("local bias = {" + ", ".join(f"{b:.6f}" for b in bias) + "}")
    marker = "-- End trained parameters"
    body = SCRIPT.read_text().split(marker, 1)[1]
    SCRIPT.write_text("\n".join(lines) + "\n" + marker + body)
