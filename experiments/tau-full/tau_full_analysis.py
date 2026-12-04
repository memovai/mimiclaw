#!/usr/bin/env python3
"""Analysis for tau-full (PROTOCOL.md): task success, paired device-laptop
difference, latency decomposition, call-time fit, independent re-score.

  tau_full_analysis.py            -> results/summary.json, results/plot-data/*.csv
  tau_full_analysis.py --no-rescore

Reads results/device/episodes-*.jsonl, results/laptop/episodes.jsonl and the
saved trajectories under results/<config>/traj/.
"""
import argparse
import csv
import json
import math
import pathlib
import statistics as st
from collections import Counter, defaultdict

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
RES = HERE / "results"
PLOT = RES / "plot-data"
K = 3
B = 10000
RNG = np.random.default_rng(0)


# ------------------------------------------------------------------ loading
def load(config):
    paths = sorted((RES / config).glob("episodes*.jsonl"))
    rows = []
    for p in paths:
        for line in p.read_text().splitlines():
            if line.strip():
                r = json.loads(line)
                r["_file"] = p.name
                rows.append(r)
    return rows


def board_of(r):
    f = r.get("_file", "")
    return f.split("-")[1].split(".")[0] if f.startswith("episodes-") else "laptop"


# ---------------------------------------------------------------- helpers
def comb(n, k):
    return math.comb(n, k) if n >= k else 0


def pass_hat_k(succ_by_task, k):
    vals = [comb(sum(s), k) / comb(len(s), k) for s in succ_by_task.values() if len(s) >= k]
    return float(np.mean(vals)) if vals else None


def desc(xs):
    xs = [x for x in xs if x is not None and not (isinstance(x, float) and math.isnan(x))]
    if not xs:
        return None
    a = np.asarray(xs, dtype=float)
    return {"n": int(a.size), "mean": round(float(a.mean()), 2), "median": round(float(np.median(a)), 2),
            "p10": round(float(np.percentile(a, 10)), 2), "p90": round(float(np.percentile(a, 90)), 2),
            "sd": round(float(a.std(ddof=1)), 2) if a.size > 1 else 0.0, "sum": round(float(a.sum()), 1)}


def boot_ci(values, stat=np.mean, b=B):
    a = np.asarray(values, dtype=float)
    idx = RNG.integers(0, a.size, size=(b, a.size))
    s = np.array([stat(a[i]) for i in idx]) if stat is not np.mean else a[idx].mean(axis=1)
    return [round(float(np.percentile(s, 2.5)), 4), round(float(np.percentile(s, 97.5)), 4)]


def reasoning_of(c):
    r = c.get("reasoning_tokens")
    if r is not None and r >= 0:
        return r
    t, p, o = c.get("total_tokens"), c.get("prompt_tokens"), c.get("completion_tokens")
    if None in (t, p, o) or min(t, p, o) < 0:
        return None
    return t - p - o


# ------------------------------------------------------------ normalisation
def agent_calls(r, config):
    """Uniform per-call records: ms, connect, sent, ttfb, transfer, bytes, tokens."""
    out = []
    if config == "device":
        for i, c in enumerate((r.get("device") or {}).get("calls", [])):
            out.append({"i": i, "call_ms": c.get("call_ms"),
                        "connect_ms": c.get("connect_ms") if c.get("connect_ms", -1) >= 0 else None,
                        "sent_ms": c.get("sent_ms") if c.get("sent_ms", -1) >= 0 else None,
                        "ttfb_ms": c.get("ttfb_ms") if c.get("ttfb_ms", -1) >= 0 else None,
                        "transfer_ms": c.get("transfer_ms") if c.get("transfer_ms", -1) >= 0 else None,
                        "build_ms": c.get("build_ms"), "parse_ms": c.get("parse_ms"),
                        "up_B": c.get("up_B"), "down_B": c.get("down_B"), "status": c.get("status"),
                        "prompt_tokens": c.get("prompt_tokens") if c.get("prompt_tokens", -1) >= 0 else None,
                        "completion_tokens": c.get("completion_tokens") if c.get("completion_tokens", -1) >= 0 else None,
                        "reasoning_tokens": reasoning_of(c)})
    else:
        for i, c in enumerate(r.get("laptop_calls", [])):
            out.append({"i": i, "call_ms": c.get("call_ms"), "connect_ms": c.get("connect_ms"),
                        "sent_ms": c.get("sent_ms"), "ttfb_ms": c.get("ttfb_ms"),
                        "transfer_ms": c.get("transfer_ms"), "build_ms": None,
                        "parse_ms": c.get("parse_ms"), "up_B": c.get("up_B"), "down_B": c.get("down_B"),
                        "status": c.get("status"), "prompt_tokens": c.get("prompt_tokens"),
                        "completion_tokens": c.get("completion_tokens"),
                        "reasoning_tokens": reasoning_of(c)})
    for c in out:
        c["inference_proxy_ms"] = (c["ttfb_ms"] - c["sent_ms"]) if (c["ttfb_ms"] is not None and c["sent_ms"] is not None) else None
        c["upload_ms"] = (c["sent_ms"] - c["connect_ms"]) if (c["sent_ms"] is not None and c["connect_ms"] is not None) else None
        c["ok"] = c.get("status") == 200 and c.get("prompt_tokens") is not None
    return out


