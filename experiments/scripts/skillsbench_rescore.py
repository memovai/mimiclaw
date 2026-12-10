#!/usr/bin/env python3
"""Re-run the local verifier on the outputs stored in skillsbench.jsonl.

Used when the verifier harness itself was wrong (the exam task's reference
metrics path was not remapped, so its oracle-gap test could never pass).
Rewrites reward/passed/total/verifier_tail in place and prints the changes.

Usage: skillsbench_rescore.py task=<name> [tag=prefix]
"""
import json
import pathlib
import shutil
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import skillsbench_run as sbr  # noqa: E402

DATA = pathlib.Path(__file__).resolve().parent.parent / "data" / "skillsbench.jsonl"


def main():
    task, tag = None, None
    for a in sys.argv[1:]:
        k, _, v = a.partition("=")
        if k == "task":
            task = v
        elif k == "tag":
            tag = v
    rows = [json.loads(l) for l in DATA.open() if l.strip()]
    changed = 0
    for r in rows:
        if r["task"] != task or (tag and not str(r.get("tag", "")).startswith(tag)):
            continue
        if "outputs" not in r and not r.get("outputs_dir"):
            continue                                  # older runner stored no outputs: nothing to rescore
        outs = r.get("outputs") or {}
        keep = DATA.parent / r["outputs_dir"] if r.get("outputs_dir") else None
        truncated = [k for k, v in outs.items() if (r.get("pulled") or {}).get(k, 0) > len(v.encode()) + 2]
        if not (keep and keep.exists()) and truncated:
            if not r.get("rescore_invalid"):
                r["rescore_invalid"] = f"stored outputs truncated: {truncated}"
                changed += 1
                print(f"{r.get('tag')} {r['arm']} {r.get('model')}: cannot rescore, truncated {truncated}")
            continue
        ws = pathlib.Path(tempfile.mkdtemp(prefix="rescore_"))
        for rel, data in sbr.env_files(task):     # verifiers may re-read inputs
            p = ws / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        if keep and keep.exists():
            shutil.copytree(keep, ws, dirs_exist_ok=True)
        else:
            for rel, content in outs.items():
                p = ws / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content if isinstance(content, str) else json.dumps(content))
        reward, passed, total, log = sbr.verify(task, ws)
        before = (r.get("reward"), r.get("passed"), r.get("total"))
        if before != (reward, passed, total):
            changed += 1
            print(f"{r.get('tag')} {r['arm']} {r.get('model')}: {before} -> {(reward, passed, total)}")
            r.update(reward=reward, passed=passed, total=total, verifier_tail=log[-3000:], rescored=True)
        shutil.rmtree(ws, ignore_errors=True)
    if changed:
        with DATA.open("w") as f:
            for r in rows:
                f.write(json.dumps(r, ensure_ascii=False) + "\n")
    print(f"{changed} record(s) rescored")


if __name__ == "__main__":
    main()
