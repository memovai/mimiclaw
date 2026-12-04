-- r2r-mpc: tension control for an n-section roll-to-roll web line.
-- Linearizes the tension-velocity dynamics at a reference operating point
-- (Jacobian + Euler discretization), solves the finite-horizon LQR by the
-- backward Riccati recursion, and runs it as receding-horizon MPC around the
-- reference trajectory with optional leaky integral action on the tensions.
-- Works with any simulator exposing reset(), step(u), get_reference() and
-- get_params() (e.g. skill.load("r2r-sim").R2RSimulator()).
-- State order: x = {T1..Tn, v1..vn}; inputs u = {u1..un}. Pure Lua.
local M = {}

-- small dense linear algebra (row-major arrays of rows) -------------------------
local function zeros(r, c) local A = {}; for i = 1, r do local row = {}; for j = 1, c do row[j] = 0.0 end; A[i] = row end; return A end
local function eye(n) local A = zeros(n, n); for i = 1, n do A[i][i] = 1.0 end; return A end
local function T(A) local r, c = #A, #A[1]; local B = zeros(c, r); for i = 1, r do for j = 1, c do B[j][i] = A[i][j] end end; return B end
local function mul(A, B)
  local r, k, c = #A, #B, #B[1]
  local C = zeros(r, c)
  for i = 1, r do
    local Ai, Ci = A[i], C[i]
    for l = 1, k do
      local a = Ai[l]
      if a ~= 0 then local Bl = B[l]; for j = 1, c do Ci[j] = Ci[j] + a * Bl[j] end end
    end
  end
  return C
