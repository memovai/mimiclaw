#!/usr/bin/env python3
"""Full tau-bench run, device (ESP32-S3 over the WS bridge) or laptop agent.

Derived from the pilot tau-bench runner. Includes a Gemini user simulator, device model set through the
console, schedule shards, resume by (env, task, trial), one recorded episode
retry after an infrastructure failure, per-episode serial capture and
trajectories, a laptop worker pool.

  tau_run.py --make-schedule                         # writes schedule.json
  tau_run.py --config device --board A --shard 1/2   # board A, its half
  tau_run.py --config device --board B --shard 2/2
  tau_run.py --config laptop --workers 4             # full schedule
  add --smoke to run the (unscored) smoke list into results-smoke/.

The runner reads GOOGLE_API_KEY from the environment. The
serial capture drops the set_api_key echo and redacts the key string.
"""
import argparse
import json
import os
import pathlib
import queue
import re
import sys
import threading
import time
import traceback

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

MODEL = "gemini-3.7-flash"
USER_MODEL, USER_PROVIDER = "gemini-3.7-flash", "gemini"   # litellm gemini/gemini-3.7-flash
MAX_STEPS = 30
K = 3
N_TASKS = {"retail": 115, "airline": 50}
BOARDS = {label: os.getenv(f"MIMI_PORT_{label}") for label in ("A", "B")}
SMOKE = [("retail", 0), ("retail", 1), ("airline", 0)]   # not scored


def _key():
    key = os.getenv("GOOGLE_API_KEY")
    if not key:
        raise SystemExit("GOOGLE_API_KEY missing")
    return key


def make_schedule():
    """Trial-major; within a trial the two domains are interleaved in
    proportion (retail 115 : airline 50) so any prefix and any stride-2 shard
    holds both domains and all task indices evenly."""
    order = []
    for trial in range(K):
        r, a = 0, 0
        while r < N_TASKS["retail"] or a < N_TASKS["airline"]:
            # pick the domain that is furthest behind its proportional share
            if a >= N_TASKS["airline"] or (r < N_TASKS["retail"] and
                                            r / N_TASKS["retail"] <= a / N_TASKS["airline"]):
                order.append(("retail", r, trial)); r += 1
            else:
                order.append(("airline", a, trial)); a += 1
    return [{"env": e, "task_index": t, "trial": k, "id": f"{e}-{t:03d}-t{k}"}
            for e, t, k in order]


def ep_id(e, t, k):
    return f"{e}-{t:03d}-t{k}"


# ------------------------------------------------------------ serial console
class BoardConsole:
    """Continuous serial reader: every line is kept with a host timestamp so
    an episode's device log can be sliced out afterwards. Commands are written
    through the same port."""

    def __init__(self, port, secret):
        import serial
        self.port, self.secret = port, secret
        self.ser = serial.Serial(port, 115200, timeout=0.2)
        self.lines = []          # (host_time, text)
        self.lock = threading.Lock()
        self._buf = b""
        self._stop = False
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()

    def _clean(self, s):
        if self.secret and self.secret in s:
            s = s.replace(self.secret, "<redacted>")
        if "set_api_key" in s:
            s = "<set_api_key line dropped>"
        return s

    def _run(self):
        while not self._stop:
            try:
                d = self.ser.read(4096)
            except Exception as e:  # noqa: BLE001
                with self.lock:
                    self.lines.append((time.time(), f"<<serial error {type(e).__name__}>>"))
                time.sleep(2)
                try:
                    import serial
                    self.ser.close()
                    self.ser = serial.Serial(self.port, 115200, timeout=0.2)
                except Exception:  # noqa: BLE001
                    pass
                continue
            if not d:
                continue
            self._buf += d
            while b"\n" in self._buf:
                line, self._buf = self._buf.split(b"\n", 1)
                txt = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "",
                             line.decode("utf-8", "replace")).rstrip("\r")
                with self.lock:
                    self.lines.append((time.time(), self._clean(txt)))

    def mark(self):
        with self.lock:
            return len(self.lines)

    def since(self, idx):
        with self.lock:
            return list(self.lines[idx:])

    def cmd(self, line, wait=1.0, idle=0.5, timeout=15):
        i = self.mark()
        self.ser.write((line + "\r\n").encode())
        self.ser.flush()
        time.sleep(wait)
        end, last_n, last_t = time.time() + timeout, -1, time.time()
        while time.time() < end:
            n = self.mark()
            if n != last_n:
                last_n, last_t = n, time.time()
            elif time.time() - last_t > idle:
                break
            time.sleep(0.05)
        return "\n".join(t for _, t in self.since(i))

    def wait_for(self, pattern, since_idx, timeout):
        end = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < end:
            for _, t in self.since(since_idx):
                if rx.search(t):
                    return True
            time.sleep(0.2)
        return False

    def close(self):
        self._stop = True
        time.sleep(0.3)
        self.ser.close()


