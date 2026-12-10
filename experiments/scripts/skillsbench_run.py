#!/usr/bin/env python3
"""SkillsBench on the device, three arms, verified with the benchmark's own tests.

The device is the agent. A task's input files are staged into SPIFFS, the task
prompt is sent over the serial console as one agent turn, the files the task
asked for are pulled back, and the task's own pytest verifier runs on them on
the host with its absolute paths remapped. Nothing is model-graded.

Arms (the chapter's S1/S2 skill-source comparison):
  nosk   no skill files; the Lua tier is switched off
  skill  the task's SkillsBench skills staged as Markdown skills (progressive
         disclosure: the summary is always in the prompt, the body on demand);
         Lua tier off, so this is the prompt-only tier
  lua    the same skills, plus the scripted tier: lua_check / lua_run_script,
         the skill-creator-lua meta-skill and the /spiffs/lua-api docs. The
         prompt tells the model it may write and run Lua for computation.
  luaskill  the task's skill shipped as a packaged Lua library
         (skills/<name>/scripts/lib.lua + SKILL.md), the ESP-Claw route: the
         model writes a short script that calls the library through skill.load.

Every configuration the harness sets on the device is read back before an arm
proceeds (lua_tools, model, cleared outputs), for the reason the memory study
recorded: a setting that did not take looks exactly like a null result.

Usage:
  skillsbench_run.py task=bike-rebalance arm=nosk,skill,lua k=3 model=gpt-5.4 tag=r1
  skillsbench_run.py list           # the device-feasible task set and why
"""
import base64
import collections
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.stdout.reconfigure(line_buffering=True)   # one line per run reaches the log as it happens
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from mimi_serial import Device, ChatTimeout, ChatTruncated, strip_logs, REPLY_RE, PROMPT_BYTES_RE, CHUNK, _clean  # noqa: E402

SB = pathlib.Path(os.environ.get("SKILLSBENCH_DIR", "../skillsbench")).resolve()
DATA = pathlib.Path(__file__).resolve().parent.parent / "data"
DATA.mkdir(exist_ok=True)
OUT = DATA / "skillsbench.jsonl"
TRACE = DATA / "skillsbench_trace.jsonl"

# Tasks whose inputs fit the device (text, a few KB to ~130 KB), whose outputs
# are text or JSON, and whose verifier is pure Python over those outputs.
# `roots` are the absolute prefixes the task prompt uses; they map onto /spiffs/.
FEASIBLE = {
    "bike-rebalance":                  dict(roots=["/root/"], out_dirs=[""],        note="3 KB json in, report.json out; verifier reconstructs feasibility and compares with a SCIP incumbent"),
    "manufacturing-fjsp-optimization": dict(roots=["/app/"],  out_dirs=["output/"], note="2 KB instance; solution.json + schedule.csv; verifier recomputes feasibility, downtime, policy budgets"),
    "lake-warming-attribution":        dict(roots=["/root/"], out_dirs=["output/"], note="2.9 KB of csv; trend slope, p-value, dominant factor; verifier checks ranges"),
    "azure-bgp-oscillation-route-leak": dict(roots=["/app/"], out_dirs=["output/"], note="4.7 KB of generated json; oscillation and route-leak report; verifier checks json"),
    "exam-block-sequencing":           dict(roots=["/root/"], out_dirs=["output/"], note="127 KB triplet csv; permutation of 24 blocks; verifier recomputes objective and compares with oracle"),
}

# Packaged Lua libraries for the luaskill arm: task -> skill directory in spiffs_data.
LUA_LIBS = {
    "bike-rebalance": ["rebalance-routing"],
    "lake-warming-attribution": ["attribution-stats"],
    "manufacturing-fjsp-optimization": ["fjsp-repair"],
    "exam-block-sequencing": ["exam-sequencing"],
    "azure-bgp-oscillation-route-leak": ["bgp-policy"],
}
SPIFFS_DATA = pathlib.Path(__file__).resolve().parent.parent.parent / "spiffs_data"

# Tier-B tasks register themselves in sb_tasks/<task>.py, one module per task, so
# that each adaptation (roots, output dirs, generated inputs, verifier environment)
# is stated in one reviewable place. A module defines SPEC (a FEASIBLE entry), and
# optionally LIBS (packaged Lua libraries), env_files() and verifier_env(workspace).
import importlib.util as _ilu  # noqa: E402
SB_TASKS = {}
for _f in sorted((pathlib.Path(__file__).resolve().parent / "sb_tasks").glob("*.py")):
    _spec = _ilu.spec_from_file_location(f"sb_tasks.{_f.stem}", _f)
    _m = _ilu.module_from_spec(_spec); _spec.loader.exec_module(_m)
    _name = getattr(_m, "TASK", _f.stem.replace("_", "-"))
    SB_TASKS[_name] = _m
    FEASIBLE[_name] = _m.SPEC
    if getattr(_m, "LIBS", None):
        LUA_LIBS[_name] = list(_m.LIBS)

