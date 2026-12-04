"""dialogue-parser: 22 KB bracketed dialogue script -> dialogue.json + dialogue.dot.
Inputs copied as they are. The prompt also asks for a Python `solution.py` with
parse_script(); there is no Python on the device and the verifier never imports
it, so the device's parser is the Lua library and only the two output files are
graded (as they are in the original task)."""
TASK = "dialogue-parser"
SPEC = dict(roots=["/app/"], out_dirs=[""],
            note="22 KB script.txt; parse into a node/edge graph, write dialogue.json + dialogue.dot; verifier checks structure and content")
LIBS = ["dialogue-graph"]