def configure_board(con, key):
    """Gemini 3.7 Flash on the device, temperature 0; returns (ip, llm_info)."""
    info = ""
    for _ in range(4):
        con.cmd("set_model_provider gemini", wait=0.8)
        con.cmd(f"set_model {MODEL}", wait=0.8)
        con.cmd(f"set_api_key {key}", wait=0.8)
        con.cmd("llm_temp 0", wait=0.8)
        info = con.cmd("llm_info", wait=0.8)
        if f"provider=gemini model={MODEL} temperature=0.00" in info:
            break
        time.sleep(1)
    else:
        raise RuntimeError("device model did not take: " + info[-200:])
    ip = None
    for _ in range(20):
        w = con.cmd("wifi_status", wait=0.8)
        m = re.search(r"IP:\s*(\d+\.\d+\.\d+\.\d+)", w)
        if "connected: yes" in w and m:
            ip = m.group(1)
            break
        time.sleep(3)
    if not ip:
        raise RuntimeError("device WiFi not connected")
    line = [l for l in info.splitlines() if "provider=" in l][-1].strip()
    return ip, line


KV = re.compile(r"(\w+)=(-?\d+)")


def parse_serial(lines):
    """LLM stats lines, step boundaries and failure markers from a device log."""
    calls, steps, fails, reboot = [], {}, [], False
    finished = None
    for ht, t in lines:
        if "LLM stats:" in t:
            d = {k: int(v) for k, v in KV.findall(t.split("LLM stats:", 1)[1])}
            d["host_t"] = ht
            calls.append(d)
        elif "tau step" in t:
            m = re.search(r"tau step (\d+) (start|end) t_us=(\d+)(.*)", t)
            if m:
                s = steps.setdefault(int(m.group(1)), {"i": int(m.group(1))})
                s[m.group(2) + "_us"] = int(m.group(3))
                if m.group(2) == "end":
                    for k, v in KV.findall(m.group(4)):
                        s[k] = int(v)
                    a = re.search(r"action=(\S+)", m.group(4))
                    s["action"] = a.group(1) if a else None
        elif "LLM call failed" in t or "episode: LLM call failed" in t or "HTTP request failed" in t \
                or "API error" in t or "observation timeout" in t:
            fails.append(t[-300:])
        elif "episode finished" in t:
            m = re.search(r"steps=(\d+) elapsed_ms=(\d+)", t)
            finished = {"steps": int(m.group(1)), "elapsed_ms": int(m.group(2))} if m else {}
        if "ESP-ROM:" in t or "Guru Meditation" in t or "rst:0x" in t or "Rebooting..." in t:
            reboot = True
    return {"calls": calls, "steps": [steps[k] for k in sorted(steps)],
            "failures": fails, "reboot": reboot, "finished": finished}


# ------------------------------------------------------------------ episode
def new_env(env_name, ti, user_log):
    from tau_bench.envs import get_env
    from tau_ws_agent import InstrumentedUser
    env = get_env(env_name, user_strategy="human", user_model=USER_MODEL,
                  task_split="test", user_provider=USER_PROVIDER, task_index=ti)
    env.user = InstrumentedUser(USER_MODEL, USER_PROVIDER, user_log)
    return env