# Model names as the device's provider layer expects them.
MODELS = {
    "gpt-5.4":          ("openai", "gpt-5.4"),
    "gemini-3.7-flash": ("gemini", "gemini-3.7-flash"),
    "gemini-2.5-flash": ("gemini", "gemini-2.5-flash"),
}


# ------------------------------------------------------------------ task files

def task_prompt(task):
    md = (SB / "tasks" / task / "task.md").read_text()
    parts = md.split("\n---\n")
    # frontmatter is the first block; the prompt is everything after it
    return parts[-1].strip() if len(parts) > 1 else md.strip()


def env_files(task):
    """(relative path under /spiffs, bytes) for every input file, skills excluded.
    The azure task generates its inputs in the Docker build; do that here."""
    if task in SB_TASKS and hasattr(SB_TASKS[task], "env_files"):
        return SB_TASKS[task].env_files(SB / "tasks" / task)
    env = SB / "tasks" / task / "environment"
    files = []
    if task == "azure-bgp-oscillation-route-leak":
        tmp = pathlib.Path(tempfile.mkdtemp(prefix="azure_"))
        (tmp / "environment").mkdir(); (tmp / "data").mkdir()
        shutil.copytree(env / "data", tmp / "environment" / "data")
        gen = (env / "generate_data.py").read_text().replace("/app/", str(tmp) + "/")
        (tmp / "gen.py").write_text(gen)
        subprocess.run([sys.executable, str(tmp / "gen.py")], check=True, capture_output=True)
        for p in sorted((tmp / "data").iterdir()):
            files.append((f"data/{p.name}", p.read_bytes()))
        return files
    for p in sorted(env.rglob("*")):
        if not p.is_file() or "skills" in p.parts or p.name == "Dockerfile":
            continue
        rel = p.relative_to(env)
        files.append((str(rel), p.read_bytes()))
    return files


def skill_files(task):
    """(skill name, SKILL.md text) for each skill the task ships."""
    d = SB / "tasks" / task / "environment" / "skills"
    out = []
    for s in sorted(d.iterdir()) if d.exists() else []:
        f = s / "SKILL.md"
        if f.exists():
            out.append((s.name, f.read_text()))
    return out


# ------------------------------------------------------------------ device io

def _until(dev, marker, timeout=8.0):
    """Read until `marker` appears; the writer acknowledges each chunk explicitly."""
    buf, t0 = b"", time.time()
    while time.time() - t0 < timeout:
        n = dev.ser.in_waiting
        if n:
            buf += dev.ser.read(n)
            if marker.encode() in buf:
                return True
        else:
            time.sleep(0.01)
    return False


def _send(dev, line):
    dev.ser.reset_input_buffer()
    dev.ser.write((line + "\r\n").encode())
    dev.ser.flush()


def stage(dev, path, data: bytes):
    """Write a file into SPIFFS through the chunked base64 writer, verified by size."""
    _send(dev, f"wf_open {path}")
    if not _until(dev, "WF_OK", 6):
        raise RuntimeError(f"stage {path}: wf_open not acknowledged")
    for i in range(0, len(data), 180):
        _send(dev, "wf_data " + base64.b64encode(data[i:i + 180]).decode())
        if not _until(dev, "WF_OK", 6):
            raise RuntimeError(f"stage {path}: chunk at {i} not acknowledged")
    _send(dev, "wf_close")
    _until(dev, "WF_OK", 6)
    time.sleep(0.2)
    rel = path.replace("/spiffs/", "")
    got = ls(dev, rel)
    if got.get(rel) != len(data):
        raise RuntimeError(f"stage {path}: device holds {got} not {len(data)} bytes")


def ls(dev, prefix="", attempts=3):
    """List SPIFFS files under a prefix, reading to the LS_END marker (a long listing
    outlasts an idle-based read, and an empty listing then looks like a clean device)."""
    for _ in range(attempts):
        _send(dev, "ls" + (f" {prefix}" if prefix else ""))
        buf, t0 = b"", time.time()
        while time.time() - t0 < 60 and b"LS_END" not in buf and b"LS_ERR" not in buf:
            n = dev.ser.in_waiting
            if n:
                buf += dev.ser.read(n)
            else:
                time.sleep(0.01)
        out = strip_logs(buf.decode(errors="replace").replace("\r", ""))
        m = re.search(r"LS_BEGIN\n(.*?)LS_END", out, re.S)
        if m:
            files = {}
            for line in m.group(1).splitlines():
                if "\t" in line:
                    name, size = line.rsplit("\t", 1)
                    try:
                        files[name.strip()] = int(size)
                    except ValueError:
                        pass
            return files
        time.sleep(0.5)
    raise RuntimeError(f"ls {prefix!r} did not return a listing")

