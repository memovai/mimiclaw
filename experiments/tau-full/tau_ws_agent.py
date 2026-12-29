#!/usr/bin/env python3
"""tau-bench agent bridge for the full run (device and laptop), instrumented.

Derived from bench/tau-bench:experiments/scripts/tau_ws_agent.py (kept verbatim
as tau_ws_agent.orig.py). The policy is either the ESP32-S3 (WSDevice: the
device runs agent_episode_run and emits one action per step over WebSocket) or
the same minimal ReAct loop on the laptop (LaptopAgent, formerly MockDevice).
The laptop loop sends the byte-for-byte same request format the firmware sends
(OpenAI-compatible Gemini endpoint, same body fields, same message conversion,
one tool call kept per step, same transport-retry policy), so the only
difference between the two configurations is where the loop runs.

Instrumentation added for tau-full:
  * LaptopAgent: every model call timed with perf_counter, with connect / sent /
    TTFB / transfer phases from httpx trace events, request/response bytes and
    the response `usage`.
  * InstrumentedUser: the tau-bench LLM user simulator with temperature 0 and a
    per-call record (latency, usage, retries), used by both configurations.
  * WSBridgeAgent: per-step host timestamps (action received, env.step time,
    observation sent), a full trajectory for re-scoring, and waiting for the
    device's episode_done so the next episode cannot race the previous one.
"""
import base64
import json
import os
import socket
import struct
import threading
import time
from typing import Any, Dict, List, Optional

import httpx
from tau_bench.envs.base import Env
from tau_bench.envs.user import BaseUserSimulationEnv
from tau_bench.types import Action, RESPOND_ACTION_NAME

GEMINI_OAI_URL = "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"
HOST_PROXY = os.environ.get("TAU_HOST_PROXY")
MAX_COMPLETION_TOKENS = 16384      # MIMI_LLM_MAX_TOKENS in the firmware
HTTP_RETRY = 2                     # MIMI_AGENT_MAX_HTTP_RETRY
HTTP_RETRY_DELAY_S = 2.0           # firmware: vTaskDelay(2000 ms)
HTTP_TIMEOUT_S = 120.0             # firmware: 120 s per read
_SSL_CTX = httpx.create_ssl_context()   # built once; the device keeps its CA bundle in flash


class TransportError(RuntimeError):
    """The bridge to the policy failed (WebSocket closed, timeout)."""


class AgentAPIError(RuntimeError):
    """The policy's model call failed after the transport retries."""


# ------------------------------------------------------------ user simulator
def _is_rate_limit(e: Exception) -> bool:
    s = f"{type(e).__name__} {e}".lower()
    return "ratelimit" in s or "429" in s or "resource_exhausted" in s or "quota" in s


