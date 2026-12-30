"""Replay chronological confirmed labels on a private host engine, never a board."""
import argparse
import csv
import json
import re

from harness import Harness, ROOT


def discover(source, host=ROOT / "build/heuge/host"):
    rows = csv.reader(source, strict=True)
    if next(rows, None) != ["seq", "task", "reading", "label"]:
        raise ValueError("expected seq,task,reading,label")
    tasks = {}
    with Harness(host=host) as engine:
        for row in rows:
            if len(row) != 4:
                raise ValueError(f"wrong column count at line {rows.line_num}")
            seq, task, reading, label = row
            if not (re.fullmatch("[0-9]{1,18}", seq)
                    and re.fullmatch("[a-z][a-z0-9_-]{0,15}", task)
                    and re.fullmatch("[0-9]{1,3}", reading) and int(reading) <= 255
                    and label in ("0", "1")):
                raise ValueError(f"invalid observation at line {rows.line_num}")
            if task not in tasks and len(tasks) == 4:
                raise ValueError("split the history into groups of at most four tasks")
            info = tasks.setdefault(task, dict(task=task, last=-1, events=0))
            if int(seq) <= info["last"]:
                raise ValueError(f"duplicate or out-of-order event at line {rows.line_num}")
            info.update(last=int(seq), events=info["events"]+1)
            x = f"{int(reading):02x}"
            if "proposal" in info:
                # Never retune against later history. Expose any drift after discovery.
                p = info["proposal"]
                result = engine.request(dict(op="run", model=p["model"], input=p["params"]+x))
                y = int(label)
                info["later_classes"][y] += 1
                info["later_correct"][y] += int(result["value"] == y)
                continue
            result = engine.request(dict(op="observe", task=task, sample=x+"0"+label))
            if "error" in result:
                raise RuntimeError(result["error"])
            if result["state"] == "pending":
                # Release the simulated review slot for other tasks. No device IO.
                reply = engine.request(dict(op="reject", params=result["params"]))
                if reply.get("pending") is not None or "error" in reply:
                    raise RuntimeError("could not reset host review slot")
                info.update(proposal=result, found_at=int(seq), later_classes=[0, 0],
                            later_correct=[0, 0])
                info.pop("progress", None)
            else:
                info["progress"] = result

    for info in tasks.values():
        if "proposal" not in info:
            info["assessment"] = "collecting"
        elif min(info["later_classes"]) < 2:
            info["assessment"] = "needs_more_evidence"
        elif all(4*c >= 3*n for c, n in zip(info["later_correct"], info["later_classes"])):
            info["assessment"] = "review"
        else:
            info["assessment"] = "drift"
    return sorted(tasks.values(), key=lambda t: (t["assessment"] != "review", -t["events"], t["task"]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("history", help="CSV with seq,task,reading,label in chronological order")
    args = parser.parse_args()
    try:
        with open(args.history, newline="", encoding="utf-8-sig") as source:
            print(json.dumps(discover(source), indent=2))
    except (csv.Error, ValueError, OSError, RuntimeError) as error:
        parser.error(str(error))