def cat(dev, path, expect_size=None, attempts=3):
    """Read a SPIFFS file; when the listed size is known, re-read until it matches."""
    for _ in range(attempts):
        out = dev.cmd(f"cat {path}", wait=0.8, idle=0.6, timeout=60)
        if "CAT_ERR" in out:
            return None
        m = re.search(r"CAT_BEGIN[^\n]*\n(.*)\nCAT_END", out, re.S)
        if m:
            body = "\n".join(l for l in m.group(1).splitlines()
                             if not re.match(r"^[IWEDV] \(\d+\)", l.strip()))
            body = body.replace("\r", "")
            if expect_size is None or abs(len(body.encode()) - expect_size) <= 2:
                return body
        time.sleep(0.5)
    return None


def pull(dev, path, size, window=12288):
    """Read a SPIFFS file back as bytes. Small files come through cat; anything
    larger through catb windows, each base64-decoded and the total checked
    against the listed size, since one cat of more than ~32 KB does not survive
    the console."""
    if size is not None and size <= 16384:
        body = cat(dev, path, expect_size=size)
        return None if body is None else body.encode()
    out, off, total = bytearray(), 0, None
    while total is None or off < total:
        for attempt in range(5):
            _send(dev, f"catb {path} {off} {window}")
            buf, t0 = b"", time.time()
            while time.time() - t0 < 10 and b"CATB_END" not in buf and b"CATB_ERR" not in buf:
                n = dev.ser.in_waiting
                if n:
                    buf += dev.ser.read(n)
                else:
                    time.sleep(0.005)
            resp = strip_logs(buf.decode(errors="replace").replace("\r", ""))
            m = re.search(r"CATB_BEGIN (\d+) (\d+) (\d+)\n([A-Za-z0-9+/=]*)\nCATB_END", resp)
            if m and int(m.group(2)) == off:
                chunk = base64.b64decode(m.group(4))
                if len(chunk) == int(m.group(3)):
                    break
            if "CATB_ERR" in resp:
                return None
            time.sleep(0.3)
        else:
            return None
        total = int(m.group(1))
        if not chunk and off < total:
            return None
        out += chunk; off += len(chunk)
    if size is not None and abs(len(out) - size) > 2:
        return None
    return bytes(out)


def _fnv(data: bytes):
    h = 2166136261
    for ch in data:
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    return f"{h:08x}"


def remote_fnv(dev, path):
    """(size, fnv) of a file on the device; hashing a large file takes a while, so read
    until the result line rather than until the console goes quiet."""
    _send(dev, f"fnv {path}")
    buf, t0 = b"", time.time()
    while time.time() - t0 < 60:
        n = dev.ser.in_waiting
        if n:
            buf += dev.ser.read(n)
            txt = buf.decode(errors="replace")
            m = re.search(r"FNV (\d+) ([0-9a-f]{8})", txt)
            if m:
                return int(m.group(1)), m.group(2)
            if "FNV_ERR" in txt:
                return None
        else:
            time.sleep(0.01)
    return None


def stage_if_changed(dev, path, data):
    """Stage an input unless the device already holds it byte for byte (same size and
    FNV-1a); the four arms of a task share their inputs, so they are sent once."""
    if remote_fnv(dev, path) == (len(data), _fnv(data)):
        return False
    stage(dev, path, data)
    return True


def rm(dev, path):
    dev.cmd(f"rm {path}", wait=0.2, timeout=10)


def clear_prefix(dev, prefix):
    for name in ls(dev, prefix):
        rm(dev, f"/spiffs/{name}")


def uptime(dev):
    """(uptime_ms, reset_reason) from the console; (None, None) on firmware without the command."""
    out = strip_logs(dev.cmd("uptime", wait=0.4, timeout=10))
    m = re.search(r"uptime_ms=(\d+) reset_reason=(\w+)", out)
    return (int(m.group(1)), m.group(2)) if m else (None, None)


LOG_DIR = pathlib.Path(__file__).resolve().parent.parent / "data" / "logs"


