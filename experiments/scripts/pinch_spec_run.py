#!/usr/bin/env python3
"""Chapter 5: guarded plans on the adapted PinchBench suite, on the device.

Implements the pre-registration in mimiclawthesis/notes/ch5-pinchbench-prereg-zh.md:
  * arms differ only by persisted device switches (exp ...) and a fixed
    one-paragraph prompt note; every switch is set and read back per run;
  * before every run the task's inputs are re-staged (byte-count read-back) and
    every file the task names is removed, so a trial cannot inherit an earlier
    trial's output (the defect of the chapter-3 runner, which staged once and
    let outputs persist across repeats);
  * arms are rotated within each (task, trial), so time-of-day effects spread
    over arms rather than landing on one;
  * uptime is read before and after every run; a reboot invalidates the run and
    it is repeated once;
  * grading is PinchBench's own automated grader or the chapter-3 judge
    (Gemini 2.5 Flash, temperature 0), identical for all arms;
  * each run's raw serial log is kept.

Usage:
  pinch_spec_run.py split=dev|test|sweep|<task,...> arms=A0,A1,A2,A3 k=3 model=gpt-5.4
                    tag=<name> [fault=0] [dry]
Records: experiments/data/pinch_spec.jsonl
"""
import json
import os
import pathlib
import re
import shutil
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import skillsbench_run as sbr  # noqa: E402  (stage/cat/ls/rm/set_model/chat_traced/uptime)
from mimi_serial import Device, strip_logs  # noqa: E402

PB = pathlib.Path(os.environ.get("PINCHBENCH_DIR", "../pinchbench")).resolve()
SPLIT = HERE.parent / "reference" / "ch5-pinch-split.json"
OUT = HERE.parent / "data" / "pinch_spec.jsonl"
LOGS = HERE.parent / "data" / "logs_pinch_spec"

# ---- arms (the only differences between conditions) -------------------------
EFFICIENCY = "[Efficiency note] Each model turn costs a network round trip on this device. Use as few turns as you can: "
BATCH = EFFICIENCY + ("when several tool calls do not depend on each other's results, issue them together in the "
                      "same response (up to 4 per response).\n\n")
PLAN = EFFICIENCY + ("when you can predict several tool calls in a row, run them in one step with run_plan "
                     "(up to {k} steps), adding expect checks where a step could fail.\n\n")
ARMS = {
    "A0":   dict(plan="off", k=8, guards="on",  note=""),
    "A1":   dict(plan="off", k=8, guards="on",  note=BATCH),
    "A2":   dict(plan="on",  k=8, guards="on",  note=PLAN),
    "A3":   dict(plan="on",  k=8, guards="off", note=PLAN),
    "A2k1": dict(plan="on",  k=1, guards="on",  note=PLAN),
    "A2k2": dict(plan="on",  k=2, guards="on",  note=PLAN),
    "A2k4": dict(plan="on",  k=4, guards="on",  note=PLAN),
}
WORKSPACE = ("[Workspace note] Your files live under /spiffs/. Read and write using absolute paths, "
             "e.g. /spiffs/<filename>. Any file the task calls `<name>` is at /spiffs/<name>.\n\n")

PLAN_RE = re.compile(r"plan: n=(\d+) ran=(\d+) committed=(\d+) failed_at=(-?\d+) failures=(\d+) cap=(\d+) guards=(\w+)")
FAULT_RE = re.compile(r"fault: injected into (\w+)")


# ---- PinchBench task and grading --------------------------------------------
sys.path.insert(0, str(PB / "scripts"))
if "GOOGLE_API_KEY" in os.environ:
    os.environ.setdefault("GEMINI_API_KEY", os.environ["GOOGLE_API_KEY"])


def load_task(task_id):
    from lib_tasks import TaskLoader  # type: ignore
    return TaskLoader(PB / "tasks").load_task(PB / "tasks" / f"{task_id}.md")


def task_sessions(task_id, task):
    """PinchBench multi-session tasks keep their prompts in the frontmatter `sessions`
    list and put only a placeholder in the body; single-session tasks give one entry."""
    import yaml
    text = (PB / "tasks" / f"{task_id}.md").read_text()
    fm = yaml.safe_load(text.split("---", 2)[1]) or {}
    if fm.get("multi_session") and fm.get("sessions"):
        return [dict(prompt=x["prompt"], new=bool(x.get("new_session"))) for x in fm["sessions"]]
    return [dict(prompt=task.prompt, new=False)]


