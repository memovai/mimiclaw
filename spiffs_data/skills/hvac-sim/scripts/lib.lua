-- hvac-sim: a line-by-line Lua port of the task environment's
-- hvac_simulator.py (HVAC Room Thermal Simulator). The device cannot run
-- Python, so this port IS the simulator on the device; it is part of the task
-- environment, not a skill. Same class, same methods, same return values.
--
-- Simulates a first-order thermal system for a server room with:
-- - Unknown process gain (K) and time constant (tau) - must be identified!
-- - Heater input (0-100% power)
-- - Gaussian measurement noise
-- - Safety limits
--
-- The thermal dynamics follow:
--     dT/dt = (1/tau) * (K * u + T_ambient - T)
--
-- Usage (Python -> Lua):
--   sim = HVACSimulator()              local S = skill.load("hvac-sim")
--                                      local sim = S.HVACSimulator()   -- or (config_path)
--   sim.reset()                        sim:reset()          -> initial noisy temperature
--   sim.step(p)                        sim:step(p)          -> {time, temperature, heater_power, safety_triggered}
--   sim.run_open_loop(p, d)            sim:run_open_loop(p, d) -> array of step results
--   sim.get_setpoint() ...             sim:get_setpoint(), sim:get_ambient_temp(),
--                                      sim:get_safety_limits() -> {max_temp, min_temp}, sim:get_dt()
-- Config path default: /spiffs/room_config.json (the task's /root/room_config.json).
-- numpy.random.normal is replaced by a Box-Muller draw from math.random
-- (the Python simulator is unseeded, so no run is reproducible either way).
local M = {}

-- sha256 (for _derive_param, as in the Python source) -------------------------
local function sha256_hex(msg)
  local k = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 }
  local W32 = 0xffffffff
  local function rotr(x, n) return ((x >> n) | (x << (32 - n))) & W32 end
  local h = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 }
  local ml = #msg * 8
  msg = msg .. "\128" .. string.rep("\0", (55 - #msg) % 64) .. string.pack(">I8", ml)
  for chunk = 1, #msg, 64 do
    local w = {}
    for i = 0, 15 do w[i] = string.unpack(">I4", msg, chunk + i * 4) end
    for i = 16, 63 do
      local s0 = rotr(w[i - 15], 7) ~ rotr(w[i - 15], 18) ~ (w[i - 15] >> 3)
      local s1 = rotr(w[i - 2], 17) ~ rotr(w[i - 2], 19) ~ (w[i - 2] >> 10)
      w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & W32
    end
    local a, b, c, d, e, f, g, hh = h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8]
    for i = 0, 63 do
      local S1 = rotr(e, 6) ~ rotr(e, 11) ~ rotr(e, 25)
      local ch = (e & f) ~ ((~e) & g)
      local t1 = (hh + S1 + ch + k[i + 1] + w[i]) & W32
      local S0 = rotr(a, 2) ~ rotr(a, 13) ~ rotr(a, 22)
      local maj = (a & b) ~ (a & c) ~ (b & c)
      local t2 = (S0 + maj) & W32
      hh, g, f, e, d, c, b, a = g, f, e, (d + t1) & W32, c, b, a, (t1 + t2) & W32
    end
    h[1] = (h[1] + a) & W32; h[2] = (h[2] + b) & W32; h[3] = (h[3] + c) & W32; h[4] = (h[4] + d) & W32
    h[5] = (h[5] + e) & W32; h[6] = (h[6] + f) & W32; h[7] = (h[7] + g) & W32; h[8] = (h[8] + hh) & W32
  end
  local out = {}
  for i = 1, 8 do out[i] = string.format("%08x", h[i]) end
  return table.concat(out)
end
M._sha256_hex = sha256_hex

-- Internal parameters - derived from physical constants
-- DO NOT modify - calibrated from real room measurements
local function _derive_param(seed, scale, offset)
  -- Derive parameter from deterministic seed.
  local v = tonumber(sha256_hex(seed):sub(1, 8), 16)
  return offset + (v % 1000000) / 1000000.0 * scale
end
local _K_VAL = _derive_param("thermal_gain_hvac_2024", 0.0, 0.12)
local _TAU_VAL = _derive_param("time_const_hvac_2024", 0.0, 40.0)

-- helpers standing in for numpy / Python builtins
local function normal(mu, sigma)   -- np.random.normal
  local u1 = math.random(); if u1 < 1e-300 then u1 = 1e-300 end
  local u2 = math.random()
  return mu + sigma * math.sqrt(-2.0 * math.log(u1)) * math.cos(2.0 * math.pi * u2)
end
local function pyround(x, n)       -- Python round(x, n): correctly rounded decimal
  return tonumber(string.format("%." .. n .. "f", x)) + 0.0
end
local function clip(x, lo, hi) if x < lo then return lo elseif x > hi then return hi end; return x end

local Sim = {}
Sim.__index = Sim

-- First-order thermal system simulator for HVAC control.
function M.HVACSimulator(config_path)
  local self = setmetatable({}, Sim)
  self.config_path = config_path or "/spiffs/room_config.json"
  self:_load_config()
  self:_reset_state()
  return self
end

function Sim:_load_config()
  -- Load operating parameters from configuration file.
  local txt = storage.read(self.config_path)
  assert(txt, "hvac-sim: cannot read " .. self.config_path)
  local config = json.decode(txt)
  -- Hidden system parameters - agent must identify these via experiments!
  self.K = _K_VAL
  self.tau = _TAU_VAL
  -- Operating parameters (visible to agent)
  self.setpoint = config["setpoint"] + 0.0
  self.T_ambient = config["ambient_temp"] + 0.0
  self.noise_std = config["noise_std"] + 0.0
  self.dt = config["dt"] + 0.0
  -- Safety limits (visible to agent)
  self.max_safe_temp = config["max_safe_temp"] + 0.0
  self.min_safe_temp = config["min_safe_temp"] + 0.0
end

function Sim:_reset_state()
  -- Reset simulator to initial conditions.
  self.time = 0.0
  self.temperature = self.T_ambient
  self.heater_power = 0.0
  self.safety_triggered = false
end

-- Reset the simulator and return initial temperature reading (with noise).
function Sim:reset()
  self:_reset_state()
  return self:_get_measurement()
end

function Sim:_get_measurement()
  -- Get noisy temperature measurement.
  local noise = normal(0, self.noise_std)
  return self.temperature + noise
end

-- Advance simulation by one timestep. heater_power: command (0-100%).
-- Returns {time, temperature, heater_power, safety_triggered}.
function Sim:step(heater_power)
  -- Clamp heater power to valid range
  heater_power = clip(heater_power + 0.0, 0.0, 100.0)
  -- Safety interlock: cut power if temperature exceeds limit
  if self.temperature >= self.max_safe_temp then
    heater_power = 0.0
    self.safety_triggered = true
  end
  self.heater_power = heater_power
  -- First-order dynamics: dT/dt = (1/tau) * (K*u + T_ambient - T)
  local dT_dt = (1.0 / self.tau) * (self.K * heater_power + self.T_ambient - self.temperature)
  self.temperature = self.temperature + dT_dt * self.dt
  -- Advance time
  self.time = self.time + self.dt
  -- Get noisy measurement
  local measured_temp = self:_get_measurement()
  return {
    time = pyround(self.time, 2),
    temperature = pyround(measured_temp, 4),
    heater_power = pyround(heater_power, 2),
    safety_triggered = self.safety_triggered,
  }
end

-- Run open-loop simulation with constant heater power for `duration` seconds.
function Sim:run_open_loop(heater_power, duration)
  local results = {}
  local steps = math.floor(duration / self.dt)
  for _ = 1, steps do results[#results + 1] = self:step(heater_power) end
  return results
end

function Sim:get_setpoint() return self.setpoint end
function Sim:get_ambient_temp() return self.T_ambient end
function Sim:get_safety_limits() return { max_temp = self.max_safe_temp, min_temp = self.min_safe_temp } end
function Sim:get_dt() return self.dt end

return M