def set_lua(dev, on):
    for _ in range(4):
        out = strip_logs(dev.cmd(f"lua_tools {'on' if on else 'off'}", wait=0.8, timeout=15))
        if f"lua_tools={'on' if on else 'off'}" in out:
            return
        time.sleep(0.5)
    raise RuntimeError("lua_tools did not take")


def _api_key(provider):
    """The device holds one api_key slot, so switching provider means re-keying it."""
    var = {"openai": "OPENAI_API_KEY", "gemini": "GOOGLE_API_KEY"}[provider]
    return os.environ[var]


def set_model(dev, name):
    provider, model = MODELS[name]
    key = _api_key(provider)
    for _ in range(4):
        dev.cmd(f"set_model_provider {provider}", wait=0.8, timeout=15)
        dev.cmd(f"set_model {model}", wait=0.8, timeout=15)
        if provider == "openai":
            # the compat URL in NVS may point at another vendor's endpoint
            dev.cmd("set_openai_url https://api.openai.com/v1/chat/completions", wait=0.8, timeout=15)
        if key:
            dev.cmd(f"set_api_key {key}", wait=0.8, timeout=15)
        info = strip_logs(dev.cmd("llm_info", wait=0.8, timeout=15))
        if f"model={model}" in info and f"provider={provider}" in info:
            return info
        time.sleep(0.5)
    raise RuntimeError(f"model {name} did not take: {info}")



# ------------------------------------------------------------------ turn + trace

LLM_CALL_RE = re.compile(r"llm: LLM call: (\d+) ms, status (\d+), (\d+) B up, (\d+) B down")
TOOL_RE = re.compile(r"tools: Executing tool: (\w+)")
LUA_RUN_RE = re.compile(r"lua: run (\S+): (OK|error) in (\d+) ms, heap peak-ish (\d+)")


def chat_traced(dev, message, chat_id, timeout=900, attempts=3):
    """chat_long, but keep the device's own log of the turn.

    Returns (reply or None, seconds, prompt_bytes, trace). The trace is what the
    chapter needs and what a cleaned reply hides: every model call with its
    bytes and latency, every tool the model chose, every script run, and the
    warnings and errors the firmware raised on the way."""
    want = message.encode()
    h = 2166136261
    for ch in want:
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    expect = f"{h:08x}"
    for attempt in range(attempts):
        dev.cmd("chat_reset", wait=0.4)
        for i in range(0, len(message), CHUNK):
            enc = base64.b64encode(message[i:i + CHUNK].encode()).decode()
            dev.cmd(f'chat_buf "b64:{enc}"', wait=0.06, idle=0.12, timeout=10)
        got = strip_logs(dev.cmd('chat_buf ""', wait=0.5, timeout=15))
        m = re.search(r"buffered (\d+) fnv ([0-9a-f]{8})", got)
        if m and int(m.group(1)) == len(want) and m.group(2) == expect:
            break
        if attempt == attempts - 1:
            raise ChatTruncated(f"device holds {m.group(1) if m else '?'} of {len(want)} bytes")
        time.sleep(0.5)
    dev.ser.reset_input_buffer()
    dev.ser.write(f"chat_send {chat_id}\r\n".encode()); dev.ser.flush()
    buf, t0, reply = b"", time.time(), None
    while time.time() - t0 < timeout:
        n = dev.ser.in_waiting
        if n:
            buf += dev.ser.read(n)
            text = buf.decode(errors="replace")
            for _, body in REPLY_RE.findall(text):
                cleaned = _clean(body)
                if cleaned and "is working" not in cleaned:
                    reply = cleaned
            if reply is not None:
                time.sleep(0.5)                      # let trailing log lines land
                if dev.ser.in_waiting:
                    buf += dev.ser.read(dev.ser.in_waiting)
                break
        else:
            time.sleep(0.05)
    text = buf.decode(errors="replace")
    secs = time.time() - t0
    calls = [dict(ms=int(a), status=int(b), up=int(c), down=int(d)) for a, b, c, d in LLM_CALL_RE.findall(text)]
    trace = dict(
        raw_log=text,
        llm_calls=len(calls), up_bytes=sum(c["up"] for c in calls), llm_ms=sum(c["ms"] for c in calls),
        failed_calls=sum(1 for c in calls if c["status"] != 200),
        tools=TOOL_RE.findall(text),
        lua_runs=[dict(path=p, ok=(st == "OK"), ms=int(ms), heap=int(hp)) for p, st, ms, hp in LUA_RUN_RE.findall(text)],
        warnings=[l.strip() for l in text.splitlines() if re.match(r"^[WE] \(\d+\)", l.strip()) and "telegram" not in l][:200],
        tool_results=[m.group(1)[:200] for m in re.finditer(r"agent: Tool \w+ result: \d+ bytes: (.*)", text)],
        compaction_saved=sum(int(x) for x in re.findall(r"compaction: (\d+) bytes removed", text)),
    )
    sizes = PROMPT_BYTES_RE.findall(text)
    if reply is None:
        raise ChatTimeout(f"no reply in {timeout}s", ) if False else ChatTimeoutTrace(f"no reply in {timeout}s", trace, secs)
    return reply, secs, (int(sizes[0]) if sizes else None), trace