def run_attempt(item, make_policy, con=None, out_dir=None, attempt=0):
    from tau_ws_agent import WSBridgeAgent, TransportError, AgentAPIError
    user_log = []
    rec = {"id": item["id"], "env": item["env"], "task_index": item["task_index"],
           "trial": item["trial"], "attempt": attempt}
    policy = make_policy()
    mark = con.mark() if con else None
    t0 = time.time()
    res = None
    try:
        env = new_env(item["env"], item["task_index"], user_log)
        res = WSBridgeAgent(policy).solve(env, task_index=item["task_index"], max_num_steps=MAX_STEPS)
        rec.update({k: res[k] for k in ("reward", "done", "ended_by", "wall_ms", "reset_ms",
                                        "device_done_ack", "reward_info")})
        rec["error"] = None
    except TransportError as e:
        rec.update({"reward": 0.0, "done": False, "error": f"transport: {e}", "error_kind": "transport"})
    except AgentAPIError as e:
        rec.update({"reward": 0.0, "done": False, "error": f"agent_api: {e}", "error_kind": "agent_api"})
    except Exception as e:  # noqa: BLE001
        kind = "user_api" if "litellm" in repr(type(e)) or "completion" in traceback.format_exc() else "other"
        rec.update({"reward": 0.0, "done": False, "error": f"{type(e).__name__}: {str(e)[:300]}",
                    "error_kind": kind, "traceback": traceback.format_exc()[-1500:]})
    finally:
        if rec.get("error"):
            try:
                policy.abort()
                policy.close()
            except Exception:  # noqa: BLE001
                pass
    rec["host_elapsed_s"] = round(time.time() - t0, 2)
    rec["user_calls"] = user_log
    rec["steps"] = res["steps"] if res else []
    rec["t_wall_start"] = res["t_wall_start"] if res else t0
    if con is not None:
        if rec.get("error"):
            # the device loop must be idle before anything else is sent
            con.wait_for(r"episode finished", mark, 240)
        time.sleep(0.6)   # trailing log lines
        lines = con.since(mark)
        sp = parse_serial(lines)
        rec["device"] = {"calls": sp["calls"], "steps": sp["steps"], "failures": sp["failures"],
                         "reboot": sp["reboot"], "finished": sp["finished"]}
        if not rec.get("error") and rec.get("ended_by") == "policy_done" and \
                any("episode: LLM call failed" in f for f in sp["failures"]):
            rec["error"] = "agent_api: device model call failed after retries"
            rec["error_kind"] = "agent_api"
        if out_dir:
            p = out_dir / "serial" / f"{item['id']}_a{attempt}.log"
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("\n".join(f"{ht:.3f} {t}" for ht, t in lines) + "\n")
    else:
        rec["laptop_calls"] = getattr(policy, "calls", [])
    if out_dir and res:
        p = out_dir / "traj" / f"{item['id']}_a{attempt}.json"
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps({"id": item["id"], "attempt": attempt,
                                 "trajectory": res["trajectory"],
                                 "reward": res["reward"], "reward_info": res["reward_info"]},
                                ensure_ascii=False))
    return rec


RETRYABLE = {"transport", "agent_api", "user_api"}


def run_episode(item, make_policy, con, out_dir, log_path, lock, on_attempt=None):
    """One scheduled (env, task, trial): at most one recorded retry after an
    infrastructure failure; the retained outcome is the last attempt's."""
    attempts = []
    rec = run_attempt(item, make_policy, con, out_dir, 0)
    attempts.append(rec)
    if on_attempt:
        on_attempt(rec)
    if rec.get("error") and rec.get("error_kind") in RETRYABLE:
        pause = 90 if "429" in str(rec["error"]) or "RESOURCE_EXHAUSTED" in str(rec["error"]) else 15
        time.sleep(pause)
        rec2 = run_attempt(item, make_policy, con, out_dir, 1)
        rec2["retry_pause_s"] = pause
        attempts.append(rec2)
        if on_attempt:
            on_attempt(rec2)
        rec = rec2
    final = dict(rec)
    final["n_attempts"] = len(attempts)
    final["first_attempt_error"] = attempts[0].get("error") if len(attempts) > 1 else None
    if len(attempts) > 1:
        final["discarded_attempt"] = {k: v for k, v in attempts[0].items()
                                      if k not in ("traceback",)}
    with lock:
        with open(log_path, "a") as f:
            f.write(json.dumps(final, ensure_ascii=False) + "\n")
    return final


