"""r2r-mpc-control: linearize a 6-section roll-to-roll web line, design a
finite-horizon LQR / MPC, track a 20 N -> 44 N tension step for 5 s.

Environment adaptation (applies to EVERY arm): the task's environment is a
Python simulator (r2r_simulator.py) that the controller must run against
("Controller must work with the original simulator"); the device has no
Python. The simulator is therefore ported line by line to Lua as
spiffs_data/skills/r2r-sim/scripts/lib.lua (same class and methods: reset,
step, get_state, get_reference, get_params, get_time; same reference
trajectories, Euler step, tension clamp at 0, and 500-column reference
horizon) and staged with the inputs for every arm, because it is part of the
environment, not a skill. It has no SKILL.md, so it is not listed as a skill;
PROMPT_NOTE tells every arm where it is. With the noise set to zero the port
reproduces the Python simulator bit for bit (checked on the host: 600 steps
under a perturbed input, max abs difference 0); numpy.random.randn is
replaced by Box-Muller draws (both simulators are unseeded). The verifier does
not re-simulate: it checks A/B against its own Jacobian at the initial
reference, the log's shape, and recomputes the tracking metrics from
control_log.json against system_config.json.

Inputs as the Dockerfile copies them: system_config.json and r2r_simulator.py
(for reading). Outputs are three JSON files at the root; the verifier builds
their paths with os.path.join, so OUTPUTS names them. The verifier also reads
/root/system_config.json, which is staged as an input and pulled back."""
import pathlib

TASK = "r2r-mpc-control"
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="Python web-line simulator ported to Lua (environment); Jacobian A/B, finite-horizon LQR MPC, 5 s log; verifier checks A/B and recomputes tracking metrics")
LIBS = ["r2r-mpc"]
OUTPUTS = ["controller_params.json", "control_log.json", "metrics.json"]
SIM = pathlib.Path(__file__).resolve().parents[3] / "spiffs_data" / "skills" / "r2r-sim" / "scripts" / "lib.lua"
PROMPT_NOTE = ("The task's simulator r2r_simulator.py cannot run here, so it is provided as a faithful Lua port "
               "with the same class and methods: `local sim = skill.load(\"r2r-sim\").R2RSimulator(\"/spiffs/system_config.json\")`, "
               "then `sim:reset()` and `sim:step(u)` return the noisy state {T1..T6, v1..v6} as a Lua array, "
               "`local x_ref, u_ref = sim:get_reference()` (optionally a 0-based time index), `sim:get_params()`, "
               "`sim:get_time()`. Its source is /spiffs/skills/r2r-sim/scripts/lib.lua; the Python original is "
               "/spiffs/r2r_simulator.py. Run the simulation inside a Lua script. ")


def env_files(task_dir):
    env = task_dir / "environment"
    return [("system_config.json", (env / "system_config.json").read_bytes()),
            ("r2r_simulator.py", (env / "r2r_simulator.py").read_bytes()),
            ("skills/r2r-sim/scripts/lib.lua", SIM.read_bytes())]