class ChatTimeoutTrace(ChatTimeout):
    def __init__(self, msg, trace, secs):
        super().__init__(msg); self.trace = trace; self.secs = secs

# ------------------------------------------------------------------ verifier

def verify(task, workspace: pathlib.Path):
    """Run the task's pytest verifier on the pulled files. Returns (reward, passed, total, log)."""
    vdir = SB / "tasks" / task / "verifier"
    tmp = pathlib.Path(tempfile.mkdtemp(prefix=f"verify_{task}_"))
    shutil.copytree(vdir, tmp / "verifier")
    # the verifier's absolute roots become the workspace
    for py in (tmp / "verifier").glob("*.py"):
        s = py.read_text()
        for root in ("/root/", "/app/"):
            s = s.replace(f'"{root}', f'"{workspace}/').replace(f"'{root}", f"'{workspace}/")
            s = s.replace(f'Path("{root.rstrip("/")}")', f'Path("{workspace}")')
            s = s.replace(f'"{root.rstrip("/")}"', f'"{workspace}"')   # ROOT_DIR = "/root"
        # the verifier's own directory (reference metrics live beside the tests)
        for vroot in ("/verifier", "/tests"):
            s = s.replace(f'Path("{vroot}")', f'Path("{tmp / "verifier"}")')
            s = s.replace(f'"{vroot}/', f'"{tmp / "verifier"}/')
        py.write_text(s)
    env = dict(os.environ)
    env.update({
        "BIKE_REBALANCE_REPORT": str(workspace / "report.json"),
        "BIKE_REBALANCE_DATA": str(workspace / "data.json"),
        "BIKE_REBALANCE_BENCHMARK_TIME_LIMIT": "120",
    })
    if task in SB_TASKS and hasattr(SB_TASKS[task], "verifier_env"):
        env.update(SB_TASKS[task].verifier_env(workspace))
    r = subprocess.run([sys.executable, "-m", "pytest", "-q", "-rA", "--tb=line", "-p", "no:cacheprovider",
                        str(tmp / "verifier" / "test_outputs.py")],
                       cwd=str(SB_TASKS[task].verifier_cwd(workspace) if hasattr(SB_TASKS.get(task), "verifier_cwd")
                               else tmp / "verifier"), env=env, capture_output=True, text=True, timeout=900)
    log = r.stdout[-6000:] + r.stderr[-2000:]
    passed = len(re.findall(r"^PASSED", r.stdout, re.M))
    failed = len(re.findall(r"^FAILED|^ERROR", r.stdout, re.M))
    total = passed + failed
    shutil.rmtree(tmp, ignore_errors=True)
    return (1 if total and failed == 0 else 0), passed, total, log


# ------------------------------------------------------------------ one run

def preamble(task, arm):
    roots = FEASIBLE[task]["roots"]
    root_txt = " or ".join(f"`{r}`" for r in roots)
    txt = (f"[Environment note] You are running on a small device. Files the task places under {root_txt} "
           f"live under `/spiffs/` on this device: for example `{roots[0]}data/x.csv` is `/spiffs/data/x.csv` "
           f"and `{roots[0]}output/y.json` is `/spiffs/output/y.json`. Always read and write with absolute "
           f"`/spiffs/...` paths. There is no Python, shell, or package manager here. ")
    # a task module may add an environment note (e.g. where a ported simulator lives), for every arm
    txt += getattr(SB_TASKS.get(task), "PROMPT_NOTE", "")
    if arm in ("skill", "lua"):
        txt += ("Skill files relevant to this task are installed under /spiffs/skills/ and listed in your "
                "skill summary; read the ones that apply before starting. ")
    if arm == "luaskill":
        libs = ", ".join(LUA_LIBS.get(task, []))
        txt += (f"A packaged Lua skill for this task is installed: {libs}. Read its SKILL.md "
                f"(/spiffs/skills/{LUA_LIBS.get(task, [''])[0]}/SKILL.md) first. Then write ONE short Lua "
                "script /spiffs/scripts/solve.lua that loads the library with skill.load, reads the input "
                "with storage.read and json.decode, calls the library, and writes every output file with "
                "storage.write and json.encode; lua_check it, then lua_run_script it (timeout_ms 30000). "
                "Do not re-implement what the library does and do not compute in your head. "
                "The sandbox has string, table, math, json, storage, timer, skill; no io, os or require. ")
    if arm == "lua":
        txt += ("Work through ONE Lua script, not through step-by-step tool calls: write "
                "/spiffs/scripts/solve.lua that reads every input file itself with storage.read, parses it "
                "(json.decode for JSON; string.gmatch for CSV), computes the answer, and writes every output "
                "file with storage.write; then lua_check it and lua_run_script it. Do not read the input files "
                "with read_file first, and do not compute in your head. If lua_check or the run reports an "
                "error, fix the named line and run again. The Lua API reference is in /spiffs/lua-api/ "
                "(storage.md, misc.md, skill.md); read storage.md and misc.md once before writing. "
                "The sandbox has string, table, math, json, storage, timer, skill; no io, os or require. ")
    else:
        txt += "Compute whatever the task needs yourself and write the results with write_file. "
    return txt + "Produce every output file the task asks for.\n\n"


