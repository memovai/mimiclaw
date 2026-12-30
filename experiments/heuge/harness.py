"""Run a JSONL stream through MimiClaw's USB CLI or the identical host engine."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]


class Harness:
    def __init__(self, port=None, host=ROOT / "build/heuge/host"):
        self.device = self.process = None
        if port:
            sys.path.insert(0, str(ROOT / "experiments/scripts"))
            from mimi_serial import Device
            self.device = Device(port)
        else:
            self.process = subprocess.Popen([host], stdin=subprocess.PIPE,
                                            stdout=subprocess.PIPE, text=True)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        if self.device:
            self.device.close()
        else:
            self.process.stdin.close()
            self.process.stdout.close()
            self.process.wait()

    def request(self, req):
        if not isinstance(req, dict):
            return {"error": "invalid_request"}
        if req.get("op") == "list":
            command = "heuge list"
        elif req.get("op") in ("observe", "forget"):
            task = req.get("task")
            if not isinstance(task, str) or not re.fullmatch("[a-z][a-z0-9_-]{0,15}", task):
                return {"error": "invalid_task"}
            command = "heuge " + req["op"] + " " + task
            if req["op"] == "observe":
                sample = req.get("sample")
                if not isinstance(sample, str) or not re.fullmatch("[a-fA-F0-9]{2}0[01]", sample):
                    return {"error": "invalid_observation"}
                command += " " + sample
        elif req.get("op") in ("fit", "build"):
            parts = [req.get("train"), req.get("valid")]
            if not all(isinstance(v, str) and re.fullmatch(r"(?:[a-fA-F0-9]{2}0[01]){1,256}", v)
                       for v in parts):
                return {"error": "invalid_samples"}
            command = "heuge " + req["op"] + " " + " ".join(parts)
        elif req.get("op") in ("rollback", "status", "history"):
            command = "heuge " + req["op"]
        elif req.get("op") in ("approve", "reject"):
            params = req.get("params")
            if not isinstance(params, str) or not re.fullmatch("[0-9a-f]{4}(?:[0-9a-f]{2})?", params):
                return {"error": "invalid_params"}
            command = "heuge " + req["op"] + " " + params
            if req["op"] == "approve":
                holdout = req.get("holdout")
                if not isinstance(holdout, str) or not re.fullmatch("(?:[a-fA-F0-9]{2}0[01]){2,256}", holdout):
                    return {"error": "invalid_samples"}
                command += " " + holdout
        elif req.get("op") == "stage":
            blob = req.get("package")
            if not isinstance(blob, str) or not re.fullmatch("[a-fA-F0-9]{1964}", blob):
                return {"error": "invalid_package"}
            command = "heuge stage " + blob
        elif req.get("op") == "discard":
            command = "heuge discard"
        elif req.get("op") in ("run", "trial"):
            name, data = req.get("model"), req.get("input")
            if not (isinstance(name, str) and re.fullmatch("[a-z][a-z0-9_-]{0,31}", name)
                    and isinstance(data, str) and re.fullmatch("[0-9a-fA-F]{2,2048}", data)
                    and len(data) % 2 == 0):
                return {"error": "invalid_input"}
            command = f"heuge {req['op']} {name} {data}"
        else:
            return {"error": "invalid_request"}

        if self.device:
            # Stop at the response line, without an idle delay per sample.
            # Only validated tokens can reach the serial console.
            serial = self.device.ser
            serial.write((command + "\r").encode("ascii"))
            serial.flush()
            deadline = time.monotonic() + 10
            response = ""
            while time.monotonic() < deadline:
                response += serial.read_until(b"\n", 8192).decode(errors="replace")
                if "HEUGE {" in response and response.endswith("\n"):
                    break
                if len(response) > 65536:
                    break
            if not response.endswith("\n") or "HEUGE {" not in response:
                serial.close()
                raise TimeoutError("missing HEUGE response, reconnect before retrying")
        else:
            self.process.stdin.write(command + "\n")
            self.process.stdin.flush()
            response = self.process.stdout.readline()
        frames = [line.split("HEUGE ", 1)[1] for line in response.splitlines()
                  if "HEUGE {" in line]
        if len(frames) != 1:
            raise RuntimeError("expected one HEUGE reply, stopping to avoid stale results")
        reply = json.loads(frames[0])
        if "error" not in reply:
            if req["op"] == "list" and "models" not in reply:
                raise RuntimeError("expected model list")
            if req["op"] in ("run", "trial") and (
                    reply.get("model") != name or reply.get("trial", False) != (req["op"] == "trial")):
                raise RuntimeError("unexpected model or trial state")
            if req["op"] in ("stage", "discard") and reply.get("staged") != (req["op"] == "stage"):
                raise RuntimeError("unexpected staging state")
            if req["op"] == "build" and (reply.get("state") != "pending" or
                    reply.get("model") not in ("interval", "threshold")):
                raise RuntimeError("unexpected build response")
            if req["op"] == "fit" and reply.get("model") != "threshold":
                raise RuntimeError("unexpected fit response")
        return reply


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", help="USB serial port (default: host engine)")
    args = parser.parse_args()
    with Harness(args.port) as harness:
        for line in sys.stdin:
            try:
                req = json.loads(line)
            except ValueError:
                req = None
            reply = harness.request(req)
            if isinstance(req, dict) and "id" in req:
                reply["id"] = req["id"]
            print(json.dumps(reply, allow_nan=False), flush=True)
