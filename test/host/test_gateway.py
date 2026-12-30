"""Loopback tests. CI never calls a CLI, cloud account or model daemon."""
import http.client
import json
import secrets
import sys
import threading

from gateway import Gateway, chat
from harness import Harness

token = secrets.token_urlsafe(32)
calls = []


def decide(backend, prompt, model):
    calls.append(backend)
    assert token not in prompt and "available" in prompt
    return dict(kind="heuge_fit", text="", train="0000ff01", valid="1200ee01",
                model="", input="", task="", sample="")


def post(path, payload, password=token):
    conn = http.client.HTTPConnection(*server.server_address, timeout=3)
    try:
        conn.request("POST", "/v1/" + path, json.dumps(payload), {
            "Content-Type": "application/json", "Authorization": "Bearer " + password})
        r = conn.getresponse()
        return r.status, json.loads(r.read())
    finally:
        conn.close()


with Harness(host=sys.argv[1]) as runner:
    try:
        Gateway(("0.0.0.0", 0), token, runner)
        raise AssertionError("plaintext non-loopback listener")
    except ValueError:
        pass
    with Gateway(("127.0.0.1", 0), token, runner, "codex", generate=decide) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            assert post("heuge/list", {}, "invalid")[0] == 401
            assert post("heuge/stage", {})[0] == 404
            assert post("heuge/list", {"op": "stage"})[1]["models"]
            assert post("heuge/fit", {"train": "bad"})[0] == 400
            samples = {"train": "0000ff01", "valid": "1200ee01"}
            for op in ("forget", "history", "approve", "reject", "rollback", "status"):
                assert post("heuge/" + op, {})[0] == 404
            event = dict(task="temp", sample="1000")
            assert post("heuge/observe", event)[1]["samples"] == 1
            assert post("heuge/observe", dict(event, task="x\nrestart"))[0] == 400
            status, proposal = post("heuge/build", dict(samples, op="approve"))
            assert status == 200 and proposal["state"] == "pending"
            assert not runner.request(dict(op="status"))["active"]
            status, fit = post("heuge/fit", samples)
            assert status == 200 and fit["params"] == "8000"
            status, result = post("heuge/run", {"model": "threshold", "input": fit["params"] + "c8"})
            assert status == 200 and result["value"] == 1
            assert not calls
            request = dict(model="codex-local", messages=[dict(role="user", content="Fit")],
                           tools=[dict(type="function", function=dict(name="heuge_fit"))])
            assert post("chat/completions", request, "wrong")[0] == 401
            assert post("chat/completions", dict(request, model="other"))[0] == 400
            assert not calls
            status, response = post("chat/completions", request)
            assert status == 200
            choice = response["choices"][0]
            fn = choice["message"]["tool_calls"][0]["function"]
            assert fn["name"] == "heuge_fit" and json.loads(fn["arguments"]) == samples
            assert choice["finish_reason"] == "tool_calls"
            assert post("chat/completions", dict(request, tools=[]))[0] == 502
            assert post("chat/completions", dict(request, tool_choice="none"))[0] == 502
            for backend in ("claude", "ollama"):
                chat(dict(request, model=backend + "-local"), backend, "local-test", decide)
            assert calls == ["codex"] * 3 + ["claude", "ollama"]
            request["tools"][0]["function"]["name"] = "heuge_build"
            def propose(*args):
                return dict(decide(*args), kind="heuge_build")
            response = chat(request, "codex", None, propose)
            fn = response["choices"][0]["message"]["tool_calls"][0]["function"]
            assert fn["name"] == "heuge_build" and json.loads(fn["arguments"]) == samples
            request["tools"][0]["function"]["name"] = "heuge_observe"
            def observe(*args):
                return dict(decide(*args), kind="heuge_observe", **event)
            response = chat(request, "codex", None, observe)
            fn = response["choices"][0]["message"]["tool_calls"][0]["function"]
            assert fn["name"] == "heuge_observe" and json.loads(fn["arguments"]) == event
        finally:
            server.shutdown()
            thread.join()
print("Heuge offline HTTP and allowlisted chat gateway: PASS")