def episode_budget(r, config):
    calls = agent_calls(r, config)
    agent = sum(c["call_ms"] or 0 for c in calls)
    user = sum(u.get("ms") or 0 for u in r.get("user_calls", []))
    user_backoff = sum(w["wait_s"] * 1000 for u in r.get("user_calls", []) for w in u.get("backoff_s", []))
    tool = sum(s["env_ms"] for s in r.get("steps", []) if s["action"] != "respond")
    wall = r.get("wall_ms")
    dev_json = sum((c["build_ms"] or 0) + (c["parse_ms"] or 0) for c in calls) if config == "device" else \
        sum(c["parse_ms"] or 0 for c in calls)
    return {"wall_ms": wall, "agent_ms": agent, "tool_ms": tool, "user_ms": user,
            "user_backoff_ms": user_backoff,
            "other_ms": (wall - agent - tool - user) if wall is not None else None,
            "json_build_parse_ms": dev_json, "n_calls": len(calls), "n_steps": len(r.get("steps", [])),
            "n_user_calls": len(r.get("user_calls", []))}


def step_rows(r, config):
    rows = []
    if config == "device":
        for s in (r.get("device") or {}).get("steps", []):
            if "end_us" in s and "start_us" in s:
                rows.append({"i": s["i"], "action": s.get("action"),
                             "kind": "respond" if s.get("action") == "respond" else ("error" if s.get("action") == "llm_error" else "tool"),
                             "step_ms": (s["end_us"] - s["start_us"]) / 1000,
                             "llm_ms": s.get("llm_ms"), "obs_wait_ms": s.get("obs_wait_ms")})
    else:
        for s in r.get("steps", []):
            rows.append({"i": s["i"], "action": s["action"],
                         "kind": "respond" if s["action"] == "respond" else "tool",
                         "step_ms": s["wait_action_ms"] + s["env_ms"] + s.get("send_obs_ms", 0),
                         "llm_ms": s["wait_action_ms"], "obs_wait_ms": s["env_ms"] + s.get("send_obs_ms", 0)})
    return rows


# --------------------------------------------------------------- fit
def ols(X, y):
    X = np.column_stack([np.ones(len(y))] + list(X))
    coef, *_ = np.linalg.lstsq(X, y, rcond=None)
    pred = X @ coef
    ss_res = float(((y - pred) ** 2).sum())
    ss_tot = float(((y - y.mean()) ** 2).sum())
    return coef, 1 - ss_res / ss_tot if ss_tot > 0 else None


def call_fit(calls, target="call_ms"):
    c = [x for x in calls if x["ok"] and x[target] is not None and x["reasoning_tokens"] is not None]
    if len(c) < 10:
        return None
    y = np.array([x[target] for x in c], float)
    p = np.array([x["prompt_tokens"] for x in c], float)
    o = np.array([x["completion_tokens"] + x["reasoning_tokens"] for x in c], float)
    coef, r2 = ols([p, o], y)
    return {"target": target, "n": len(c), "a_ms": round(float(coef[0]), 1),
            "b_ms_per_prompt_token": round(float(coef[1]), 5),
            "c_ms_per_output_token": round(float(coef[2]), 4), "r2": round(r2, 3) if r2 is not None else None}