def task_inputs(task):
    """[(dest_name, bytes)] exactly as the chapter-3 runner staged them."""
    out = []
    for wf in (getattr(task, "workspace_files", None) or []):
        if wf.get("source"):
            src = PB / "assets" / wf["source"]
            if not src.exists():
                continue
            out.append(((wf.get("dest") or pathlib.Path(wf["source"]).name), src.read_bytes()))
        elif wf.get("content") is not None:
            dest = pathlib.Path(wf.get("path") or wf.get("dest") or "input.txt").name
            out.append((dest, wf["content"].encode()))
    return [(pathlib.Path(d).name, b) for d, b in out]


def named_files(task):
    return sorted(set(re.findall(r"([\w\-]+\.(?:md|csv|json|txt|py|yaml|yml|log))", task.prompt)))


def judge(task, ws, final, prompt_text=None):
    """Chapter-3 judge, verbatim in substance: Gemini 2.5 Flash, temperature 0."""
    import litellm
    from lib_grading import _format_grading_criteria  # type: ignore
    files_txt = ""
    for p in sorted(ws.iterdir()):
        if p.is_file():
            files_txt += f"\n\n=== {p.name} ===\n" + p.read_text(errors="replace")[:6000]
    rubric = getattr(task, "llm_judge_rubric", None) or _format_grading_criteria(task)
    prompt = (f"You are grading an agent on a task. Task prompt:\n{prompt_text or task.prompt}\n\n"
              f"Rubric:\n{rubric}\n\nAgent final message:\n{(final or '')[:2000]}\n\n"
              f"Workspace files produced:{files_txt}\n\n"
              "Score the agent 0.0 to 1.0 for how well it satisfies the rubric. "
              "Reply with ONLY a JSON object: {\"score\": <float>, \"reason\": \"...\"}.")
    for attempt in range(4):
        try:
            r = litellm.completion(model="gemini/gemini-2.5-flash", messages=[{"role": "user", "content": prompt}],
                                   temperature=0.0, timeout=90)
            txt = r.choices[0].message.content
            m = re.search(r"\{.*\}", txt, re.S)
            j = json.loads(m.group(0))
            return float(j.get("score", 0.0)), str(j.get("reason", ""))[:300]
        except Exception as e:  # noqa: BLE001
            if attempt == 3:
                return None, "judge failed: " + str(e)[:120]
            time.sleep(4)


def grade(task, ws, final, wall, finals=None, prompt_text=None):
    from lib_grading import _grade_automated  # type: ignore
    ex = {"status": "completed", "workspace": str(ws), "duration": wall,
          "transcript": [{"type": "message", "message": {"role": "assistant",
                                                          "content": [{"type": "text", "text": f or ""}]}}
                         for f in (finals if finals is not None else [final])]}
    gt = task.grading_type
    if gt == "automated":
        res = _grade_automated(task, ex, skill_dir=PB)
        return res.score, str(getattr(res, "notes", ""))[:300], gt
    s, why = judge(task, ws, final, prompt_text)
    if gt == "hybrid" and s is not None:
        auto = _grade_automated(task, ex, skill_dir=PB)
        s = 0.5 * s + 0.5 * auto.score
    return s, why, gt


# ---- device ----------------------------------------------------------------
def set_arm(dev, arm, fault):
    a = ARMS[arm]
    want = f"plan={a['plan']} k={a['k']} guards={a['guards']} fault={fault} lua=off"
    for _ in range(4):
        out = strip_logs(dev.cmd(f"exp {want}", wait=0.6, timeout=15))
        m = re.search(r"EXP plan=(\w+) k=(\d+) guards=(\w+) fault=(\d+) injected=(\d+) lua=(\w+)", out)
        if m and (m.group(1), int(m.group(2)), m.group(3), int(m.group(4)), m.group(6)) == \
                (a["plan"], a["k"], a["guards"], fault, "off"):
            return int(m.group(5))
        time.sleep(0.5)
    raise RuntimeError(f"arm switches did not take: {want}")


def mem_off(dev):
    for _ in range(3):
        out = strip_logs(dev.cmd("mem_level 0", wait=0.8, timeout=15))
        chk = strip_logs(dev.cmd("mem_level", wait=0.8, timeout=15))
        m = re.search(r"memory level: (L\d)", chk)
        if m and m.group(1) == "L0":
            return m.group(0)
    raise RuntimeError("memory level did not take")


BASELINE = {}      # file -> size at session start; restored before every run


def snapshot(dev):
    BASELINE.clear()
    BASELINE.update(sbr.ls(dev, ""))
    BASELINE["__memory__"] = sbr.cat(dev, "/spiffs/memory/MEMORY.md", expect_size=BASELINE.get("memory/MEMORY.md")) or ""


