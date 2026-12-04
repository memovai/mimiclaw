-- hvac-imc: identify a first-order thermal process from a step test and
-- control it with an IMC-tuned PI loop behind a safety interlock. Works with
-- any simulator object exposing step(u) -> {time, temperature, heater_power}
-- and reset() -> reading (e.g. skill.load("hvac-sim").HVACSimulator()).
-- Pure Lua; the caller does the file IO.
local M = {}

local function clamp(x, lo, hi) if x < lo then return lo elseif x > hi then return hi end; return x end

-- Open-loop step test. Logs the reading at t=0 (power 0), then holds `power`
-- for `duration` s; the input is cut if a reading reaches `max_temp`.
-- Returns the calibration_log table {phase, heater_power_test, data}.
function M.step_test(sim, power, duration, opts)
  opts = opts or {}
  local max_temp = opts.max_temp or math.huge
  local y0 = sim:reset()
  local data = { { time = 0.0, temperature = y0, heater_power = 0.0 } }
  local u = power
  local steps = math.floor(duration / sim:get_dt() + 0.5)
  for _ = 1, steps do
    local r = sim:step(u)
    data[#data + 1] = { time = r.time, temperature = r.temperature, heater_power = r.heater_power }
    if r.temperature >= max_temp then u = 0.0 end
  end
  return { phase = "calibration", heater_power_test = power, data = data }
end

-- Least-squares fit of y(t) = y0 + K*u*(1 - exp(-(t - t0)/tau)) to the rows of
-- a step test that carry the test power (t0 = time the step began, y0 = the
-- first reading unless opts.y0). Gauss-Newton with step halving, started from
-- the final-value / 63.2% estimates. Returns {K, tau, r_squared, fitting_error}.
function M.fit_first_order(log, opts)
  opts = opts or {}
  local data, u = log.data, log.heater_power_test
  local y0 = opts.y0 or data[1].temperature
  local t0 = data[1].time
  local ts, ys = {}, {}
  for _, d in ipairs(data) do
    if math.abs(d.heater_power - u) < 1e-9 then ts[#ts + 1] = d.time - t0; ys[#ys + 1] = d.temperature end
  end
  local n = #ts
  assert(n >= 3, "fit_first_order: too few samples at the test power")
  -- initial guesses: tail mean as the final value, 63.2% crossing as tau
  local tail = math.max(1, n // 10)
  local yend = 0
  for i = n - tail + 1, n do yend = yend + ys[i] end
  yend = yend / tail
  local K = (yend - y0) / u
  local y63 = y0 + 0.632 * (yend - y0)
  local tau = ts[n] / 3
  for i = 1, n do if (ys[i] - y63) * (yend - y0) >= 0 then tau = math.max(ts[i], 1e-3); break end end
  local function sse(k, ta)
    local s = 0
    for i = 1, n do local r = ys[i] - (y0 + k * u * (1 - math.exp(-ts[i] / ta))); s = s + r * r end
    return s
  end
  local cur = sse(K, tau)
  for _ = 1, 100 do
    -- normal equations for the 2-parameter Jacobian
    local a11, a12, a22, g1, g2 = 0, 0, 0, 0, 0
    for i = 1, n do
      local e = math.exp(-ts[i] / tau)
      local r = ys[i] - (y0 + K * u * (1 - e))
      local jk = u * (1 - e)
      local jt = -K * u * e * ts[i] / (tau * tau)
      a11 = a11 + jk * jk; a12 = a12 + jk * jt; a22 = a22 + jt * jt
      g1 = g1 + jk * r; g2 = g2 + jt * r
    end
    local det = a11 * a22 - a12 * a12
    if det == 0 then break end
    local dK = (a22 * g1 - a12 * g2) / det
    local dT = (a11 * g2 - a12 * g1) / det
    local step, improved = 1.0, false
    for _ = 1, 30 do
      local nk, nt = K + step * dK, tau + step * dT
      if nt > 0 then
        local s = sse(nk, nt)
        if s < cur then K, tau, cur, improved = nk, nt, s, true; break end
      end
      step = step / 2
    end
    if not improved or (math.abs(step * dK) < 1e-10 * math.abs(K) and math.abs(step * dT) < 1e-10 * tau) then break end
  end
  local mean = 0
  for i = 1, n do mean = mean + ys[i] end
  mean = mean / n
  local sst = 0
  for i = 1, n do sst = sst + (ys[i] - mean) ^ 2 end
  return { K = K, tau = tau, r_squared = 1 - cur / sst, fitting_error = math.sqrt(cur / n) }
end

-- IMC PI tuning for G(s) = K/(tau s + 1): lambda = lambda_factor * tau,
-- Kp = tau/(K lambda), Ki = Kp/tau, Kd = 0.
function M.imc_gains(K, tau, lambda_factor)
  local lam = (lambda_factor or 1.0) * tau
  local Kp = tau / (K * lam)
  return { Kp = Kp, Ki = Kp / tau, Kd = 0.0, lambda = lam }
end

-- Closed-loop PI control for `duration` s from sim:reset() (unless
-- opts.no_reset). Integral anti-windup by conditional integration (the
-- integral is frozen while the output is saturated in the direction of the
-- error); safety interlock cuts power when a reading reaches opts.max_temp.
-- Returns the control_log table {phase, setpoint, data}; each entry logs the
-- reading after the step, with the command applied during that step.
function M.run_pi(sim, gains, setpoint, duration, opts)
  opts = opts or {}
  local umin, umax = opts.u_min or 0.0, opts.u_max or 100.0
  local max_temp = opts.max_temp or math.huge
  local dt = sim:get_dt()
  local y = opts.no_reset and opts.y_start or sim:reset()
  local integral = 0.0
  local data = {}
  local steps = math.floor(duration / dt + 0.5)
  for _ = 1, steps do
    local e = setpoint - y
    local trial = integral + e * dt
    local u = gains.Kp * e + gains.Ki * trial
    local sat = clamp(u, umin, umax)
    if sat == u or (u > umax and e < 0) or (u < umin and e > 0) then integral = trial end
    u = clamp(gains.Kp * e + gains.Ki * integral, umin, umax)
    if y >= max_temp then u = umin end
    local r = sim:step(u)
    y = r.temperature
    data[#data + 1] = { time = r.time, temperature = r.temperature, setpoint = setpoint,
                        heater_power = r.heater_power, error = setpoint - r.temperature }
  end
  return { phase = "control", setpoint = setpoint, data = data }
end

-- Step-response metrics of a control log against its setpoint.
-- overshoot = (max - sp)/(sp - T_initial) (fraction, 0 if never above sp);
-- rise_time = time from 10% to 90% of the step; settling_time = time from
-- the first sample until the reading stays within opts.band (default 0.5 C)
-- of the setpoint; steady_state_error = |mean of the last 20% - sp|.
function M.metrics(log, opts)
  opts = opts or {}
  local band = opts.band or 0.5
  local d, sp = log.data, log.setpoint
  local n = #d
  local T0, t0 = d[1].temperature, d[1].time
  local mx = -math.huge
  for i = 1, n do if d[i].temperature > mx then mx = d[i].temperature end end
  local overshoot = 0.0
  if mx > sp and sp ~= T0 then overshoot = (mx - sp) / (sp - T0) end
  local t10, t90
  for i = 1, n do
    local frac = (d[i].temperature - T0) / (sp - T0)
    if not t10 and frac >= 0.1 then t10 = d[i].time end
    if not t90 and frac >= 0.9 then t90 = d[i].time; break end
  end
  local rise = (t10 and t90) and (t90 - t10) or (d[n].time - t0)
  local settle = 0.0
  for i = n, 1, -1 do
    if math.abs(d[i].temperature - sp) > band then
      settle = (i < n) and (d[i + 1].time - t0) or (d[n].time - t0); break
    end
  end
  local k = math.max(1, math.floor(n * 0.2))
  local s = 0
  for i = n - k + 1, n do s = s + d[i].temperature end
  return { rise_time = rise, overshoot = overshoot, settling_time = settle,
           steady_state_error = math.abs(s / k - sp), max_temp = mx }
end

return M