def done_ids(paths):
    ids = set()
    for p in paths:
        if p.exists():
            for line in p.read_text().splitlines():
                if line.strip():
                    ids.add(json.loads(line)["id"])
    return ids


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--make-schedule", action="store_true")
    ap.add_argument("--config", choices=["device", "laptop"])
    ap.add_argument("--board", choices=list(BOARDS))
    ap.add_argument("--shard", default="1/1")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--smoke", action="store_true")
    ap.add_argument("--limit", type=int, default=0)
    args = ap.parse_args()

    if args.make_schedule:
        s = make_schedule()
        (HERE / "schedule.json").write_text(json.dumps(s, indent=0))
        print(len(s), "episodes")
        return

    if not args.config:
        ap.error("--config is required to run episodes")
    if args.config == "device" and not BOARDS.get(args.board):
        ap.error("select --board A or B and set its MIMI_PORT_A or MIMI_PORT_B")
    key = _key()
    os.environ["GEMINI_API_KEY"] = key
    import litellm
    litellm.suppress_debug_info = True

    if args.smoke:
        sched = [{"env": e, "task_index": t, "trial": 0, "id": ep_id(e, t, 0)} for e, t in SMOKE]
        root = HERE / "results-smoke"
    else:
        sched = json.loads((HERE / "schedule.json").read_text())
        root = HERE / "results"
    i, n = (int(x) for x in args.shard.split("/"))
    sched = sched[i - 1::n]
    out_dir = root / args.config
    out_dir.mkdir(parents=True, exist_ok=True)
    lock = threading.Lock()
    progress = open(out_dir / f"progress-{args.board or 'laptop'}.log", "a")

    def plog(msg):
        with lock:
            progress.write(time.strftime("%H:%M:%S ") + msg + "\n")
            progress.flush()
        print(msg, flush=True)

    if args.config == "device":
        from tau_ws_agent import WSDevice
        log_path = out_dir / f"episodes-{args.board}.jsonl"
        # smoke: each board runs the whole smoke list; main run: resume across both boards
        done = done_ids([log_path] if args.smoke else list(out_dir.glob("episodes-*.jsonl")))
        todo = [x for x in sched if x["id"] not in done]
        if args.limit:
            todo = todo[:args.limit]
        con = BoardConsole(BOARDS[args.board], key)
        time.sleep(1.0)
        ip, info = configure_board(con, key)
        plog(f"board {args.board} ip={ip} {info} todo={len(todo)}")
        (out_dir / f"board-{args.board}-setup.json").write_text(json.dumps(
            {"board": args.board, "port": BOARDS[args.board], "ip": ip, "llm_info": info,
             "t": time.time()}))

        def on_attempt(r):
            d = r.get("device") or {}
            plog(f"{r['id']} a{r['attempt']} reward={r['reward']:.0f} steps={len(r['steps'])} "
                 f"calls={len(d.get('calls', []))} wall={r.get('wall_ms', 0)/1000:.1f}s "
                 f"{('ERR ' + str(r['error'])[:100]) if r.get('error') else ''}")
            if d.get("reboot"):
                plog("device reboot seen; reconfiguring")
                time.sleep(8)
                configure_board(con, key)

        for item in todo:
            run_episode(item, lambda: WSDevice(ip), con, out_dir, log_path, lock, on_attempt)
        con.close()
    else:
        from tau_ws_agent import LaptopAgent
        log_path = out_dir / "episodes.jsonl"
        done = done_ids([log_path])
        todo = [x for x in sched if x["id"] not in done]
        if args.limit:
            todo = todo[:args.limit]
        plog(f"laptop workers={args.workers} todo={len(todo)}")
        q = queue.Queue()
        for x in todo:
            q.put(x)

        def on_attempt(r):
            plog(f"{r['id']} a{r['attempt']} reward={r['reward']:.0f} steps={len(r['steps'])} "
                 f"calls={len(r.get('laptop_calls', []))} wall={r.get('wall_ms', 0)/1000:.1f}s "
                 f"{('ERR ' + str(r['error'])[:100]) if r.get('error') else ''}")

        def worker():
            while True:
                try:
                    item = q.get_nowait()
                except queue.Empty:
                    return
                run_episode(item, lambda: LaptopAgent(MODEL, key), None, out_dir, log_path,
                            lock, on_attempt)

        ths = [threading.Thread(target=worker) for _ in range(args.workers)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
    plog("run complete")


if __name__ == "__main__":
    main()
