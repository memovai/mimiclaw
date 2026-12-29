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