class InstrumentedUser(BaseUserSimulationEnv):
    """tau-bench's LLMUserSimulationEnv (same prompt, same message handling)
    with temperature 0, per-call timing and usage, and backoff on transient
    provider errors. The model is never switched; retries and waits are
    recorded on the call."""

    def __init__(self, model: str, provider: str, log: List[dict], lock=None):
        from tau_bench.envs.user import LLMUserSimulationEnv
        self._proto = LLMUserSimulationEnv.build_system_prompt  # unbound: same prompt text
        self.model, self.provider = model, provider
        self.messages: List[Dict[str, Any]] = []
        self.calls = log
        self.total_cost = 0.0

    def build_system_prompt(self, instruction: Optional[str]) -> str:
        return self._proto(self, instruction)

    def generate_next_message(self, messages):
        from litellm import completion
        waits, attempt = [], 0
        while True:
            t0 = time.perf_counter()
            wall0 = time.time()
            try:
                res = completion(model=self.model, custom_llm_provider=self.provider,
                                 messages=messages, temperature=0.0, timeout=180)
                ms = (time.perf_counter() - t0) * 1000
                break
            except Exception as e:  # noqa: BLE001
                attempt += 1
                transient = _is_rate_limit(e) or any(x in str(e) for x in
                            ("500", "502", "503", "504", "overloaded", "UNAVAILABLE",
                             "Timeout", "timed out", "Connection", "INTERNAL"))
                if not transient or attempt > 8:
                    self.calls.append({"t_wall": wall0, "ms": (time.perf_counter() - t0) * 1000,
                                       "error": f"{type(e).__name__}: {str(e)[:300]}",
                                       "attempts": attempt, "backoff_s": waits})
                    raise
                w = min(300.0, 10.0 * (2 ** (attempt - 1)))
                waits.append({"after_error": f"{type(e).__name__}: {str(e)[:160]}", "wait_s": w,
                              "rate_limit": _is_rate_limit(e)})
                time.sleep(w)
        message = res.choices[0].message
        content = message.content if message.content is not None else ""
        u = getattr(res, "usage", None)
        det = getattr(u, "completion_tokens_details", None) if u else None
        self.calls.append({
            "t_wall": wall0, "ms": round(ms, 1), "attempts": attempt + 1, "backoff_s": waits,
            "prompt_tokens": getattr(u, "prompt_tokens", None) if u else None,
            "completion_tokens": getattr(u, "completion_tokens", None) if u else None,
            "reasoning_tokens": getattr(det, "reasoning_tokens", None) if det else None,
            "total_tokens": getattr(u, "total_tokens", None) if u else None,
            "model": getattr(res, "model", None)})
        md = message.model_dump()
        md["content"] = content
        self.messages.append(md)
        return content

    def reset(self, instruction: Optional[str] = None) -> str:
        self.messages = [
            {"role": "system", "content": self.build_system_prompt(instruction=instruction)},
            {"role": "user", "content": "Hi! How can I help you today?"},
        ]
        return self.generate_next_message(self.messages)

    def step(self, content: str) -> str:
        self.messages.append({"role": "user", "content": content})
        return self.generate_next_message(self.messages)

    def get_total_cost(self) -> float:
        return 0.0


