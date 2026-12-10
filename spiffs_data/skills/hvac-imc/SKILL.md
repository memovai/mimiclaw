# HVAC IMC

Identify a first-order thermal process from an open-loop step test and hold
a setpoint with an IMC-tuned PI controller behind a safety interlock:
step test, least-squares fit of K and tau, IMC gains, closed-loop run,
step-response metrics.

## Library
- `local H = skill.load("hvac-imc")`
- `H.step_test(sim, power, duration, {max_temp=})` — resets `sim`, logs the
  t=0 reading at power 0, then holds `power` for `duration` s (cut to 0 if a
  reading reaches `max_temp`). Returns `{phase="calibration",
  heater_power_test, data={{time, temperature, heater_power}, ...}}`.
- `H.fit_first_order(cal_log, {y0=})` — least squares of
  `y0 + K*u*(1-exp(-t/tau))` over the samples at the test power (`y0` = first
  reading by default). Returns `{K, tau, r_squared, fitting_error}` (RMSE).
- `H.imc_gains(K, tau, lambda_factor)` — `lambda = factor*tau`,
  `Kp = tau/(K*lambda)`, `Ki = Kp/tau`, `Kd = 0`. Returns `{Kp, Ki, Kd, lambda}`.
- `H.run_pi(sim, gains, setpoint, duration, {u_min=0, u_max=100, max_temp=})`
  — resets `sim` and runs the PI loop (conditional-integration anti-windup,
  power cut at `max_temp`). Returns `{phase="control", setpoint,
  data={{time, temperature, setpoint, heater_power, error}, ...}}`.
- `H.metrics(control_log, {band=0.5})` — `{rise_time, overshoot (fraction of
  the step), settling_time, steady_state_error, max_temp}`.

`sim` is any object with `reset()`, `step(u)` and `get_dt()`, such as
`skill.load("hvac-sim").HVACSimulator()`.

## Example
```lua
local H = skill.load("hvac-imc")
local sim = skill.load("hvac-sim").HVACSimulator("/spiffs/room_config.json")
local lim = sim:get_safety_limits().max_temp
local cal = H.step_test(sim, 50.0, 150, { max_temp = lim })
local est = H.fit_first_order(cal)
local g = H.imc_gains(est.K, est.tau, 1.0)
local ctl = H.run_pi(sim, g, sim:get_setpoint(), 180, { max_temp = lim })
storage.write("/spiffs/calibration_log.json", json.encode(cal))
storage.write("/spiffs/estimated_params.json", json.encode(est))
storage.write("/spiffs/tuned_gains.json", json.encode(g))
storage.write("/spiffs/control_log.json", json.encode(ctl))
storage.write("/spiffs/metrics.json", json.encode(H.metrics(ctl)))
return est
```

## Origin
packaged
