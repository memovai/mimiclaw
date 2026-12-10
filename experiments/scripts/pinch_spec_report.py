#!/usr/bin/env python3
"""Chapter 5 analysis, exactly as pre-registered (notes/ch5-pinchbench-prereg-zh.md, section 8).

Unit of analysis is the task: each task's three trials are averaged per arm,
arms are compared pairwise on the same tasks, and 95% intervals come from a
bootstrap over tasks (10,000 resamples, fixed seed).

  H1  A2 vs A0: calls per task fall (upper CI bound < 0)
  H2  A2 vs A0: mean score not worse (lower CI bound >= -0.05)
  H3  A2 vs A1: calls still fall (the saving is not the prompt alone)
  H4  A3 vs A2 under faults: open-loop scores lower or commits more after failures
  H5  as the fault rate rises, A2's acceptance length L falls and its saving shrinks

Usage: pinch_spec_report.py tag=<prefix> [model=gpt-5.4] [fault=0]
"""
import collections
import json
import pathlib
import sys

import numpy as np

DATA = pathlib.Path(__file__).resolve().parent.parent / "data" / "pinch_spec.jsonl"
MARGIN = -0.05
RNG = np.random.default_rng(20260923)


def load(tag, model=None, fault=None):
    rows = [json.loads(l) for l in DATA.open() if l.strip()]
    rows = [r for r in rows if str(r.get("tag", "")).startswith(tag) and r.get("score") is not None
            and not r.get("rebooted") and (model is None or r.get("model") == model)
            and (fault is None or r.get("fault", 0) == fault)]
    return rows


def per_task(rows, key):
    """{arm: {task: mean over trials of key}}"""
    acc = collections.defaultdict(lambda: collections.defaultdict(list))
    for r in rows:
        v = r.get(key)
        if v is not None:
            acc[r["arm"]][r["task"]].append(float(v))
    return {a: {t: float(np.mean(v)) for t, v in d.items()} for a, d in acc.items()}


def paired(pt, a, b, n=10000):
    """mean(a - b) over tasks present in both, with a bootstrap 95% CI."""
    tasks = sorted(set(pt.get(a, {})) & set(pt.get(b, {})))
    if not tasks:
        return None
    d = np.array([pt[a][t] - pt[b][t] for t in tasks])
    boots = d[RNG.integers(0, len(d), size=(n, len(d)))].mean(axis=1)
    return dict(n=len(tasks), mean=float(d.mean()), lo=float(np.percentile(boots, 2.5)),
                hi=float(np.percentile(boots, 97.5)), ref=float(np.mean([pt[b][t] for t in tasks])))


def acceptance(rows, arm):
    L, stops, plans = [], 0, 0
    for r in rows:
        if r["arm"] != arm:
            continue
        for p in r.get("plans") or []:
            plans += 1
            L.append(p["committed"])
            stops += p["failed_at"] > 0
    return dict(plans=plans, mean_L=float(np.mean(L)) if L else None, guard_stops=stops,
                plan_turn_share=None)


def main():
    args = dict(a.partition("=")[::2] for a in sys.argv[1:] if "=" in a)
    tag = args.get("tag", "p5_test")
    model = args.get("model")
    fault = int(args["fault"]) if "fault" in args else None
    rows = load(tag, model, fault)
    if not rows:
        sys.exit("no rows")
    arms = sorted({r["arm"] for r in rows})
    calls = per_task(rows, "llm_calls")
    score = per_task(rows, "score")
    up = per_task(rows, "up_bytes")
    wall = per_task(rows, "wall_s")
    print(f"tag={tag} model={model} fault={fault} runs={len(rows)} tasks={len({r['task'] for r in rows})}")
    print(f"\n{'arm':<6}{'tasks':>6}{'score':>8}{'pass':>7}{'calls':>8}{'up KB':>8}{'wall s':>8}{'plans/run':>10}{'L':>6}")
    for a in arms:
        rs = [r for r in rows if r["arm"] == a]
        acc = acceptance(rows, a)
        print(f"{a:<6}{len(calls.get(a, {})):>6}{np.mean(list(score[a].values())):>8.3f}"
              f"{np.mean([r['score'] >= 0.5 for r in rs]):>7.2f}{np.mean(list(calls[a].values())):>8.1f}"
              f"{np.mean(list(up[a].values())) / 1024:>8.0f}{np.mean(list(wall[a].values())):>8.0f}"
              f"{acc['plans'] / max(1, len(rs)):>10.2f}{(acc['mean_L'] or 0):>6.2f}")

    def show(name, res, unit, better):
        if not res:
            print(f"{name}: n/a")
            return
        print(f"{name}: {res['mean']:+.3f} {unit} [{res['lo']:+.3f}, {res['hi']:+.3f}] over {res['n']} tasks "
              f"(reference mean {res['ref']:.3f}); {better}")

    print("\nconfirmatory tests")
    r1 = paired(calls, "A2", "A0")
    show("H1 calls A2-A0", r1, "calls", "SUPPORTED" if r1 and r1["hi"] < 0 else "not supported")
    r2 = paired(score, "A2", "A0")
    show("H2 score A2-A0", r2, "", "NON-INFERIOR" if r2 and r2["lo"] >= MARGIN else "non-inferiority not shown")
    r3 = paired(calls, "A2", "A1")
    show("H3 calls A2-A1", r3, "calls", "SUPPORTED" if r3 and r3["hi"] < 0 else "not supported")
    r4 = paired(score, "A3", "A2")
    show("H4 score A3-A2", r4, "", "(only meaningful with fault>0)")
    print("\nexploratory")
    for a, b in (("A1", "A0"), ("A3", "A0")):
        show(f"calls {a}-{b}", paired(calls, a, b), "calls", "")
        show(f"score {a}-{b}", paired(score, a, b), "", "")
    for a in arms:
        print(a, "acceptance", acceptance(rows, a))
    cats = sorted({r["category"] for r in rows})
    print("\nper category mean score / calls")
    for c in cats:
        line = f"  {c:<18}"
        for a in arms:
            ts = [t for t in score.get(a, {}) if any(r["task"] == t and r["category"] == c for r in rows)]
            if ts:
                line += f" {a}:{np.mean([score[a][t] for t in ts]):.2f}/{np.mean([calls[a][t] for t in ts]):.1f}"
        print(line)


if __name__ == "__main__":
    main()
