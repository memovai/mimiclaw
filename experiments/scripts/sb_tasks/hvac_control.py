"""hvac-control: identify a first-order room model, IMC-tune a PI loop, hold 22 C.

Environment adaptation (applies to EVERY arm): the task's environment is a
Python simulator (hvac_simulator.py) that the agent must run; the device has
no Python. The simulator is therefore ported line by line to Lua as
spiffs_data/skills/hvac-sim/scripts/lib.lua (same class and methods: reset,
step, run_open_loop, getters; same hidden-parameter derivation via sha256;
same clipping, safety interlock, Euler step and output rounding) and staged
with the inputs for every arm, because it is part of the environment, not a
skill. It has no SKILL.md, so it is not listed as a skill; PROMPT_NOTE tells
every arm where it is. With the noise set to zero the port reproduces the
Python simulator's trace exactly (checked on the host, 400 steps including an
interlock trip); numpy.random.normal is replaced by a Box-Muller draw (both
simulators are unseeded). The verifier does not re-simulate: it checks the
logs' structure, the estimates against verification_params.json (K +-15%,
tau +-20%, R^2 > 0.8), gain ranges, and recomputes the step metrics from
control_log.json.

Inputs as the Dockerfile copies them: room_config.json and hvac_simulator.py
(for reading; environment/verification_params.json is NOT copied into the
container, so it is not staged either). Outputs are five JSON files at the
root; the verifier builds their paths with os.path.join, so OUTPUTS names them."""
import pathlib

TASK = "hvac-control"
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="Python room simulator ported to Lua (environment); step test, K/tau fit, IMC PI, 5 json logs; verifier checks estimates and recomputes step metrics")
LIBS = ["hvac-imc"]
OUTPUTS = ["calibration_log.json", "estimated_params.json", "tuned_gains.json", "control_log.json", "metrics.json"]
SIM = pathlib.Path(__file__).resolve().parents[3] / "spiffs_data" / "skills" / "hvac-sim" / "scripts" / "lib.lua"
PROMPT_NOTE = ("The task's simulator hvac_simulator.py cannot run here, so it is provided as a faithful Lua port "
               "with the same class and methods: `local sim = skill.load(\"hvac-sim\").HVACSimulator(\"/spiffs/room_config.json\")`, "
               "then `sim:reset()` (initial noisy reading), `sim:step(power)` -> {time, temperature, heater_power, "
               "safety_triggered}, `sim:run_open_loop(power, seconds)`, `sim:get_setpoint()`, `sim:get_ambient_temp()`, "
               "`sim:get_safety_limits()`, `sim:get_dt()`. Its source is /spiffs/skills/hvac-sim/scripts/lib.lua; "
               "the Python original is /spiffs/hvac_simulator.py. Run the simulation inside a Lua script. ")


def env_files(task_dir):
    env = task_dir / "environment"
    return [("room_config.json", (env / "room_config.json").read_bytes()),
            ("hvac_simulator.py", (env / "hvac_simulator.py").read_bytes()),
            ("skills/hvac-sim/scripts/lib.lua", SIM.read_bytes())]