# ------------------------------------------------------------------ WS device
class WSDevice:
    """Speaks the bridge protocol to a real MimiClaw device."""

    def __init__(self, ip: str, port: int = 18789, chat_id: str = "tau"):
        self.ip, self.port, self.chat_id = ip, port, chat_id
        self.s = None
        self.calls: List[dict] = []   # filled from the serial log after the episode

    def _connect(self):
        token = os.environ.get("MIMI_DEVICE_TOKEN", "")
        if len(token) != 32 or any(c not in "0123456789abcdef" for c in token):
            raise TransportError("Set MIMI_DEVICE_TOKEN from the serial pair command")
        try:
            self.s = socket.create_connection((self.ip, self.port), timeout=10)
            k = base64.b64encode(os.urandom(16)).decode()
            self.s.sendall((f"GET / HTTP/1.1\r\nHost:{self.ip}\r\nUpgrade:websocket\r\n"
                            f"Authorization: Bearer {token}\r\n"
                            f"Connection:Upgrade\r\nSec-WebSocket-Key:{k}\r\n"
                            "Sec-WebSocket-Version:13\r\n\r\n").encode())
            r = b""
            while b"\r\n\r\n" not in r:
                chunk = self.s.recv(1024)
                if not chunk:
                    raise TransportError("handshake closed")
                r += chunk
            if r.split(b" ", 2)[1:2] != [b"101"]:
                raise TransportError("WebSocket upgrade rejected. Check MIMI_DEVICE_TOKEN")
            self.s.settimeout(400)
        except TransportError:
            self.close()
            raise
        except (OSError, socket.timeout) as e:
            self.close()
            raise TransportError(f"connect: {e}") from e

    def _send(self, obj):
        p = json.dumps(obj).encode()
        m = os.urandom(4)
        mk = bytes(b ^ m[i % 4] for i, b in enumerate(p))
        n = len(p)
        hdr = b"\x81" + (bytes([0x80 | n]) if n < 126
                         else bytes([0x80 | 126]) + struct.pack(">H", n)
                         if n < 65536
                         else bytes([0x80 | 127]) + struct.pack(">Q", n))
        try:
            self.s.sendall(hdr + m + mk)
        except OSError as e:
            raise TransportError(f"send: {e}") from e

    def _recvn(self, n):
        d = b""
        while len(d) < n:
            c = self.s.recv(n - len(d))
            if not c:
                raise TransportError("socket closed")
            d += c
        return d

    def _recv(self):
        try:
            while True:
                b1, b2 = self._recvn(2)
                ln = b2 & 0x7F
                if ln == 126:
                    ln = struct.unpack(">H", self._recvn(2))[0]
                elif ln == 127:
                    ln = struct.unpack(">Q", self._recvn(8))[0]
                d = self._recvn(ln)
                op = b1 & 0x0F
                if op == 0x8:
                    raise TransportError("close frame")
                if op in (0x9, 0xA):
                    continue
                return json.loads(d.decode("utf-8", "replace"))
        except (OSError, socket.timeout) as e:
            raise TransportError(f"recv: {e}") from e

    @staticmethod
    def _to_registry_tools(tools):
        out = []
        for t in tools or []:
            fn = t.get("function", t)
            out.append({"name": fn.get("name", ""),
                        "description": fn.get("description", ""),
                        "input_schema": fn.get("parameters", {"type": "object", "properties": {}})})
        return out

    def episode_start(self, wiki, tools, first_user):
        self._connect()
        self._send({"type": "episode_start", "chat_id": self.chat_id,
                    "system": wiki, "tools": self._to_registry_tools(tools),
                    "user": first_user})

    def next_action(self):
        while True:
            m = self._recv()
            if m.get("type") == "action":
                return m["action"], m.get("metrics", {})
            if m.get("type") == "episode_done":
                self.done_seen = True
                return None, m.get("metrics", {})

    def send_observation(self, content, done):
        self._send({"type": "observation", "chat_id": self.chat_id,
                    "content": content, "done": done})

    def wait_done(self, timeout=60.0):
        """Block until the device reports episode_done (its loop has exited)."""
        if getattr(self, "done_seen", False):
            return True
        end = time.time() + timeout
        try:
            self.s.settimeout(5)
            while time.time() < end:
                try:
                    m = self._recv()
                except TransportError as e:
                    if "timed out" in str(e):
                        continue
                    return False
                if m.get("type") == "episode_done":
                    self.done_seen = True
                    return True
        finally:
            try:
                self.s.settimeout(400)
            except Exception:  # noqa: BLE001
                pass
        return False

    def abort(self):
        """Only the connection that started an episode can abort it."""
        try:
            if not self.s:
                return
            self._send({"type": "episode_abort"})
            time.sleep(0.5)
        except TransportError:
            pass
        finally:
            self.close()

    def close(self):
        if self.s:
            try:
                self.s.close()
            except OSError:
                pass
            self.s = None


# ------------------------------------------------------------- laptop agent
def _trace_recorder(events: List):
    def trace(name, info):
        events.append((name, time.perf_counter()))
    return trace


