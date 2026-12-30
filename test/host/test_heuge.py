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

    def build(train, valid):
        return runner.request(dict(op="build", train=train, valid=valid))

    def approve(params, holdout):
        return runner.request(dict(op="approve", params=params, holdout=holdout))

    assert run("active", "80")["error"] == "no_active"
    assert build("0000ff01", "ff010000")["error"] == "reused_split"
    assert build("0000ff01", "0001ff00")["error"] == "no_fit"
    proposal = build("00008001ff00", "10007001ef00")
    assert proposal == dict(state="pending", model="interval", params="40c000", trials=6,
                            classes=[2, 1], threshold=[1, 1], interval=[2, 1])
    assert build("00008001ff00", "10007001ef00") == proposal
    assert build("0000ff01", "1200ee01")["error"] == "review_pending"
    assert approve("8000", "2000df01")["error"] == "stale_candidate"
    assert approve("40c000", "ef0070011000")["error"] == "reused_split"
    assert run("active", "80")["error"] == "no_active"
    assert approve("40c000", "20009001df00")["active"] == "40c000"
    for x in range(256):
        assert run("active", f"{x:02x}")["value"] == int(64 <= x < 192)
    assert build("00018000ff01", "10017000ef01")["params"] == "40c001"
    assert run("interval", "40c00180")["value"] == 0
    assert not runner.request(dict(op="reject", params="40c001"))["pending"]
    assert build("0000ff01", "1200ee01")["params"] == "8000"
    # New rule passes both class majorities but regresses on the incumbent.
    assert approve("8000", "00001000ff009001")["error"] == "holdout_failed"
    assert run("active", "ff")["value"] == 0
    assert not runner.request(dict(op="rollback"))["active"]

    # Freeze a threshold after 12 observations, then compare on 8 future labels.
    events = "0000 ff01 1000 ef01 2000 df01 3000 cf01 4000 bf01 5000 af01 6000 9f01 7000 8f01 7100 8e01 7200 8d01".split()

    def log(task, sample):
        return runner.request(dict(op="observe", task=task, sample=sample))

    def history():
        return runner.request(dict(op="history"))["history"]

    assert log("x\nrestart", "0000")["error"] == "invalid_task"
    for name in ("temp", "light", "flow", "level"):
        assert log(name, events[0])["samples"] == 1
    assert log("overflow", "0000")["error"] == "history_full"
    for name in ("level", "flow"):
        runner.request(dict(op="forget", task=name))
    for i, event in enumerate(events[1:-1], 2):
        rec = log("temp", event)
        assert rec["samples"] == i and rec["state"] == ("shadow" if i >= 12 else "collecting")
    assert history()[1]["samples"] == 1
    assert not runner.request(dict(op="status"))["pending"]
    assert build("0000ff01", "1200ee01")["state"] == "pending"
    assert log("temp", events[-1])["error"] == "review_pending"
    runner.request(dict(op="reject", params="8000"))
    proposal = log("temp", events[-1])
    assert proposal["task"] == "temp" and proposal["shadow"] == proposal["shadow_classes"] == [4, 4]
    assert proposal == runner.request(dict(op="status"))["pending"]
    assert log("temp", "0000")["error"] == "review_pending"
    assert approve("8000", "".join(events[12:]))["error"] == "reused_split"
    assert approve("8000", "7f008001")["active"] == "8000"
    assert run("active", "80")["value"] == 1
    runner.request(dict(op="rollback"))
    for e in events[1:12]:
        log("light", e)
    for e in events[12:]:
        result = log("light", e[:3] + str(1-int(e[-1])))
    assert result["reason"] == "shadow_failed" and result["samples"] == 8
    assert not runner.request(dict(op="status"))["pending"]
    for e in events[:12]+events[:8]:
        result = log("repeat", e)
    assert result["reason"] == "reused_split"
    for e in events[:8]+["0000"]*4:
        result = log("unbalanced", e)
    assert result["state"] == "collecting" and result["samples"] == 8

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
