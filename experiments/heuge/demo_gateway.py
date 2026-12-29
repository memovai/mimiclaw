"""Exercise a running gateway with synthetic readings. No board required."""
import http.client
import json
import os
import sys


def post(path, payload):
    conn = http.client.HTTPConnection("127.0.0.1", int(os.getenv("MIMI_PORT_HTTP", "8787")), timeout=110)
    try:
        conn.request("POST", "/v1/" + path, json.dumps(payload),
                     {"Content-Type": "application/json",
                      "Authorization": "Bearer " + os.environ["MIMI_GATEWAY_TOKEN"]})
        response = conn.getresponse()
        result = json.loads(response.read())
        if response.status != 200:
            raise RuntimeError(result)
        return result
    finally:
        conn.close()


def demo(model):
    messages = [{"role": "user", "content":
                 "Use heuge_fit on train=0000ff01 and valid=1200ee01. Then call heuge_run "
                 "with the returned params and reading c8. Report the predicted class."}]
    for name, fields in [("heuge_fit", ("train", "valid")), ("heuge_run", ("model", "input")),
                         (None, ())]:
        tools = [] if not name else [{"type": "function", "function": {
            "name": name, "parameters": {"type": "object", "required": list(fields),
                                        "properties": {k: {"type": "string"} for k in fields}}}}]
        result = post("chat/completions", dict(model=model, messages=messages, tools=tools))
        message = result["choices"][0]["message"]
        if not name:
            print(message["content"])
            return
        calls = message.get("tool_calls", [])
        if len(calls) != 1 or calls[0]["function"]["name"] != name:
            raise RuntimeError("Expected " + name)
        call = calls[0]
        args = json.loads(call["function"]["arguments"])
        expected = ({"train": "0000ff01", "valid": "1200ee01"} if name == "heuge_fit"
                    else {"model": "threshold", "input": "8000c8"})
        if args != expected:
            raise RuntimeError("Model changed fixture inputs")
        output = post(name.replace("_", "/"), args)
        print(name, output, flush=True)
        if name == "heuge_run" and output["value"] != 1:
            raise RuntimeError("Unexpected prediction")
        messages.extend([message, {"role": "tool", "tool_call_id": call["id"],
                                   "content": json.dumps(output)}])


if __name__ == "__main__":
    demo(sys.argv[1] if len(sys.argv) > 1 else "codex-local")
