"""Host-side ground-truth step for the three.js tasks (not a task module).

Each three.js task's verifier/test.sh runs `node gen_ground_truth.mjs` (the
task's own script) before pytest; this reproduces that step for the harness,
which runs pytest directly. three.js is installed once per pinned version
under ~/.cache/sb-three/<version>."""
import json, os, pathlib, shutil, subprocess

SB = pathlib.Path(os.environ.get("SKILLSBENCH_DIR", "../skillsbench")).resolve()
CACHE = pathlib.Path.home() / ".cache" / "sb-three"


def three_modules(version):
    d = CACHE / version
    nm = d / "node_modules" / "three"
    if not nm.exists():
        d.mkdir(parents=True, exist_ok=True)
        (d / "package.json").write_text(json.dumps({"name": "sb-three", "private": True, "type": "module"}))
        subprocess.run(["npm", "install", "--silent", f"three@{version}"], cwd=d, check=True)
    return d / "node_modules"


def ground_truth(task, workspace, version):
    workspace = pathlib.Path(workspace)
    if not (workspace / "data" / "object.js").exists():
        return
    src = (SB / "tasks" / task / "verifier" / "gen_ground_truth.mjs").read_text()
    src = src.replace("/root/", f"{workspace}/").replace("'/root'", f"'{workspace}'").replace('"/root"', f'"{workspace}"')
    gen = workspace / "_gen_ground_truth.mjs"
    gen.write_text(src)
    link = workspace / "node_modules"
    pkg = workspace / "package.json"
    created_pkg = not pkg.exists()
    try:
        if not link.exists():
            link.symlink_to(three_modules(version), target_is_directory=True)
        if created_pkg:
            pkg.write_text(json.dumps({"type": "module"}))
        subprocess.run(["node", str(gen)], cwd=workspace, check=True, capture_output=True, text=True, timeout=300)
    finally:
        gen.unlink(missing_ok=True)
        if link.is_symlink():
            link.unlink()
        if created_pkg:
            pkg.unlink(missing_ok=True)