class LaptopAgent:
    """The device's episode loop, run on the laptop.

    Mirrors agent_episode_run + llm_chat_tools: system = wiki, one POST per
    step to Gemini's OpenAI-compatible endpoint through the same LAN proxy,
    body {model, max_completion_tokens, temperature, messages, tools,
    tool_choice}, the first tool call kept, thought signatures echoed, and up
    to 2 re-sends 2 s apart on a failed call. One connection per call
    (Connection: close), as the firmware does."""

    def __init__(self, model: str, api_key: str, temperature: float = 0.0):
        self.model, self.api_key, self.temperature = model, api_key, temperature
        self.messages = None
        self.tools = None
        self.calls: List[dict] = []

    def episode_start(self, wiki, tools, first_user):
        self.wiki = wiki
        # registry round trip, as on the device: {name, description, parameters}
        self.tools = [{"type": "function",
                       "function": {"name": t["function"]["name"],
                                    "description": t["function"].get("description", ""),
                                    "parameters": t["function"].get("parameters")}}
                      for t in tools]
        self.messages = [{"role": "user", "content": first_user}]
        self._pending_tc = None

    def _post(self, body: bytes):
        events: List = []
        t0 = time.perf_counter()
        wall0 = time.time()
        rec = {"t_wall": wall0, "up_B": len(body)}
        try:
            with httpx.Client(proxy=HOST_PROXY, timeout=HTTP_TIMEOUT_S, verify=_SSL_CTX) as c:
                req = c.build_request("POST", GEMINI_OAI_URL, content=body, headers={
                    "Content-Type": "application/json",
                    "Authorization": f"Bearer {self.api_key}",
                    "Connection": "close"})
                req.extensions["trace"] = _trace_recorder(events)
                t0 = time.perf_counter()     # request start: just before the connection opens
                r = c.send(req, stream=True)
                t_hdr = time.perf_counter()
                data = r.read()
                t_end = time.perf_counter()
                r.close()
            status = r.status_code
        except Exception as e:  # noqa: BLE001
            rec.update({"call_ms": (time.perf_counter() - t0) * 1000, "status": 0,
                        "error": f"{type(e).__name__}: {str(e)[:200]}"})
            return rec, None
        ev = {}
        for name, t in events:
            ev.setdefault(name, t)          # first occurrence
        ev_last = {}
        for name, t in events:
            ev_last[name] = t               # last occurrence (tunnel then TLS)
        rel = lambda t: None if t is None else round((t - t0) * 1000, 1)
        connect_t = (ev_last.get("proxy.start_tls.complete") or ev_last.get("connection.start_tls.complete")
                     or ev.get("connection.connect_tcp.complete"))
        sent_t = ev_last.get("http11.send_request_body.complete")
        rec.update({"call_ms": round((t_end - t0) * 1000, 1), "status": status,
                    "connect_ms": rel(connect_t), "sent_ms": rel(sent_t),
                    "ttfb_ms": rel(ev_last.get("http11.receive_response_headers.complete") or t_hdr),
                    "transfer_ms": round((t_end - t_hdr) * 1000, 1), "down_B": len(data)})
        return rec, (status, data)

    def _one_call(self):
        msgs = [{"role": "system", "content": self.wiki}] + self.messages
        body = {"model": self.model, "max_completion_tokens": MAX_COMPLETION_TOKENS,
                "temperature": self.temperature, "messages": msgs,
                "tools": self.tools, "tool_choice": "auto"}
        raw = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
        last = None
        for attempt in range(HTTP_RETRY + 1):
            if attempt:
                time.sleep(HTTP_RETRY_DELAY_S)
            tb = time.perf_counter()
            rec, res = self._post(raw)
            rec["attempt"] = attempt
            if res is not None and res[0] == 200:
                tp = time.perf_counter()
                try:
                    d = json.loads(res[1])
                except ValueError:
                    d = None
                rec["parse_ms"] = round((time.perf_counter() - tp) * 1000, 2)
                if d is not None:
                    u = d.get("usage") or {}
                    rec.update({"prompt_tokens": u.get("prompt_tokens"),
                                "completion_tokens": u.get("completion_tokens"),
                                "total_tokens": u.get("total_tokens"),
                                "reasoning_tokens": (u.get("completion_tokens_details") or {}).get("reasoning_tokens")})
                    self.calls.append(rec)
                    return d
                rec["error"] = "unparseable response"
            elif res is not None:
                rec["error"] = f"HTTP {res[0]}: {res[1][:300].decode('utf-8', 'replace')}"
            self.calls.append(rec)
            last = rec.get("error")
        raise AgentAPIError(f"model call failed after {HTTP_RETRY} retries: {last}")

    def next_action(self):
        d = self._one_call()
        choice = (d.get("choices") or [{}])[0]
        msg = choice.get("message") or {}
        tcs = msg.get("tool_calls") or []
        text = msg.get("content") or ""
        tc = tcs[0] if tcs else None   # firmware: tool_use && call_count > 0 -> first call
        if tc:
            fn = tc.get("function") or {}
            try:
                args = json.loads(fn.get("arguments") or "{}")
                if not isinstance(args, dict):
                    args = {}
            except ValueError:
                args = {}
            keep = {"id": tc.get("id", ""), "type": "function",
                    "function": {"name": fn.get("name", ""),
                                 "arguments": json.dumps(args, ensure_ascii=False, separators=(",", ":"))}}
            if tc.get("extra_content"):
                keep["extra_content"] = tc["extra_content"]
            self.messages.append({"role": "assistant", "content": text, "tool_calls": [keep]})
            self._pending_tc = keep
            self.calls[-1]["tool_calls_returned"] = len(tcs)
            return {"name": fn.get("name", ""), "arguments": args}, {}
        self.messages.append({"role": "assistant", "content": text})
        self._pending_tc = None
        self.calls[-1]["tool_calls_returned"] = 0
        return {"name": RESPOND_ACTION_NAME, "arguments": {"content": text}}, {}

    def send_observation(self, content, done):
        if self._pending_tc is not None:
            self.messages.append({"role": "tool", "tool_call_id": self._pending_tc["id"],
                                  "content": content})
        else:
            self.messages.append({"role": "user", "content": content})

    def wait_done(self, timeout=0):
        return True

    def abort(self):
        pass

    def close(self):
        pass


