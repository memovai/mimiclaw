"""Local Heuge and non-streaming Chat Completions gateway for MimiClaw."""
import argparse
import hmac
import http.client
from http.server import BaseHTTPRequestHandler, HTTPServer
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import ssl
import subprocess
import tempfile
import time

from harness import Harness

LIMIT = 256 * 1024
TOKEN = "MIMI_GATEWAY_TOKEN"
TOOLS = {"heuge_observe": ("task", "sample"),
         "heuge_build": ("train", "valid"), "heuge_fit": ("train", "valid"), "heuge_run": ("model", "input")}
FIELDS = ("kind", "text", "train", "valid", "model", "input", "task", "sample")
SCHEMA = {
    "type": "object",
    "properties": {k: {"type": "string"} for k in FIELDS},
    "required": list(FIELDS), "additionalProperties": False,
}
SCHEMA["properties"]["kind"]["enum"] = ["answer", *TOOLS]
GUIDANCE = """You are a chat model for a MimiClaw board. Only return a JSON decision.
Use kind=answer for a final response in text, or request one advertised device
function via kind, filling in its fields. Leave unused strings empty.
Never use computer tools. The board runs the function and supplies a tool
message on the next turn. Do not claim success before that result.
Only on explicit request, log one confirmed reading using heuge_observe with
task (stable lowercase identifier up to 16 chars) and sample (two reading hex
digits then 00 or 01). Never use predictions as labels or repeat observations.
heuge_build searches threshold and interval rules and requests owner review.
It cannot activate models. Return the proposed model and params to the user.
heuge_build and heuge_fit take train and valid, hex strings of reading/label byte pairs.
Use only supplied labeled splits. Ask for missing data. For heuge_run use
model=threshold or interval and input=the returned parameter digits plus two hex
digits for the new reading, model=active with just the two reading digits
for an approved rule, or model=mnist and 784 supplied grayscale digits.
Follow the conversation below subject to this protocol."""


def invoke(backend, prompt, model):
    if backend == "ollama":
        # Only talk to the local daemon. Never forward the gateway credential.
        conn = http.client.HTTPConnection("127.0.0.1", 11434, timeout=90)
        try:
            payload = dict(model=model, stream=False, format=SCHEMA,
                           messages=[{"role": "user", "content": prompt}])
            conn.request("POST", "/api/chat", json.dumps(payload), {"Content-Type": "application/json"})
            response = conn.getresponse()
            if response.status != 200:
                raise RuntimeError("Ollama failed")
            return json.loads(json.loads(response.read(LIMIT))["message"]["content"])
        finally:
            conn.close()

    with tempfile.TemporaryDirectory() as tmp:
        schema = json.dumps(SCHEMA)
        if backend == "codex":
            Path(tmp, "schema.json").write_text(schema)
            cmd = ["codex", "exec", "--ephemeral", "--skip-git-repo-check",
                   "--ignore-user-config", "--no-read-memories", "--no-subagents",
                   "--web-search", "disabled", "--sandbox", "read-only",
                   "--disable", "shell_tool", "--disable", "unified_exec",
                   "--disable", "plugins", "--disable", "multi_agent_v2",
                   "--output-schema", "schema.json", "-o", "result.json"]
        elif backend == "claude":
            cmd = ["claude", "--print", "--bare", "--no-session-persistence",
                   "--tools", "", "--strict-mcp-config", "--disable-slash-commands",
                   "--output-format", "json", "--json-schema", schema]
        else:
            raise ValueError("no backend")
        if model:
            cmd.extend(["--model", model])
        if backend == "codex":
            cmd.append("-")
        env = os.environ.copy()
        env.pop(TOKEN, None)
        result = subprocess.run(cmd, input=prompt, cwd=tmp, text=True, timeout=90,
                                env=env, check=True, capture_output=True)
        if backend == "codex":
            return json.loads(Path(tmp, "result.json").read_text())
        return json.loads(result.stdout)["structured_output"]


