"""Compile a directory of versioned Lua sources into a firmware allowlist."""
import json
from pathlib import Path
import re
import sys


def pack(root):
    entries = []
    for path in sorted(root.glob("*/manifest.json")):
        name = path.parent.name
        if name == "active":
            raise ValueError("active is reserved for the approved rule")
        spec = json.loads(path.read_text())
        for field in (name, spec["encoding"], spec["output"]):
            if not re.fullmatch(r"[a-z][a-z0-9_-]{0,31}", field):
                raise ValueError(f"invalid identifier in {path}")
        for key, limit in (("version", 65535), ("input_bytes", 1024)):
            if type(spec[key]) is not int or not 1 <= spec[key] <= limit:
                raise ValueError(f"invalid {key} in {path}")
        source = path.with_name("model.lua").read_bytes()
        if not 0 < len(source) <= 32768 or b"\0" in source:
            raise ValueError(f"invalid Lua source in {path}")
        # Hex escapes preserve newlines, weights and UTF-8 without C trigraphs.
        data = "".join(f"\\x{b:02x}" for b in source)
        entries.append('{"%s", "%s", "%s", %d, %d, "%s"},' % (
            name, spec["encoding"], spec["output"], spec["version"],
            spec["input_bytes"], data))
    if not entries or len(entries) > 16:
        raise ValueError("expected 1 to 16 models")
    return "\n".join(entries) + "\n"


if __name__ == "__main__":
    Path(sys.argv[2]).write_text(pack(Path(sys.argv[1])))