def restore(dev):
    """Delete every file the previous run created and put MEMORY.md back."""
    now = sbr.ls(dev, "")
    for name in now:
        if name not in BASELINE:
            sbr.rm(dev, f"/spiffs/{name}")
    if now.get("memory/MEMORY.md") != BASELINE.get("memory/MEMORY.md"):
        sbr.stage(dev, "/spiffs/memory/MEMORY.md", BASELINE["__memory__"].encode())


def run_one(dev, task_id, arm, trial, model, tag, fault):
    task = load_task(task_id)
    sessions = task_sessions(task_id, task)
    prompt_text = "\n\n".join(f"[Session {i + 1}]\n{x['prompt']}" for i, x in enumerate(sessions)) \
        if len(sessions) > 1 else task.prompt
    inputs = task_inputs(task)
    names = sorted(set(named_files(task)) | {d for d, _ in inputs}
                   | set(re.findall(r"([\w\-]+\.(?:md|csv|json|txt|py|yaml|yml|log))", prompt_text)))
    # clean slate: nothing an earlier run created, or the task names, may survive
    restore(dev)
    for fn in names:
        sbr.rm(dev, f"/spiffs/{fn}")
    mem = mem_off(dev)
    for dest, data in inputs:
        sbr.stage(dev, f"/spiffs/{dest}", data)
    injected0 = set_arm(dev, arm, fault)
    chat_id = f"p5_{arm}_{trial}"
    dev.cmd(f"session_clear {chat_id}", wait=0.5)
    up0, _ = sbr.uptime(dev)

    t0 = time.time()
    err, trace, final, finals, prompt_bytes = None, {}, None, [], None
    cid = chat_id
    for si, sess in enumerate(sessions):
        if si > 0 and sess["new"]:                  # the task asks for a fresh session
            cid = f"{chat_id}_s{si + 1}"
            dev.cmd(f"session_clear {cid}", wait=0.5)
        prompt = WORKSPACE + ARMS[arm]["note"].format(k=ARMS[arm]["k"]) + sess["prompt"]
        try:
            f_, secs, pb, tr = sbr.chat_traced(dev, prompt, cid, timeout=(task.timeout_seconds or 300) + 120)
        except sbr.ChatTimeoutTrace as e:
            f_, tr, pb, err = None, e.trace, None, str(e)
        finals.append(f_)
        final = f_
        prompt_bytes = pb if prompt_bytes is None else prompt_bytes
        for key in ("llm_calls", "up_bytes", "llm_ms", "failed_calls"):
            trace[key] = (trace.get(key) or 0) + (tr.get(key) or 0)
        trace["tools"] = (trace.get("tools") or []) + (tr.get("tools") or [])
        trace["warnings"] = ((trace.get("warnings") or []) + (tr.get("warnings") or []))[:200]
        trace["raw_log"] = (trace.get("raw_log") or "") + (tr.get("raw_log") or "")
        if err:
            break
    wall = time.time() - t0
    up1, reset_reason = sbr.uptime(dev)
    injected1 = set_arm(dev, arm, fault) if fault else injected0
    raw = trace.pop("raw_log", "") if trace else ""
    rebooted = up0 is not None and up1 is not None and up1 < up0

    plans = []
    for m in PLAN_RE.finditer(raw):
        g = m.groups()
        plans.append(dict(n=int(g[0]), ran=int(g[1]), committed=int(g[2]), failed_at=int(g[3]),
                          failures=int(g[4]), cap=int(g[5]), guards=g[6]))
    faults = FAULT_RE.findall(raw)

    ws = pathlib.Path(tempfile.mkdtemp(prefix=f"p5_{task_id}_"))
    pulled, pull_errors = {}, []
    listing = sbr.ls(dev, "")
    # every file the run created (any path, e.g. src/main.py or .gitignore), plus the
    # task's named files and inputs, which a run may have rewritten
    wanted = [n for n in listing if n not in BASELINE] + [n for n in names if n in listing and n in BASELINE]
    if len(sessions) > 1 and listing.get("memory/MEMORY.md") != BASELINE.get("memory/MEMORY.md"):
        wanted.append("memory/MEMORY.md")         # multi-session tasks may grade what the agent remembered
    for fn in sorted(set(wanted)):
        if fn.startswith(("config/", "sessions/", "skills/", "lua-api/")) or \
                (fn.startswith("memory/") and not (len(sessions) > 1 and fn == "memory/MEMORY.md")):
            continue
        body = sbr.cat(dev, f"/spiffs/{fn}", expect_size=listing[fn])
        if body is None:
            pull_errors.append(fn)
            continue
        dst = ws / fn
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(body)
        pulled[fn] = len(body)
    score, why, gt = grade(task, ws, final, wall, finals, prompt_text)
    shutil.rmtree(ws, ignore_errors=True)

    LOGS.mkdir(parents=True, exist_ok=True)
    logf = LOGS / f"{tag}_{task_id}_{arm}_t{trial}.log"
    n = 2
    while logf.exists():
        logf = LOGS / f"{tag}_{task_id}_{arm}_t{trial}_a{n}.log"
        n += 1
    logf.write_text(raw)

    rec = dict(tag=tag, task=task_id, category=task.category, arm=arm, trial=trial, model=model, fault=fault,
               score=score, judge_reason=why, grading=gt, wall_s=round(wall, 1), prompt_bytes=prompt_bytes,
               error=err, final_len=len(final or ""), pulled=pulled, pull_errors=pull_errors,
               llm_calls=trace.get("llm_calls"), up_bytes=trace.get("up_bytes"), llm_ms=trace.get("llm_ms"),
               failed_calls=trace.get("failed_calls"), tools=trace.get("tools"), warnings=trace.get("warnings"),
               plans=plans, faults=len(faults), sessions=len(sessions), faults_device=injected1 - injected0 if fault else 0,
               rebooted=rebooted, reset_reason=reset_reason, log=logf.name, memory=mem,
               ts=time.strftime("%Y-%m-%dT%H:%M:%S"))
    with OUT.open("a") as f:
        f.write(json.dumps(rec, ensure_ascii=False) + "\n")
    L = [p["committed"] for p in plans]
    print(f"  {task_id[:34]:<34} {arm:<5} t{trial} score={score} calls={rec['llm_calls']} "
          f"up={(rec['up_bytes'] or 0) // 1024}KB wall={wall:.0f}s plans={len(plans)} L={L} faults={len(faults)}"
          f"{' REBOOT' if rebooted else ''}{' ERR ' + err[:40] if err else ''}", flush=True)
    return rec