def _mark_last_record_invalid(tag, task, arm, model, run_idx):
    rows = [json.loads(l) for l in OUT.open() if l.strip()]
    for rec in reversed(rows):
        if (rec.get("tag"), rec.get("task"), rec.get("arm"), rec.get("model"), rec.get("run")) == (tag, task, arm, model, run_idx):
            rec["invalid"] = "rebooted"
            break
    with OUT.open("w") as fh:
        for rec in rows:
            fh.write(json.dumps(rec, ensure_ascii=False) + "\n")


KEEP_PREFIXES = ("lua-api/", "skills/", "config/", "memory/", "sessions/")


def clear_workspace(dev, keep=()):
    """Before every run: remove every file an earlier run or task left behind (inputs,
    outputs, scripts, checkpoints) and every packaged library or simulator of any task,
    so each run starts from the same device state whatever ran before it."""
    lib_dirs = {d for libs in LUA_LIBS.values() for d in libs}
    lib_dirs |= {p.name for p in (SPIFFS_DATA / "skills").glob("*-sim")}

    def stale(names):
        return [n for n in names if n not in keep and (not n.startswith(KEEP_PREFIXES)
                or (n.startswith("skills/") and n.split("/")[1] in lib_dirs))]
    # a burst of rm commands can outrun the console, so list again until nothing stale is left
    for _ in range(4):
        left = stale(ls(dev, ""))
        if not left:
            return
        for name in left:
            dev.cmd(f"rm /spiffs/{name}", wait=0.35, timeout=10)
    raise RuntimeError(f"workspace not clean after 4 passes: {stale(ls(dev, ''))[:5]}")


