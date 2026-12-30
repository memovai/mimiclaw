from io import StringIO
import sys

from discover import discover

header = "seq,task,reading,label\n"
samples = [(x, y) for i in (0, 16, 32, 48, 64, 80, 96, 112, 113, 114, 115, 116)
           for x, y in ((i, 0), (255-i, 1))]
rows = [header, "1,rare,10,1\n"]
for i, (x, y) in enumerate(samples):
    rows.append(f"{i},stable,{x},{y}\n")
    rows.append(f"{i},changed,{x},{y if i < 20 else 1-y}\n")
    if i < 20:
        rows.append(f"{i},early,{x},{y}\n")
result = discover(StringIO("".join(rows)), sys.argv[1])
assert [t["assessment"] for t in result] == ["review", "drift", "needs_more_evidence", "collecting"]
assert result[0]["later_correct"] == [2, 2] and result[1]["later_correct"] == [0, 0]
assert result[0]["proposal"]["params"] == "8000"
for bad in ("1,a,256,1", "1,a,1,2", "1,a,2,1\n1,a,2,1", "3,a,3,0\n2,a,2,1"):
    try:
        discover(StringIO(header+bad), sys.argv[1])
    except ValueError:
        continue
    raise AssertionError("accepted invalid history")
print("Heuge chronological discovery, drift and duplicate rejection: PASS")