def matched_offset(dcalls, lcalls, target="call_ms", b=2000):
    """t = a + d*device + b*prompt + c*(completion+reasoning); d = device
    overhead at matched tokens. 95 % CI by bootstrap over episodes."""
    def rows(calls, dev):
        return [(x["_ep"], dev, x["prompt_tokens"], x["completion_tokens"] + x["reasoning_tokens"], x[target])
                for x in calls if x["ok"] and x[target] is not None and x["reasoning_tokens"] is not None]
    R = rows(dcalls, 1) + rows(lcalls, 0)
    if len(R) < 20:
        return None
    eps = sorted({(r[1], r[0]) for r in R})
    by = defaultdict(list)
    for r in R:
        by[(r[1], r[0])].append(r)

    def fit(rs):
        a = np.array([r[1:] for r in rs], float)
        coef, _ = ols([a[:, 0], a[:, 1], a[:, 2]], a[:, 3])
        return coef[1]
    d0 = fit(R)
    dev_eps = [e for e in eps if e[0] == 1]
    lap_eps = [e for e in eps if e[0] == 0]
    ds = []
    for _ in range(b):
        pick = [dev_eps[i] for i in RNG.integers(0, len(dev_eps), len(dev_eps))] + \
               [lap_eps[i] for i in RNG.integers(0, len(lap_eps), len(lap_eps))]
        rs = [r for e in pick for r in by[e]]
        ds.append(fit(rs))
    return {"target": target, "device_minus_laptop_ms": round(float(d0), 1),
            "ci95": [round(float(np.percentile(ds, 2.5)), 1), round(float(np.percentile(ds, 97.5)), 1)],
            "n_calls": len(R)}


# ------------------------------------------------------------- re-score
def rescore(rows, config):
    from tau_bench.envs import get_env
    from tau_bench.types import RESPOND_ACTION_NAME
    envs = {}
    agree, disagree, missing = 0, [], 0
    for r in rows:
        tp = RES / config / "traj" / f"{r['id']}_a{r.get('attempt', 0)}.json"
        if not tp.exists():
            missing += 1
            if r["reward"] != 0:
                disagree.append({"id": r["id"], "recorded": r["reward"], "rescored": None})
            else:
                agree += 1
            continue
        tr = json.loads(tp.read_text())["trajectory"]
        name = r["env"]
        if name not in envs:
            envs[name] = get_env(name, user_strategy="human", user_model="none", task_split="test",
                                 user_provider="none", task_index=0)
        env = envs[name]
        task = env.tasks[r["task_index"]]
        done = any(a.get("done") for a in tr if a["role"] == "action")

        def apply(data, name_, kwargs):
            tool = env.tools_map.get(name_)
            if tool is None:
                return
            try:
                tool.invoke(data=data, **kwargs)
            except Exception:  # noqa: BLE001
                pass
        data = env.data_load_func()
        responds = []
        for a in tr:
            if a["role"] != "action":
                continue
            if a["name"] == RESPOND_ACTION_NAME:
                responds.append(a["kwargs"].get("content", ""))
            else:
                apply(data, a["name"], a["kwargs"])
        gt = env.data_load_func()
        for a in task.actions:
            if a.name != RESPOND_ACTION_NAME and a.name not in env.terminate_tools:
                apply(gt, a.name, a.kwargs)
        ok = data == gt
        for o in task.outputs:
            if not any(o.lower() in c.lower().replace(",", "") for c in responds):
                ok = False
        rs = 1.0 if (ok and done) else 0.0
        if rs == r["reward"]:
            agree += 1
        else:
            disagree.append({"id": r["id"], "recorded": r["reward"], "rescored": rs})
    return {"agree": agree, "disagree": len(disagree), "disagreements": disagree[:50],
            "missing_trajectory": missing}