def main():
    sys.stdout.reconfigure(line_buffering=True)
    args = dict(a.partition("=")[::2] for a in sys.argv[1:] if "=" in a)
    split = json.loads(SPLIT.read_text())
    sel = args.get("split", "dev")
    tasks = {"dev": split["dev"], "test": split["test"], "sweep": split["sweep_subset"]}.get(sel, sel.split(","))
    arms = args.get("arms", "A0,A1,A2,A3").split(",")
    k = int(args.get("k", 3))
    model = args.get("model", "gpt-5.4")
    tag = args.get("tag", f"p5_{sel}")
    fault = int(args.get("fault", 0))
    if "dry" in sys.argv:
        for t in tasks:
            task = load_task(t)
            print(t, task.category, task.grading_type, [d for d, _ in task_inputs(task)], named_files(task))
        return
    dev = Device(settle=3.0)
    print("device:", strip_logs(sbr.set_model(dev, model)).splitlines()[0])
    print("memory:", mem_off(dev))
    snapshot(dev)
    print("baseline files:", len(BASELINE) - 1)
    stray = [n for n in BASELINE if n != "__memory__" and not n.startswith(("config/", "lua-api/", "memory/", "skills/"))]
    if stray:
        raise SystemExit(f"device holds files from an earlier session, clean them first: {stray}")
    try:
        _run_all(dev, tasks, arms, k, model, tag, fault)
    finally:
        restore(dev)          # leave the device as the session found it


def _run_all(dev, tasks, arms, k, model, tag, fault):
    for ti, t in enumerate(tasks):
        for trial in range(1, k + 1):
            order = arms[trial - 1:] + arms[:trial - 1]          # rotate arm order per trial
            for arm in order:
                try:
                    rec = run_one(dev, t, arm, trial, model, tag, fault)
                    if rec.get("rebooted"):
                        print(f"  {t} {arm} t{trial}: device rebooted, repeating")
                        run_one(dev, t, arm, trial, model, tag + "_rerun", fault)
                except Exception as e:  # noqa: BLE001
                    print(f"  {t} {arm} t{trial}: harness error {e}")
                    with OUT.open("a") as f:
                        f.write(json.dumps(dict(tag=tag, task=t, arm=arm, trial=trial, model=model, fault=fault,
                                                score=None, error=f"harness: {e}")) + "\n")


if __name__ == "__main__":
    main()
