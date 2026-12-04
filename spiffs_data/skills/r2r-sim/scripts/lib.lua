-- r2r-sim: a line-by-line Lua port of the task environment's r2r_simulator.py
-- (R2R Web Handling Simulator). The device cannot run Python, so this port IS
-- the simulator on the device; it is part of the task environment, not a
-- skill. Same class, same methods, same return values.
--
-- Simulates a 6-section Roll-to-Roll system with tension-velocity dynamics.
--
-- Dynamics:
--     dT_i/dt = (EA/L)*(v_i - v_{i-1}) + (1/L)*(v_{i-1}*T_{i-1} - v_i*T_i)
--     dv_i/dt = (R^2/J)*(T_{i+1} - T_i) + (R/J)*u_i - (fb/J)*v_i
--
-- Where:
--     T_i: Web tension in section i (N)
--     v_i: Web velocity at roller i (m/s)
--     EA: Web material stiffness (N)
--     J: Roller inertia (kg*m^2)
--     R: Roller radius (m)
--     fb: Friction coefficient (N*m*s/rad)
--     L: Web section length (m)
--     u_i: Motor torque input (N*m)
--
-- Usage (Python -> Lua). Vectors are Lua arrays: state = {T1..T6, v1..v6}.
--   sim = R2RSimulator()               local sim = skill.load("r2r-sim").R2RSimulator()  -- or (config_path)
--   x = sim.reset()                    local x = sim:reset()        -- noisy 12-vector
--   x = sim.step(u)                    x = sim:step(u)              -- u: 6 torques
--   x = sim.get_state()                sim:get_state()
--   x_ref, u_ref = sim.get_reference() local x_ref, u_ref = sim:get_reference()  -- or (t_idx), 0-based as in Python
--   sim.get_params(), sim.get_time()   sim:get_params(), sim:get_time()
-- Config path default: /spiffs/system_config.json (the task's /root/system_config.json).
-- numpy.random.randn is replaced by Box-Muller draws from math.random (the
-- Python simulator is unseeded, so no run is reproducible either way).
local M = {}

local function randn()             -- np.random.randn
  local u1 = math.random(); if u1 < 1e-300 then u1 = 1e-300 end
  local u2 = math.random()
  return math.sqrt(-2.0 * math.log(u1)) * math.cos(2.0 * math.pi * u2)
end

local Sim = {}
Sim.__index = Sim

-- 6-section Roll-to-Roll web handling simulator.
function M.R2RSimulator(config_path)
  local self = setmetatable({}, Sim)
  self.config_path = config_path or "/spiffs/system_config.json"
  self:_load_config()
  self:_setup_references()
  self:_reset_state()
  return self
end

local function f(x) return x + 0.0 end
local function farr(a) local o = {}; for i = 1, #a do o[i] = a[i] + 0.0 end; return o end
local function copy(a) local o = {}; for i = 1, #a do o[i] = a[i] end; return o end

function Sim:_load_config()
  local txt = storage.read(self.config_path)
  assert(txt, "r2r-sim: cannot read " .. self.config_path)
  local config = json.decode(txt)
  -- System parameters (all provided in config)
  self.EA = f(config["EA"])         -- Web stiffness (N)
  self.J = f(config["J"])           -- Roller inertia (kg*m^2)
  self.R = f(config["R"])           -- Roller radius (m)
  self.fb = f(config["fb"])         -- Friction coefficient (N*m*s/rad)
  self.L = f(config["L"])           -- Section length (m)
  self.v0 = f(config["v0"])         -- Inlet velocity (m/s)
  -- Simulation parameters
  self.dt = f(config["dt"])
  self.num_sec = config["num_sections"]
  self.noise_std = f(config["noise_std"])
  self.max_safe_tension = f(config["max_safe_tension"])
  self.min_safe_tension = f(config["min_safe_tension"])
  self.T_ref_initial = farr(config["T_ref_initial"])
  self.T_ref_final = farr(config["T_ref_final"])
  self.step_time = f(config["step_time"])
end

-- Compute steady-state velocities for given tension profile.
function Sim:_compute_velocities(T_ref)
  local v_ref = {}
  local v_p, T_p = self.v0, 0.0
  for i = 1, self.num_sec do
    v_ref[i] = (self.EA - T_p) / (self.EA - T_ref[i]) * v_p
    v_p, T_p = v_ref[i], T_ref[i]
  end
  return v_ref
end

-- Compute steady-state control inputs for given state (12-vector).
function Sim:_compute_u_ref(x_ref)
  local n = self.num_sec
  local u_ref = {}
  for i = 1, n do
    local T_next = (i < n) and x_ref[i + 1] or 0
    u_ref[i] = self.fb / self.R * x_ref[n + i] - self.R * (T_next - x_ref[i])
  end
  return u_ref
end

-- Setup time-varying reference trajectories (500 columns, 5 s at dt=0.01).
function Sim:_setup_references()
  local t_H = 500
  local step_idx = math.floor(self.step_time / self.dt)   -- int() truncation, positive values
  local v_ref_1 = self:_compute_velocities(self.T_ref_initial)
  local v_ref_2 = self:_compute_velocities(self.T_ref_final)
  local x1, x2 = {}, {}
  for i = 1, 6 do x1[i] = self.T_ref_initial[i]; x1[6 + i] = v_ref_1[i]; x2[i] = self.T_ref_final[i]; x2[6 + i] = v_ref_2[i] end
  local u1, u2 = self:_compute_u_ref(x1), self:_compute_u_ref(x2)
  self.x_ref, self.u_ref = {}, {}     -- column k (0-based) at index k+1
  for k = 0, t_H - 1 do
    if k < step_idx then self.x_ref[k + 1], self.u_ref[k + 1] = x1, u1
    else self.x_ref[k + 1], self.u_ref[k + 1] = x2, u2 end
  end
  self.t_H = t_H
end

function Sim:_reset_state()
  local x0 = self.x_ref[1]
  self.T, self.v = {}, {}
  for i = 1, 6 do self.T[i] = x0[i]; self.v[i] = x0[6 + i] end
  self.time = 0.0
  self.t_idx = 0
end

-- Reset simulator and return initial state measurement.
function Sim:reset()
  self:_reset_state()
  return self:_get_measurement()
end

-- State measurement with noise: {T1..T6, v1..v6}.
function Sim:_get_measurement()
  local out = {}
  for i = 1, 6 do out[i] = self.T[i] end
  for i = 1, 6 do out[6 + i] = self.v[i] end
  for i = 1, 12 do out[i] = out[i] + randn() * self.noise_std end
  return out
end

-- Advance simulation by one timestep. u: 6 motor torques (N*m).
-- Returns the state measurement {T1..T6, v1..v6}.
function Sim:step(u)
  local n = self.num_sec
  local v0 = self.x_ref[self.t_idx + 1][7]
  local EA, L, R, J, fb, dt = self.EA, self.L, self.R, self.J, self.fb, self.dt
  local T, v = self.T, self.v
  local dT, dv = {}, {}
  for i = 1, n do
    local v_prev = (i == 1) and v0 or v[i - 1]
    local T_prev = (i == 1) and 0 or T[i - 1]
    -- Tension dynamics
    dT[i] = (EA / L) * (v[i] - v_prev) + (1 / L) * (v_prev * T_prev - v[i] * T[i])
    -- Velocity dynamics
    local T_next = (i < n) and T[i + 1] or 0
    dv[i] = (R ^ 2 / J) * (T_next - T[i]) + (R / J) * u[i] - (fb / J) * v[i]
  end
  -- Euler integration
  local nT, nv = {}, {}
  for i = 1, n do
    nT[i] = math.max(T[i] + dt * dT[i], 0)   -- No negative tension
    nv[i] = v[i] + dt * dv[i]
  end
  self.T, self.v = nT, nv
  self.time = self.time + dt
  self.t_idx = math.min(self.t_idx + 1, self.t_H - 1)
  return self:_get_measurement()
end

-- Get current state measurement.
function Sim:get_state() return self:_get_measurement() end

-- Reference state and control at time index t_idx (0-based; default current).
function Sim:get_reference(t_idx)
  if t_idx == nil then t_idx = self.t_idx end
  t_idx = math.min(t_idx, self.t_H - 1)
  return copy(self.x_ref[t_idx + 1]), copy(self.u_ref[t_idx + 1])
end

function Sim:get_params()
  return { EA = self.EA, J = self.J, R = self.R, fb = self.fb, L = self.L, v0 = self.v0, dt = self.dt,
           num_sections = self.num_sec, max_safe_tension = self.max_safe_tension,
           min_safe_tension = self.min_safe_tension }
end

function Sim:get_time() return self.time end

return M
