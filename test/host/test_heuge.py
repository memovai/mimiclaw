import hashlib
import struct
import sys
from harness import Harness


def run(name, pixels):
    return runner.request({"op": "run", "model": name, "input": pixels})


with Harness(host=sys.argv[1]) as runner:
    models = {m["model"]: m for m in runner.request({"op": "list"})["models"]}
    assert models["mnist"]["input_bytes"] == 392
    assert models["probe"]["version"] == 2
    assert run("unknown", "aa")["error"] == "unknown_model"
    assert run("mnist", "ff")["error"] == "invalid_input"
    assert run("mnist", "0"*784)["error"] == "model_error"
    for bad in ("gg", "00\nrestart", "0", None):
        assert run("probe", bad)["error"] == "invalid_input"
    for bad in ("ff", "fe", "fd"):
        assert run("probe", bad)["error"] == "model_error"
    assert run("probe", "12")["value"] == 36

    # Analytic shapes keep CI independent of external datasets.
    for digit, ink in enumerate([
        lambda x, y: .65 < (x-13.5)**2/49 + (y-13.5)**2/90 < 1.35,
        lambda x, y: 4 <= y <= 23 and 12 <= x <= 14,
    ]):
        pixels = "".join("f" if ink(x, y) else "0" for y in range(28) for x in range(28))
        r = run("mnist", pixels)
        assert r["value"] == digit and r["margin"] > 0
        assert 0 < r["peak_lua_bytes"] <= 128*1024

    def fit(train, valid):
        return runner.request({"op": "fit", "train": train, "valid": valid})

    assert fit("0000", "0000ff01")["error"] == "invalid_samples"
    assert fit("0000ff01", "0001ff00")["error"] == "no_fit"
    assert fit("0000ff01", "0000ff02")["error"] == "invalid_samples"
    assert fit("00000001", "0000ff01")["error"] == "no_fit"
    for train, valid, invert in [("0000ff01", "1200ee01", 0), ("0001ff00", "1201ee00", 1)]:
        model = fit(train, valid)
        assert model["correct"] == model["total"] == 2
        assert model["params"] == f"800{invert}"
        assert run("threshold", model["params"] + "7f")["value"] == invert
        assert run("threshold", model["params"] + "80")["value"] == 1-invert
    assert run("threshold", "800212")["error"] == "model_error"

    # A constant class-6 winner tests Q8 bias layout and trial isolation.
    head = struct.pack("<4sBBBBHHI16s", b"HGE0", 1, 4, 9, 8, 200, 392, 918, b"mnist-hog-v1")
    payload = bytes(900) + struct.pack("<9h", 0, 0, 0, 0, 0, 384, 0, 0, 0)
    package = head + hashlib.sha256(head + payload).digest() + payload
    trial = {"op": "trial", "model": "mnist", "input": pixels}
    assert runner.request(trial)["error"] == "no_trial"
    assert runner.request({"op": "stage", "package": package.hex()})["staged"]
    damaged = package[:-1] + b"\x01"
    assert runner.request({"op": "stage", "package": damaged.hex()})["error"] == "invalid_package"
    result = runner.request(trial)
    assert result["value"] == 6 and result["margin"] == 1.5
    assert run("mnist", pixels)["value"] == 1
    assert not runner.request({"op": "discard"})["staged"]
    assert runner.request(trial)["error"] == "no_trial"
print("Heuge discovery, model isolation, limits, recovery and digit inference: PASS")

# Simulate an echoed USB command, an unrelated log and a split response.
class Serial:
    def __init__(self):
        self.lines = iter([b"mimi> heuge run probe 12\r\n", b"I (123) wifi\n",
                           b'HEUGE {"model":"probe",', b'"value":36}\r\n'])

    def write(self, data):
        assert data == b"heuge run probe 12\r"

    def flush(self):
        pass

    def read_until(self, *args):
        return next(self.lines)


runner = Harness.__new__(Harness)
runner.device = type("Device", (), {"ser": Serial()})()
assert run("probe", "12")["value"] == 36