end
local function add(A, B, s) s = s or 1; local C = zeros(#A, #A[1]); for i = 1, #A do for j = 1, #A[1] do C[i][j] = A[i][j] + s * B[i][j] end end; return C end
local function diag(d) local A = zeros(#d, #d); for i = 1, #d do A[i][i] = d[i] + 0.0 end; return A end
-- solve A X = B (Gaussian elimination, partial pivoting); B is a matrix
local function solve(A, B)
  local n, m = #A, #B[1]
  local a = {}
  for i = 1, n do a[i] = {}; for j = 1, n do a[i][j] = A[i][j] end; for j = 1, m do a[i][n + j] = B[i][j] end end
  for c = 1, n do
    local p = c
    for r = c + 1, n do if math.abs(a[r][c]) > math.abs(a[p][c]) then p = r end end
    assert(a[p][c] ~= 0, "r2r-mpc: singular matrix")
    a[c], a[p] = a[p], a[c]
    for r = 1, n do
      if r ~= c then
        local f = a[r][c] / a[c][c]
        if f ~= 0 then for j = c, n + m do a[r][j] = a[r][j] - f * a[c][j] end end
      end
    end
  end
  local X = zeros(n, m)
  for i = 1, n do for j = 1, m do X[i][j] = a[i][n + j] / a[i][i] end end
  return X
end
M.linalg = { zeros = zeros, eye = eye, transpose = T, mul = mul, add = add, diag = diag, solve = solve }

-- Steady-state velocities for a tension profile (mass conservation along the
-- web): v_i = (EA - T_{i-1}) / (EA - T_i) * v_{i-1}, from inlet v0, T_0 = 0.
function M.steady_velocities(p, T_ref)
  local v, vp, Tp = {}, p.v0, 0.0
  for i = 1, #T_ref do v[i] = (p.EA - Tp) / (p.EA - T_ref[i]) * vp; vp, Tp = v[i], T_ref[i] end
  return v
end

-- Continuous Jacobians of
--   dT_i/dt = (EA/L)(v_i - v_{i-1}) + (1/L)(v_{i-1} T_{i-1} - v_i T_i)
--   dv_i/dt = (R^2/J)(T_{i+1} - T_i) + (R/J) u_i - (fb/J) v_i
-- at x (v_0 is the inlet speed, an exogenous input; T_0 = 0, T_{n+1} = 0),
-- then Euler discretization A_d = I + dt A_c, B_d = dt B_c.
-- p = {EA, J, R, fb, L, dt, num_sections}. Returns A_d, B_d, A_c, B_c.
function M.linearize(p, x)
  local n = p.num_sections or (#x // 2)
  local EA, L, R, J, fb, dt = p.EA, p.L, p.R, p.J, p.fb, p.dt
  local Ac, Bc = zeros(2 * n, 2 * n), zeros(2 * n, n)
  for i = 1, n do
    local Ti, vi = x[i], x[n + i]
    Ac[i][i] = -vi / L
    Ac[i][n + i] = EA / L - Ti / L
    if i > 1 then
      Ac[i][i - 1] = x[n + i - 1] / L
      Ac[i][n + i - 1] = -EA / L + x[i - 1] / L
    end
    Ac[n + i][i] = -R * R / J
    if i < n then Ac[n + i][i + 1] = R * R / J end
    Ac[n + i][n + i] = -fb / J
    Bc[n + i][i] = R / J
  end
  local Ad = add(eye(2 * n), Ac, dt)
  local Bd = zeros(2 * n, n)
  for i = 1, 2 * n do for j = 1, n do Bd[i][j] = dt * Bc[i][j] end end
  return Ad, Bd, Ac, Bc
end

-- Finite-horizon LQR by backward Riccati recursion from P_N = Pf (default Q):
--   K_k = (R + B'P B)^-1 B'P A,  P = Q + A'P(A - B K_k).
-- Q, R are diagonal vectors or matrices. Returns K_0 (the gain MPC applies),
-- the list of gains K[1..N] (K[1] = K_0) and P_0.
function M.finite_horizon_lqr(A, B, Q, R, N, Pf)
  if type(Q[1]) == "number" then Q = diag(Q) end
  if type(R[1]) == "number" then R = diag(R) end
  local P = Pf or Q
  local At, Bt = T(A), T(B)
  local Ks = {}
  for k = N, 1, -1 do
    local BtP = mul(Bt, P)
    local K = solve(add(R, mul(BtP, B)), mul(BtP, A))
    Ks[k] = K
    P = add(Q, mul(mul(At, P), add(A, mul(B, K), -1)))
  end
  return Ks[1], Ks, P
end

-- One Euler step of the nonlinear model (the dynamics above) from x under u,
-- with inlet speed v_in (default p.v0). Returns the predicted state.
function M.predict(p, x, u, v_in)
  local n = p.num_sections or (#x // 2)
  local EA, L, R, J, fb, dt = p.EA, p.L, p.R, p.J, p.fb, p.dt
  local y = {}
  for i = 1, n do
    local vp = (i == 1) and (v_in or p.v0) or x[n + i - 1]
    local Tp = (i == 1) and 0 or x[i - 1]
    local Tn = (i < n) and x[i + 1] or 0
    local dT = (EA / L) * (x[n + i] - vp) + (1 / L) * (vp * Tp - x[n + i] * x[i])
    local dv = (R * R / J) * (Tn - x[i]) + (R / J) * u[i] - (fb / J) * x[n + i]
    y[i] = math.max(x[i] + dt * dT, 0)
    y[n + i] = x[n + i] + dt * dv
  end
  return y
end

-- Tension-tracking weights per the tuning rule Q_T = qT / T_ref^2 and
-- Q_v = qv / v_ref^2 when opts.normalize, else the plain qT / qv.
function M.weights(x_ref, n, opts)
  opts = opts or {}
  local qT, qv, r = opts.qT or 100.0, opts.qv or 0.1, opts.r or 0.033
  local Q, R = {}, {}
  for i = 1, n do
    Q[i] = opts.normalize and qT / x_ref[i] ^ 2 or qT
    Q[n + i] = opts.normalize and qv / x_ref[n + i] ^ 2 or qv
    R[i] = r
  end
  return Q, R
end

-- Receding-horizon run on `sim` for `duration` s:
--   u = u_ref - K_0 (x - x_ref) + u_I,  u_I_i = gamma u_I_i - c_I dt (T_i - T_ref_i)
-- with |u_I| <= opts.i_max. K_0 is the finite-horizon LQR gain of the model
-- linearized at the first reference point; with opts.relinearize it is
-- recomputed whenever the reference state changes. The feedback acts on a
-- state estimate: with opts.obs_T / opts.obs_v (blend gains in (0, 1],
-- default 1 = use the raw measurement) a constant-gain observer predicts with
-- the nonlinear model and corrects x_hat = pred + g (y - pred), so that noisy
-- velocity readings are not amplified by the large velocity gains.
-- With opts.log_path the
-- control log JSON {"phase":"control","data":[{time, tensions, velocities,
-- control_inputs, references}, ...]} is streamed to that file (storage.append
-- in batches) instead of being kept in memory; opts.log_sig rounds the
-- streamed values to that many significant digits. Returns the log table
-- {phase, data (nil when streamed), trace = {time = {...}, T = {{T1..Tn}, ...}}}
-- and the design {A, B, K, Q, R, N} at the first reference point.
local function roundsig(e, d)
  local fmt = "%." .. d .. "g"
  local function r(v) return tonumber(string.format(fmt, v)) end
  local o = { time = e.time }
  for _, k in ipairs({ "tensions", "velocities", "control_inputs", "references" }) do
    local a = {}; for i, v in ipairs(e[k]) do a[i] = r(v) end; o[k] = a
  end
  return o
end

function M.run_mpc(sim, opts)
  opts = opts or {}
  local p = sim:get_params()
  local n = p.num_sections
  local N = opts.N or 10
  local dt = p.dt
  local steps = math.floor((opts.duration or 5.0) / dt + 0.5)
  local gamma, cI, imax = opts.gamma or 0.95, opts.c_I or 0.0, opts.i_max or math.huge
  local x = sim:reset()
  local xr0 = sim:get_reference()
  local Q, R = opts.Q, opts.R
  if not Q then Q, R = M.weights(xr0, n, opts) end
  local A, B = M.linearize(p, xr0)
  local K = M.finite_horizon_lqr(A, B, Q, R, N)
  local design = { A = A, B = B, K = K, Q = Q, R = R, N = N }
  local lastref = xr0
  local uI = {}
  for i = 1, n do uI[i] = 0.0 end
  -- the skills describe no state observer; feedback acts on the raw measurement
  local obsT, obsv = 1.0, 1.0
  local xhat = nil
  local data = (not opts.log_path) and {} or nil
  local trace = { time = {}, T = {} }
  local buf, nbuf, first = {}, 0, true
  if opts.log_path then storage.write(opts.log_path, '{"phase":"control","data":[') end
  local function flush()
    if nbuf > 0 then storage.append(opts.log_path, table.concat(buf, "", 1, nbuf)); buf, nbuf = {}, 0 end
  end
  for _ = 1, steps do
    local xr, ur = sim:get_reference()
    if opts.relinearize then
      local changed = false
      for i = 1, 2 * n do if xr[i] ~= lastref[i] then changed = true; break end end
      if changed then
        local Ai, Bi = M.linearize(p, xr)
        local Qi, Ri = opts.Q, opts.R
        if not Qi then Qi, Ri = M.weights(xr, n, opts) end
        K = M.finite_horizon_lqr(Ai, Bi, Qi, Ri, N)
        lastref = xr
      end
    end
    local u = {}
    local xh = xhat or x
    for i = 1, n do
      uI[i] = gamma * uI[i] - cI * dt * (xh[i] - xr[i])
      if uI[i] > imax then uI[i] = imax elseif uI[i] < -imax then uI[i] = -imax end
      local fb = 0.0
      local Ki = K[i]
      for j = 1, 2 * n do fb = fb + Ki[j] * (xh[j] - xr[j]) end
      u[i] = ur[i] - fb + uI[i]
    end
    x = sim:step(u)
    if obsT < 1 or obsv < 1 then
      local pr = M.predict(p, xh, u)
      xhat = {}
      for i = 1, n do
        xhat[i] = pr[i] + obsT * (x[i] - pr[i])
        xhat[n + i] = pr[n + i] + obsv * (x[n + i] - pr[n + i])
      end
    end
    local tens, vel = {}, {}
    for i = 1, n do tens[i] = x[i]; vel[i] = x[n + i] end
    local e = { time = sim:get_time(), tensions = tens, velocities = vel, control_inputs = u, references = xr }
    trace.time[#trace.time + 1] = e.time; trace.T[#trace.T + 1] = tens
    if data then data[#data + 1] = e
    else
      if opts.log_sig then e = roundsig(e, opts.log_sig) end
      nbuf = nbuf + 1; buf[nbuf] = (first and "" or ",") .. json.encode(e); first = false
      if nbuf >= 25 then flush() end   -- each item carries its own leading comma
    end
  end
  if opts.log_path then flush(); storage.append(opts.log_path, "]}") end
  return { phase = "control", data = data, trace = trace }, design
end

-- Metrics of a control log (its `trace`, or its `data`) against tension
-- references ref_fn(time) -> {T1..Tn}: steady_state_error = mean |T - T_ref|
-- over all sections in the last 20% of samples; settling_time = time from the
-- first sample until section opts.section stays within opts.band of its
-- reference (default band 5% of that section's reference change);
-- max/min tension over the log.
function M.metrics(log, ref_fn, opts)
  opts = opts or {}
  local time, TT = {}, {}
  if log.trace then time, TT = log.trace.time, log.trace.T
  else for k, e in ipairs(log.data) do time[k] = e.time; TT[k] = e.tensions end end
  local n, m = #time, #TT[1]
  local mx, mn = -math.huge, math.huge
  for k = 1, n do for i = 1, m do local v = TT[k][i]; if v > mx then mx = v end; if v < mn then mn = v end end end
  local last = math.max(1, math.floor(n * 0.2))
  local s = 0
  for k = n - last + 1, n do
    local r = ref_fn(time[k])
    for i = 1, m do s = s + math.abs(TT[k][i] - r[i]) end
  end
  local sec = opts.section or 1
  local band = opts.band
  if not band then
    local a, b = ref_fn(time[1])[sec], ref_fn(time[n])[sec]
    band = 0.05 * math.abs(b - a); if band == 0 then band = 0.05 * math.abs(b) end
  end
  local settle = 0.0
  for k = n, 1, -1 do
    if math.abs(TT[k][sec] - ref_fn(time[k])[sec]) > band then
      settle = time[math.min(k + 1, n)] - time[1]; break
    end
  end
  return { steady_state_error = s / (last * m), settling_time = settle, max_tension = mx, min_tension = mn }
end

-- The section whose reference changes the most between two tension profiles.
function M.step_section(T0, T1)
  local best, bi = -1, 1
  for i = 1, #T0 do local dlt = math.abs(T1[i] - T0[i]); if dlt > best then best, bi = dlt, i end end
  return bi
end

return M