def run_one(dev, task, arm, model, run_idx, tag):
    spec = FEASIBLE[task]
    inputs = env_files(task)
    clear_workspace(dev, keep={rel for rel, _ in inputs})
    # clean slate: outputs, staged skills, scripts, session
    for d in spec["out_dirs"]:
        # an empty out_dir means outputs sit at the root; clearing the root would
        # also delete the pre-flashed lua-api docs and skills, so only the files the
        # verifier names are removed there (below)
        if d:
            clear_prefix(dev, d)
    if "" in spec["out_dirs"]:
        # root-level outputs: remove only files the verifier names
        for name in verifier_outputs(task):
            rm(dev, f"/spiffs/{name}")
    clear_prefix(dev, "skills/sb-")
    clear_prefix(dev, "scripts/")
    clear_prefix(dev, "work/")          # resumable libraries' checkpoints: never carried across runs
    for lib in LUA_LIBS.get(task, []):
        clear_prefix(dev, f"skills/{lib}/")
    chat_id = f"sb_{run_idx}"
    dev.cmd(f"session_clear {chat_id}", wait=0.5)

    # the environment every arm is promised: the Lua API docs and the meta-skill,
    # restored from the image source on every run so no earlier run can remove them
    for sub in ("lua-api", "skills/skill-creator-lua"):
        for f in sorted((SPIFFS_DATA / sub).rglob("*")):
            if f.is_file():
                stage(dev, f"/spiffs/{f.relative_to(SPIFFS_DATA)}", f.read_bytes())
    print(f"    [{time.strftime('%H:%M:%S')}] {task} {arm} r{run_idx}: staging", flush=True)
    # inputs
    staged = []
    for rel, data in inputs:
        sent = stage_if_changed(dev, f"/spiffs/{rel}", data)
        staged.append((rel, len(data)) if sent else (rel, len(data), "unchanged"))
    # skills as prompt-only Markdown skills, prefixed so they can be cleared
    skills = []
    if arm in ("skill", "lua"):
        for name, text in skill_files(task):
            path = f"/spiffs/skills/sb-{name[:40]}.md"
            stage(dev, path, text.encode())
            skills.append((name, len(text)))
    if arm == "luaskill":
        for lib in LUA_LIBS.get(task, []):
            d = SPIFFS_DATA / "skills" / lib
            for f in sorted(d.rglob("*")):
                if f.is_file():
                    rel = f.relative_to(SPIFFS_DATA)
                    stage(dev, f"/spiffs/{rel}", f.read_bytes())
                    skills.append((str(rel), f.stat().st_size))
    set_lua(dev, arm in ("lua", "luaskill"))
    up_before, _ = uptime(dev)

    prompt = preamble(task, arm) + task_prompt(task)
    print(f"    [{time.strftime('%H:%M:%S')}] turn starts", flush=True)
    t0 = time.time()
    err, trace = None, {}
    try:
        reply, secs, prompt_bytes, trace = chat_traced(dev, prompt, chat_id, timeout=900)
    except ChatTimeoutTrace as e:
        reply, secs, prompt_bytes, err, trace = None, e.secs, None, str(e), e.trace
    except (ChatTimeout, ChatTruncated) as e:
        reply, secs, prompt_bytes, err = None, time.time() - t0, None, str(e)

    # Did the device survive the turn as configured? A reboot loses the arm's
    # switch state (now persisted, but still recorded) and the turn itself.
    up_after, reset_reason = uptime(dev)
    lua_after = strip_logs(dev.cmd("lua_tools", wait=0.5, timeout=10))
    # a reboot shows as uptime going backwards; without the uptime command, a log
    # timestamp smaller than the uptime at the start of the turn proves the same
    raw_text = trace.get("raw_log", "") if trace else ""
    if up_before is not None and up_after is not None:
        rebooted = up_after < up_before
    else:
        stamps = [int(x) for x in re.findall(r"^[IWE] \((\d+)\)", raw_text, re.M)]
        rebooted = bool(stamps) and up_before is not None and min(stamps) < up_before
    # panic markers are a fallback for firmware without the uptime command; the
    # model's own text can quote them, so they never override a good uptime pair
    if up_before is None or up_after is None:
        if re.search(r"^Guru Meditation Error|^Backtrace: 0x|^rst:0x", raw_text, re.M):
            rebooted = True
    raw = trace.pop("raw_log", None) if trace else None
    if raw is not None:
        LOG_DIR.mkdir(parents=True, exist_ok=True)
        logf = LOG_DIR / f"{tag}_{task}_{arm}_{model}_r{run_idx}.log"
        n = 2
        while logf.exists():                     # a repeated run keeps both logs
            logf = LOG_DIR / f"{tag}_{task}_{arm}_{model}_r{run_idx}_a{n}.log"; n += 1
        logf.write_text(raw)

    # outputs
    ws = pathlib.Path(tempfile.mkdtemp(prefix=f"sb_{task}_{arm}_"))
    for rel, data in env_files(task):          # verifiers may re-read inputs
        p = ws / rel; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data)
    print(f"    [{time.strftime('%H:%M:%S')}] pulling outputs", flush=True)
    pulled, pull_errors, outputs = {}, [], {}
    time.sleep(1.0)                                  # let the console finish the turn's logs
    listed = ls(dev, "output/")
    for name in verifier_outputs(task):
        if name not in listed:
            listed.update({k: v for k, v in ls(dev, name).items()})
    keep = DATA / "outputs" / tag / task / arm / f"r{run_idx}"      # every pulled file, whole, for rescoring
    shutil.rmtree(keep, ignore_errors=True)
    for name, size in sorted(listed.items()):
        data = pull(dev, f"/spiffs/{name}", size)
        if data is not None:
            for root in (ws, keep):
                p = root / name; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data)
            pulled[name] = len(data)
            outputs[name] = data[:32768].decode(errors="replace")
        else:
            pull_errors.append(f"{name} listed at {size} B but not read back")
    scripts = {name: cat(dev, f"/spiffs/{name}") for name in ls(dev, "scripts/")}

    print(f"    [{time.strftime('%H:%M:%S')}] verifying", flush=True)
    reward, passed, total, vlog = verify(task, ws)
    fs_errors = re.findall(r"short write \(storage full\?\)|Error: wrote \d+ of \d+ bytes[^\n]*|cannot open file for writing[^\n]*", raw_text)
    if fs_errors:
        print(f"    WARNING flash write failed during the turn: {fs_errors[:2]}", flush=True)
    rec = dict(tag=tag, task=task, arm=arm, model=model, run=run_idx, reward=reward, fs_write_errors=fs_errors[:5],
               passed=passed, total=total, wall_s=round(secs, 1), prompt_bytes=prompt_bytes,
               staged=staged, skills=skills, pulled=pulled, pull_errors=pull_errors, outputs=outputs,
               outputs_dir=str(keep.relative_to(DATA)), error=err, trace=trace,
               reply=(reply or "")[:1500], scripts=scripts, verifier_tail=vlog[-1500:],
               rebooted=rebooted, reset_reason=reset_reason, uptime_before_ms=up_before, uptime_after_ms=up_after,
               lua_after=("on" if "lua_tools=on" in lua_after else "off" if "lua_tools=off" in lua_after else None))
    with OUT.open("a") as fh:
        fh.write(json.dumps(rec) + "\n")
    shutil.rmtree(ws, ignore_errors=True)
    print(f"  {task:<34} {arm:<5} {model:<16} r{run_idx} reward={reward} tests={passed}/{total} "
          f"{secs:5.0f}s calls={trace.get('llm_calls')} up={trace.get('up_bytes')} lua={len(trace.get('lua_runs') or [])} "
          f"files={list(pulled)} {('ERR '+err) if err else ''}")
    return rec


