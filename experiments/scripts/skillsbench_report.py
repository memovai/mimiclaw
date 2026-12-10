#!/usr/bin/env python3
"""Summarise skillsbench.jsonl: task x arm x model, with the device trace.

Reward is the benchmark's own all-or-nothing verdict; tests is the share of
the task's pytest cases that passed, which is the graded signal the chapter
also reports. Calls, upload and Lua runs come from the device log of each run.

Usage: skillsbench_report.py [tag=prefix] [model=name]
"""
import collections
import json
import pathlib
import sys

DATA = pathlib.Path(__file__).resolve().parent.parent / "data" / "skillsbench.jsonl"


def main():
    tag_prefix, model = None, None
    for a in sys.argv[1:]:
        k, _, v = a.partition("=")
        if k == "tag":
            tag_prefix = v
        elif k == "model":
            model = v
    rows = [json.loads(l) for l in DATA.open() if l.strip()]
    rows = [r for r in rows if not r.get("invalid")]
    rows = [r for r in rows if (not tag_prefix or str(r.get("tag", "")).startswith(tag_prefix))
            and (not model or r.get("model") == model)]
    if not rows:
        sys.exit("no rows")

    by = collections.defaultdict(list)
    for r in rows:
        by[(r["task"], r["arm"], r.get("model"))].append(r)

    def m(xs):
        xs = [x for x in xs if x is not None]
        return sum(xs) / len(xs) if xs else None

    def f(v, fmt):
        return fmt.format(v) if v is not None else "  -  "

    print(f"{'task':<32} {'arm':<9} {'model':<17} {'n':>2} {'reward':>7} {'tests':>7} {'calls':>6} "
          f"{'up KB':>7} {'wall s':>7} {'lua':>4} {'cap':>4} {'err':>4}")
    print("-" * 118)
    for (task, arm, mdl), rs in sorted(by.items()):
        rew = m([r.get("reward") for r in rs])
        tests = m([(r["passed"] / r["total"]) for r in rs if r.get("total")])
        tr = [r.get("trace") or {} for r in rs]
        calls = m([t.get("llm_calls") for t in tr])
        up = m([t.get("up_bytes") for t in tr])
        wall = m([r.get("wall_s") for r in rs])
        lua = m([len(t.get("lua_runs") or []) for t in tr])
        cap = sum(1 for t in tr if (t.get("llm_calls") or 0) >= 24)
        err = sum(1 for r in rs if r.get("error"))
        print(f"{task[:32]:<32} {arm:<9} {str(mdl)[:17]:<17} {len(rs):>2} {f(rew, '{:7.2f}')} {f(tests, '{:7.2f}')} "
              f"{f(calls, '{:6.1f}')} {f(up / 1024 if up else None, '{:7.1f}')} {f(wall, '{:7.0f}')} "
              f"{f(lua, '{:4.1f}')} {cap:>4} {err:>4}")

    print("\nper-arm means over tasks:")
    arms = collections.defaultdict(list)
    for (task, arm, mdl), rs in by.items():
        arms[(arm, mdl)].append((m([r.get("reward") for r in rs]) or 0,
                                 m([(r["passed"] / r["total"]) for r in rs if r.get("total")]) or 0))
    for (arm, mdl), v in sorted(arms.items()):
        print(f"  {arm:<9} {str(mdl):<17} tasks={len(v):>2} reward={sum(x for x, _ in v) / len(v):.2f} "
              f"tests={sum(y for _, y in v) / len(v):.2f}")

    print("\nfailures and how they failed:")
    for r in rows:
        if r.get("reward") != 1:
            t = r.get("trace") or {}
            why = r.get("error") or ("iteration cap" if (t.get("llm_calls") or 0) >= 24 else
                                     ("no output file" if not r.get("pulled") else "verifier"))
            print(f"  {r['task'][:28]:<28} {r['arm']:<9} {str(r.get('model'))[:14]:<14} "
                  f"tests={r.get('passed')}/{r.get('total')} {why}")


if __name__ == "__main__":
    main()
