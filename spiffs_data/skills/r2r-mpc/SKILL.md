# R2R MPC

Tension control for an n-section roll-to-roll web line: linearize the
tension-velocity dynamics at the reference operating point (Jacobian, Euler
discretization), solve the finite-horizon LQR by backward Riccati recursion,
and run it as receding-horizon MPC around the reference trajectory, with
leaky integral action.

## Library
- `local P = skill.load("r2r-mpc")`
- `P.linearize(params, x)` — `A_d = I + dt*df/dx`, `B_d = dt*df/du` at state
  `x = {T1..Tn, v1..vn}`; `params` as `sim:get_params()` returns it
  (`EA, J, R, fb, L, dt, num_sections`). Returns `A_d, B_d, A_c, B_c`
  (row-major arrays of rows: 2n x 2n and 2n x n).
- `P.finite_horizon_lqr(A, B, Q, R, N)` — `Q`, `R` diagonal vectors or
  matrices; returns `K_0` (n x 2n), all gains, `P_0`.
- `P.weights(x_ref, n, {qT=100, qv=0.1, r=0.033, normalize=false})` — `Q_diag,
  R_diag` (with `normalize`, `qT/T_ref^2` and `qv/v_ref^2`).
- `P.predict(params, x, u)` — one Euler step of the nonlinear model.
- `P.run_mpc(sim, opts)` — resets `sim` and runs `duration` s (default 5) of
  `u = u_ref - K_0 (x - x_ref) + u_I`. opts: `N` (10), `qT, qv, r` or
  `Q, R`, `gamma` (0.95) and `c_I` (0 = off) for
  `u_I = gamma*u_I - c_I*dt*(T - T_ref)`, `i_max`, `relinearize`,
  `log_path` (stream the control log JSON there instead of keeping it in
  memory; `log_sig` rounds the streamed values to that many significant
  digits). Returns `log` (`{phase, data | nil, trace = {time, T}}`) and
  `design = {A, B, K, Q, R, N}` at the first reference point. Log entries:
  `{time, tensions, velocities, control_inputs, references}`.
- `P.metrics(log, ref_fn, {section=, band=})` — `ref_fn(time)` returns the
  n reference tensions; returns `{steady_state_error (mean |T - T_ref| over
  the last 20%), settling_time (section `section` within `band`, default 5%
  of its reference change), max_tension, min_tension}`.
- `P.step_section(T_ref_initial, T_ref_final)` — the section that steps most.

## Example
```lua
local P = skill.load("r2r-mpc")
local sim = skill.load("r2r-sim").R2RSimulator("/spiffs/system_config.json")
local cfg = json.decode(storage.read("/spiffs/system_config.json"))
local log, d = P.run_mpc(sim, { log_path = "/spiffs/control_log.json", duration = 5.0,
  N = 10, gamma = 0.99, c_I = 0.3 })
storage.write("/spiffs/controller_params.json", json.encode({ horizon_N = d.N,
  Q_diag = d.Q, R_diag = d.R, K_lqr = d.K, A_matrix = d.A, B_matrix = d.B }))
local function ref(t) return t < cfg.step_time and cfg.T_ref_initial or cfg.T_ref_final end
local m = P.metrics(log, ref, { section = P.step_section(cfg.T_ref_initial, cfg.T_ref_final) })
storage.write("/spiffs/metrics.json", json.encode(m))
return m
```

## Origin
packaged
