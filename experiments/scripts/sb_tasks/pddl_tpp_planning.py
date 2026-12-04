"""pddl-tpp-planning: plan travelling-purchase (TPP, IPC-5 propositional)
PDDL problems listed in problem.json and write one plan file per problem.

Inputs as the Dockerfile copies them: /app/problem.json and the whole /app/tpp
directory (domain + task01..task30, 216 KB; problem.json lists only task01 and
task02). The Docker image's planner stack (unified_planning + pyperplan) is
Python and cannot run on the device; there is nothing to port, because the
planner is what the agent is asked to provide.

Adaptations: problem.json uses paths relative to the container's working
directory /app, and the verifier resolves them (and the plan outputs) against
its own working directory, so the verifier runs with the workspace as its cwd
(verifier_cwd) and PROMPT_NOTE states that relative paths are relative to
/app/ = /spiffs/. The verifier parses the text plans itself and validates
them with unified_planning's SequentialPlanValidator (any valid plan is
accepted); the host needs unified_planning==1.3.0 and up-pyperplan==1.1.0."""
import json

TASK = "pddl-tpp-planning"
SPEC = dict(roots=["/app/"], out_dirs=[""],
            note="PDDL domain + 2 listed TPP problems (216 KB tpp dir staged); ground + GBFS/h_FF in Lua; plans validated with unified_planning")
LIBS = ["pddl-planner"]
PROMPT_NOTE = ("Relative paths in /app/problem.json are relative to the working directory /app/, "
               "i.e. to /spiffs/ here: \"tpp/domain.pddl\" is /spiffs/tpp/domain.pddl and a plan_output "
               "\"task01.txt\" is /spiffs/task01.txt. ")


def env_files(task_dir):
    env = task_dir / "environment"
    files = [("problem.json", (env / "problem.json").read_bytes())]
    for p in sorted((env / "tpp").glob("*.pddl")):
        files.append((f"tpp/{p.name}", p.read_bytes()))
    return files


def _outputs():
    from pathlib import Path
    import os
    sb = Path(os.environ.get("SKILLSBENCH_DIR", "../skillsbench")).resolve()
    return [t["plan_output"] for t in json.loads((sb / "tasks" / TASK / "environment" / "problem.json").read_text())]


OUTPUTS = _outputs()


def verifier_cwd(workspace):
    return workspace