# ---------------------------------------------------------------- main
def write_csv(name, rows):
    if not rows:
        return
    PLOT.mkdir(parents=True, exist_ok=True)
    keys = list(dict.fromkeys(k for r in rows for k in r))
    with open(PLOT / name, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-rescore", action="store_true")
    args = ap.parse_args()
    sched = json.loads((HERE / "schedule.json").read_text())
    want = {x["id"] for x in sched}
    data = {c: load(c) for c in ("device", "laptop")}
    S = {"protocol": "PROTOCOL.md", "freeze": json.loads((HERE / "freeze.json").read_text())["frozen_utc"]}

    # completeness
    comp = {}
    for c, rows in data.items():
        ids = Counter(r["id"] for r in rows)
        comp[c] = {"retained": len(rows), "scheduled": len(want),
                   "missing": sorted(want - set(ids))[:20], "n_missing": len(want - set(ids)),
                   "duplicates": [i for i, n in ids.items() if n > 1],
                   "unscheduled": sorted(set(ids) - want)}
        if c == "device":
            comp[c]["by_board"] = dict(Counter(board_of(r) for r in rows))
    S["completeness"] = comp

    # task success
    succ = {c: defaultdict(list) for c in data}
    rew = {c: defaultdict(list) for c in data}
    for c, rows in data.items():
        for r in rows:
            succ[c][(r["env"], r["task_index"])].append(1 if r["reward"] >= 1.0 else 0)
            rew[c][(r["env"], r["task_index"])].append(r["reward"])
    ts = {}
    plot_reward = []
    for c in data:
        ts[c] = {}
        for dom in ("retail", "airline", "all"):
            keys = [k for k in succ[c] if dom == "all" or k[0] == dom]
            sub = {k: succ[c][k] for k in keys}
            allr = [x for k in keys for x in rew[c][k]]
            task_means = [np.mean(rew[c][k]) for k in keys]
            ts[c][dom] = {"n_tasks": len(keys), "n_episodes": len(allr),
                          "reward_mean": round(float(np.mean(allr)), 4) if allr else None,
                          "reward_ci95_task_bootstrap": boot_ci(task_means) if task_means else None,
                          **{f"pass^{k}": (round(pass_hat_k(sub, k), 4) if pass_hat_k(sub, k) is not None else None)
                             for k in range(1, K + 1)}}
            plot_reward.append({"config": c, "domain": dom, **{k: v for k, v in ts[c][dom].items()
                                                              if not isinstance(v, list)},
                                "ci_lo": ts[c][dom]["reward_ci95_task_bootstrap"][0] if allr else None,
                                "ci_hi": ts[c][dom]["reward_ci95_task_bootstrap"][1] if allr else None})
    S["task_success"] = ts

    # paired difference
    paired = {}
    for dom in ("retail", "airline", "all"):
        keys = sorted(k for k in succ["device"] if k in succ["laptop"] and (dom == "all" or k[0] == dom))
        if not keys:
            continue
        d_r = [np.mean(rew["device"][k]) - np.mean(rew["laptop"][k]) for k in keys]
        d_p3 = [(1.0 if (len(succ["device"][k]) == K and all(succ["device"][k])) else 0.0) -
                (1.0 if (len(succ["laptop"][k]) == K and all(succ["laptop"][k])) else 0.0) for k in keys]
        d_p1 = [np.mean(succ["device"][k]) - np.mean(succ["laptop"][k]) for k in keys]
        paired[dom] = {"n_tasks": len(keys),
                       "reward_diff": round(float(np.mean(d_r)), 4), "reward_diff_ci95": boot_ci(d_r),
                       "pass1_diff": round(float(np.mean(d_p1)), 4), "pass1_diff_ci95": boot_ci(d_p1),
                       "pass3_diff": round(float(np.mean(d_p3)), 4), "pass3_diff_ci95": boot_ci(d_p3),
                       "tasks_device_better": int(sum(x > 0 for x in d_r)),
                       "tasks_laptop_better": int(sum(x < 0 for x in d_r)),
                       "tasks_equal": int(sum(x == 0 for x in d_r))}
    S["paired_device_minus_laptop"] = paired

    # errors and retries
    errs = {}
    for c, rows in data.items():
        e = {"retained_errors_by_kind": dict(Counter(r.get("error_kind") for r in rows if r.get("error"))),
             "retained_error_examples": [(r["id"], str(r["error"])[:160]) for r in rows if r.get("error")][:10],
             "episodes_retried": sum(1 for r in rows if r.get("n_attempts", 1) > 1),
             "first_attempt_errors_by_kind": dict(Counter((r.get("discarded_attempt") or {}).get("error_kind")
                                                          for r in rows if r.get("n_attempts", 1) > 1)),
             "retry_recovered": sum(1 for r in rows if r.get("n_attempts", 1) > 1 and not r.get("error")),
             "ended_by": dict(Counter(r.get("ended_by") for r in rows)),
             "user_sim_backoffs": sum(len(u.get("backoff_s", [])) for r in rows for u in r.get("user_calls", [])),
             "user_sim_rate_limit_waits": sum(1 for r in rows for u in r.get("user_calls", [])
                                              for w in u.get("backoff_s", []) if w.get("rate_limit"))}
        calls = [x for r in rows for x in agent_calls(r, c)]
        e["agent_calls_total"] = len(calls)
        e["agent_calls_non200"] = sum(1 for x in calls if x.get("status") != 200)
        e["agent_call_status"] = dict(Counter(x.get("status") for x in calls))
        if c == "device":
            e["device_reboots_seen"] = sum(1 for r in rows if (r.get("device") or {}).get("reboot"))
            e["device_done_ack_false"] = sum(1 for r in rows if r.get("device_done_ack") is False)
        errs[c] = e
    S["errors"] = errs

    # latency
    lat = {}
    ep_rows, step_csv, call_csv = [], [], []
    all_calls = {"device": [], "laptop": []}
    for c, rows in data.items():
        buds = []
        steps_all = []
        for r in rows:
            b = episode_budget(r, c)
            b.update({"config": c, "board": board_of(r), "id": r["id"], "env": r["env"],
                      "task_index": r["task_index"], "trial": r["trial"], "reward": r["reward"],
                      "error": bool(r.get("error"))})
            buds.append(b)
            ep_rows.append(b)
            for s in step_rows(r, c):
                s.update({"config": c, "board": board_of(r), "id": r["id"], "env": r["env"]})
                steps_all.append(s)
                step_csv.append(s)
            for x in agent_calls(r, c):
                x.update({"config": c, "board": board_of(r), "_ep": r["id"], "env": r["env"]})
                all_calls[c].append(x)
                call_csv.append({k: v for k, v in x.items()})
        clean = [b for b in buds if not b["error"]]
        L = {"episode": {k: desc([b[k] for b in clean]) for k in
                         ("wall_ms", "agent_ms", "tool_ms", "user_ms", "other_ms", "user_backoff_ms",
                          "json_build_parse_ms", "n_calls", "n_steps", "n_user_calls")}}
        tot = sum(b["wall_ms"] for b in clean)
        L["episode_share_of_wall"] = {k: round(sum(b[k] for b in clean) / tot, 4) if tot else None
                                      for k in ("agent_ms", "tool_ms", "user_ms", "other_ms")}
        L["episode_by_domain"] = {dom: {k: desc([b[k] for b in clean if b["env"] == dom])
                                        for k in ("wall_ms", "agent_ms", "tool_ms", "user_ms", "other_ms")}
                                  for dom in ("retail", "airline")}
        L["step"] = {"all": {k: desc([s[k] for s in steps_all]) for k in ("step_ms", "llm_ms", "obs_wait_ms")}}
        for kind in ("tool", "respond"):
            L["step"][kind] = {k: desc([s[k] for s in steps_all if s["kind"] == kind])
                               for k in ("step_ms", "llm_ms", "obs_wait_ms")}
        ok = [x for x in all_calls[c] if x["ok"]]
        L["call"] = {k: desc([x[k] for x in ok]) for k in
                     ("call_ms", "connect_ms", "upload_ms", "sent_ms", "ttfb_ms", "inference_proxy_ms",
                      "transfer_ms", "build_ms", "parse_ms", "up_B", "down_B", "prompt_tokens",
                      "completion_tokens", "reasoning_tokens")}
        L["call_fit_total"] = call_fit(ok, "call_ms")
        L["call_fit_inference_proxy"] = call_fit(ok, "inference_proxy_ms")
        if c == "device":
            L["call_by_board"] = {bd: {k: desc([x[k] for x in ok if x["board"] == bd]) for k in
                                       ("call_ms", "connect_ms", "upload_ms", "inference_proxy_ms", "transfer_ms")}
                                  for bd in sorted({x["board"] for x in ok})}
            L["episode_by_board"] = {bd: {k: desc([b[k] for b in clean if b["board"] == bd])
                                          for k in ("wall_ms", "agent_ms", "user_ms", "other_ms")}
                                     for bd in sorted({b["board"] for b in clean})}
        user_calls = [u for r in rows for u in r.get("user_calls", []) if "error" not in u]
        L["user_sim_call"] = {k: desc([u.get(k) for u in user_calls]) for k in
                              ("ms", "prompt_tokens", "completion_tokens", "reasoning_tokens")}
        lat[c] = L
    # device vs laptop per call at matched tokens
    for c in all_calls:
        for x in all_calls[c]:
            x.setdefault("_ep", x.get("_ep"))
    dcalls = [x for x in all_calls["device"] if x["ok"]]
    lcalls = [x for x in all_calls["laptop"] if x["ok"]]
    comp_diff = {}
    for k in ("call_ms", "connect_ms", "upload_ms", "inference_proxy_ms", "transfer_ms"):
        dv = [x[k] for x in dcalls if x[k] is not None]
        lv = [x[k] for x in lcalls if x[k] is not None]
        if dv and lv:
            comp_diff[k] = {"device_mean": round(float(np.mean(dv)), 1), "laptop_mean": round(float(np.mean(lv)), 1),
                            "diff_mean": round(float(np.mean(dv) - np.mean(lv)), 1),
                            "device_median": round(float(np.median(dv)), 1),
                            "laptop_median": round(float(np.median(lv)), 1)}
    lat["device_vs_laptop_call"] = {
        "component_means": comp_diff,
        "matched_tokens_call_ms": matched_offset(dcalls, lcalls, "call_ms"),
        "matched_tokens_inference_proxy_ms": matched_offset(dcalls, lcalls, "inference_proxy_ms"),
        "matched_tokens_connect_ms": matched_offset(dcalls, lcalls, "connect_ms"),
        "token_means": {c: {k: round(float(np.mean([x[k] for x in cs if x[k] is not None])), 1)
                            for k in ("prompt_tokens", "completion_tokens", "reasoning_tokens")}
                        for c, cs in (("device", dcalls), ("laptop", lcalls)) if cs}}
    S["latency"] = lat

    # plot data
    write_csv("reward_by_domain.csv", plot_reward)
    write_csv("episodes.csv", ep_rows)
    write_csv("steps.csv", step_csv)
    write_csv("calls.csv", [{k: v for k, v in x.items() if not k.startswith("_")} | {"episode": x["_ep"]}
                            for x in call_csv])
    tb = []
    for c in data:
        for dom in ("retail", "airline", "all"):
            e = lat[c]["episode"] if dom == "all" else lat[c]["episode_by_domain"][dom]
            if e["wall_ms"]:
                tb.append({"config": c, "domain": dom, "n": e["wall_ms"]["n"],
                           **{k.replace("_ms", "_s_mean"): round(e[k]["mean"] / 1000, 2) for k in
                              ("wall_ms", "agent_ms", "tool_ms", "user_ms", "other_ms")}})
    write_csv("time_budget_episode.csv", tb)
    cc = []
    for c in data:
        L = lat[c]["call"]
        if L["call_ms"]:
            cc.append({"config": c, "n": L["call_ms"]["n"],
                       "connect_ms": L["connect_ms"]["mean"] if L["connect_ms"] else None,
                       "upload_ms": L["upload_ms"]["mean"] if L["upload_ms"] else None,
                       "inference_proxy_ms": L["inference_proxy_ms"]["mean"] if L["inference_proxy_ms"] else None,
                       "transfer_ms": L["transfer_ms"]["mean"] if L["transfer_ms"] else None,
                       "call_ms": L["call_ms"]["mean"]})
    write_csv("call_components.csv", cc)

    if not args.no_rescore:
        S["rescore"] = {c: rescore(rows, c) for c, rows in data.items()}

    (RES / "summary.json").write_text(json.dumps(S, indent=2, default=float))
    print(json.dumps({"completeness": {c: {k: v for k, v in comp[c].items() if k in ("retained", "n_missing")}
                                       for c in comp},
                      "task_success": {c: {d: {k: ts[c][d][k] for k in ("reward_mean", "pass^1", "pass^3")}
                                           for d in ts[c]} for c in ts},
                      "paired": paired, "rescore": S.get("rescore", {}) and
                      {c: {k: v for k, v in S["rescore"][c].items() if k != "disagreements"} for c in S["rescore"]}},
                     indent=1, default=float))


if __name__ == "__main__":
    main()