# ------------------------------------------------------------------- agent
class WSBridgeAgent:
    """Runs one episode: env holds DB, tools and user; the policy chooses."""

    def __init__(self, device):
        self.device = device

    def solve(self, env: Env, task_index: int, max_num_steps: int = 30) -> dict:
        out = {"steps": [], "trajectory": []}
        t_ep0 = time.perf_counter()
        out["t_wall_start"] = time.time()
        t = time.perf_counter()
        rr = env.reset(task_index=task_index)
        out["reset_ms"] = round((time.perf_counter() - t) * 1000, 1)
        obs = rr.observation
        out["trajectory"].append({"role": "user", "content": obs})
        reward, done, info = 0.0, False, None
        self.device.episode_start(env.wiki, env.tools_info, obs)
        out["t_episode_start_sent"] = round((time.perf_counter() - t_ep0) * 1000, 1)
        t_prev = time.perf_counter()
        for i in range(max_num_steps):
            action, _ = self.device.next_action()
            t_act = time.perf_counter()
            if action is None:
                out["ended_by"] = "policy_done"
                break
            act = Action(name=action["name"], kwargs=action["arguments"])
            t0 = time.perf_counter()
            resp = env.step(act)
            env_ms = (time.perf_counter() - t0) * 1000
            reward = resp.reward
            done = resp.done
            if resp.done and resp.info.reward_info is not None:
                info = resp.info.reward_info.model_dump()
            self.device.send_observation(resp.observation, resp.done)
            t_sent = time.perf_counter()
            out["steps"].append({"i": i, "action": act.name,
                                 "wait_action_ms": round((t_act - t_prev) * 1000, 1),
                                 "env_ms": round(env_ms, 1),
                                 "send_obs_ms": round((t_sent - t0) * 1000 - env_ms, 2),
                                 "t_action": round((t_act - t_ep0) * 1000, 1),
                                 "source": resp.info.source})
            out["trajectory"].append({"role": "action", "name": act.name, "kwargs": act.kwargs,
                                      "observation": resp.observation, "done": resp.done})
            t_prev = t_sent
            if resp.done:
                out["ended_by"] = "env_done"
                break
        else:
            out["ended_by"] = "step_budget"
        clean = self.device.wait_done(60.0)
        out["device_done_ack"] = clean
        if not clean:
            self.device.abort()
        self.device.close()
        out["wall_ms"] = round((time.perf_counter() - t_ep0) * 1000, 1)
        out["reward"] = float(reward)
        out["done"] = bool(done)
        out["reward_info"] = info
        return out