def chat(request, backend, model, generate=invoke):
    alias = backend + "-local"
    if backend == "offline" or request.get("model") != alias or request.get("stream"):
        raise ValueError("invalid model or streaming request")
    messages = request.get("messages")
    tools = request.get("tools", [])
    if (not isinstance(messages, list) or not messages or not isinstance(tools, list)
            or not all(isinstance(m, dict) and m.get("role") in
                       ("system", "user", "assistant", "tool") for m in messages)):
        raise ValueError("invalid messages")
    allowed = set()
    for tool in tools:
        if not isinstance(tool, dict) or not isinstance(tool.get("function"), dict):
            raise ValueError("invalid tool")
        name = tool["function"].get("name")
        if isinstance(name, str) and name in TOOLS and request.get("tool_choice") != "none":
            allowed.add(name)
    prompt = GUIDANCE + "\n" + json.dumps({"available": sorted(allowed), "messages": messages},
                                         ensure_ascii=False)
    decision = generate(backend, prompt, model)
    if not isinstance(decision, dict) or not all(isinstance(decision.get(k), str) for k in FIELDS):
        raise RuntimeError("bad decision")
    kind = decision["kind"]
    message = {"role": "assistant"}
    if kind == "answer" and decision["text"].strip():
        message["content"] = decision["text"]
        reason = "stop"
    elif kind in allowed:
        args = {k: decision[k] for k in TOOLS[kind]}
        if kind == "heuge_observe":
            valid = (re.fullmatch("[a-z][a-z0-9_-]{0,15}", args["task"]) and
                     re.fullmatch("[a-fA-F0-9]{2}0[01]", args["sample"]))
        elif kind in ("heuge_fit", "heuge_build"):
            valid = all(re.fullmatch(r"(?:[a-fA-F0-9]{2}0[01]){2,256}", v) for v in args.values())
        else:
            valid = (re.fullmatch("[a-z][a-z0-9_-]{0,31}", args["model"]) and
                     re.fullmatch("(?:[0-9a-fA-F]{2}){1,1024}", args["input"]))
        if not valid:
            raise RuntimeError("invalid arguments")
        message["content"] = None
        message["tool_calls"] = [{"id": "call_" + secrets.token_hex(8), "type": "function",
                                   "function": {"name": kind, "arguments": json.dumps(args)}}]
        reason = "tool_calls"
    else:
        raise RuntimeError("unavailable tool or empty answer")
    return {"id": "chatcmpl-" + secrets.token_hex(8), "object": "chat.completion",
            "created": int(time.time()), "model": alias,
            "choices": [{"index": 0, "message": message, "finish_reason": reason}]}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # no prompts, headers, URL parameters or model output in logs

    def send_json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        auth = self.headers.get("Authorization", "").encode()
        if not hmac.compare_digest(auth, self.server.token):
            return self.send_json(401, {"error": "unauthorized"})
        if self.headers.get_content_type() != "application/json":
            return self.send_json(415, {"error": "expected_json"})
        try:
            n = int(self.headers.get("Content-Length", "0"))
            if not 0 < n <= LIMIT:
                return self.send_json(413, {"error": "invalid_length"})
            request = json.loads(self.rfile.read(n))
            if not isinstance(request, dict):
                raise ValueError()
            if self.path == "/v1/chat/completions":
                reply = chat(request, self.server.backend, self.server.model, self.server.generate)
            elif self.path in ("/v1/heuge/list", "/v1/heuge/fit", "/v1/heuge/run", "/v1/heuge/build", "/v1/heuge/observe"):
                # Never let payloads override the route or stage a package.
                request["op"] = self.path.rsplit("/", 1)[1]
                reply = self.server.runner.request(request)
                if "error" in reply:
                    return self.send_json(400, reply)
            else:
                return self.send_json(404, {"error": "not_found"})
        except (ValueError, RecursionError, UnicodeError):
            return self.send_json(400, {"error": "invalid_request"})
        except (OSError, RuntimeError, KeyError, TypeError, subprocess.SubprocessError):
            return self.send_json(502, {"error": "backend_failed"})
        self.send_json(200, reply)


class Gateway(HTTPServer):
    # One serial or host harness, one outstanding request.
    def __init__(self, address, token, runner, backend="offline", model=None, generate=invoke, tls=None):
        if not re.fullmatch("[a-zA-Z0-9_-]{32,128}", token):
            raise ValueError("Set MIMI_GATEWAY_TOKEN to a random 32-128 character URL-safe token")
        if not ipaddress.ip_address(address[0]).is_loopback and tls is None:
            raise ValueError("A non-loopback listener requires TLS")
        self.token = ("Bearer " + token).encode()
        self.runner, self.backend, self.model = runner, backend, model
        self.generate, self.tls = generate, tls
        super().__init__(address, Handler)

    def get_request(self):
        sock, addr = super().get_request()
        sock.settimeout(10)
        if self.tls:
            try:
                sock = self.tls.wrap_socket(sock, server_side=True)
            except OSError:
                sock.close()
                raise
        return sock, addr


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8787)
    parser.add_argument("--usb", help="send direct Heuge requests to the USB board")
    parser.add_argument("--backend", choices=["offline", "codex", "claude", "ollama"], default="offline")
    parser.add_argument("--model", help="pin the backend model on this machine")
    parser.add_argument("--cert")
    parser.add_argument("--key")
    args = parser.parse_args()
    if args.backend == "ollama" and not args.model:
        parser.error("Ollama requires --model")
    if bool(args.cert) != bool(args.key):
        parser.error("supply both --cert and --key")
    tls = None
    if args.cert:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(args.cert, args.key)
    with Harness(args.usb) as runner, Gateway((args.bind, args.port), os.environ.get(TOKEN, ""),
                                             runner, args.backend, args.model, tls=tls) as server:
        print(f"Heuge gateway on {server.server_address}, backend={args.backend}", flush=True)
        server.serve_forever()