def verifier_outputs(task):
    """Output paths the verifier names, relative to the task root."""
    txt = "".join(p.read_text() for p in (SB / "tasks" / task / "verifier").glob("*.py"))
    names = set(getattr(SB_TASKS.get(task), "OUTPUTS", []))   # outputs a task module names itself
    for root in FEASIBLE[task]["roots"]:
        for m in re.findall(re.escape(root) + r"([A-Za-z0-9_./-]+\.(?:json|csv|md|txt|obj|dot))", txt):
            names.add(m)
    return sorted(names)


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "list":
        for t, s in FEASIBLE.items():
            print(f"{t:<36} {s['note']}")
        return
    tasks, arms, k, model, tag = list(FEASIBLE), ["nosk", "skill", "lua", "luaskill"], 1, "gpt-5.4", "dev"
    runs = None                      # runs=2,3 repeats only those run indices
    for a in sys.argv[1:]:
        key, _, val = a.partition("=")
        if key == "task": tasks = val.split(",")
        elif key == "arm": arms = val.split(",")
        elif key == "k": k = int(val)
        elif key == "runs": runs = [int(x) for x in val.split(",")]
        elif key == "model": model = val
        elif key == "tag": tag = val
    try:
        import pytest  # noqa: F401  the verifier runs under this interpreter
    except ImportError:
        raise SystemExit(f"{sys.executable} has no pytest: run the harness with the analysis Python, not the ESP-IDF one")
    dev = Device(settle=3.0)
    try:
        info = set_model(dev, model)
        print("device:", strip_logs(info).splitlines()[0])
        for task in tasks:
            for arm in arms:
                if arm == "luaskill" and task not in LUA_LIBS:
                    continue
                for r in (runs or range(1, k + 1)):
                    try:
                        rec = run_one(dev, task, arm, model, r, tag)
                        if rec.get("rebooted"):
                            # the device lost the turn (and, before persistence, the arm switch):
                            # the record stays as evidence, marked invalid, and the run repeats once
                            print(f"  {task} {arm} r{r}: device rebooted ({rec.get('reset_reason')}), repeating")
                            rec["invalid"] = "rebooted"
                            _mark_last_record_invalid(tag, task, arm, model, r)
                            rec2 = run_one(dev, task, arm, model, r, tag)
                            if rec2.get("rebooted"):
                                print(f"  {task} {arm} r{r}: rebooted again, keeping the record as is")
                    except Exception as e:  # noqa: BLE001
                        print(f"  {task} {arm} r{r}: harness error {e}; retrying once")
                        try:
                            run_one(dev, task, arm, model, r, tag)
                            continue
                        except Exception as e2:  # noqa: BLE001
                            e = e2
                        print(f"  {task} {arm} r{r}: harness error again {e}")
                        with OUT.open("a") as fh:
                            fh.write(json.dumps(dict(tag=tag, task=task, arm=arm, model=model, run=r,
                                                     reward=None, error=f"harness: {e}")) + "\n")
    finally:
        dev.close()
    print("wrote", OUT)


if __name__ == "__main__":
    main()
