-- A stand-in for the lamp's program API (docs/lua-api.md) for testing
-- programs with the host's Lua 5.4, quickly and deterministically.
--
-- It runs the program in a sandbox like the lamp's, on a simulated clock, and
-- keeps each zone's target colour and the master level.
--
-- Every callback gets an estimated time on the lamp, from a cost model
-- calibrated on the hardware (docs/lua-programs.md#cost-on-the-lamp,
-- lua/test/test_model.lua): VM instructions, bytes allocated, calls into C
-- library functions, and measured costs for each API call. The lamp's limit
-- is 10 ms per callback, and the collector can add a step of about 5 ms to any
-- callback that allocates, so tests hold a program's own work to 4 ms.
--
-- Not modelled: single-precision floats, fade interpolation, memory limits,
-- the extra cost of float arithmetic in C (`%` on floats, math.floor).
--
--   local Lamp = dofile("lua/test/lamp.lua")
--   local lamp = Lamp.new{source = "build/lua/home.lua"}
--   lamp:start(); lamp:push{override = true}; lamp:run(10)

local Lamp = {}
Lamp.__index = Lamp

local ROOT = os.getenv("H12D0_ROOT") or "."
-- Limits on the estimate, in microseconds.
Lamp.CALL_LIMIT = tonumber(os.getenv("LAMP_CALL_LIMIT")) or 4000   -- per callback
Lamp.START_LIMIT = 120000                                          -- top level + start (the lamp allows 200 ms)

-- The cost model, in microseconds (measured on the lamp, December 20, 2026).
Lamp.US = {
  instruction = 0.32,     -- an 8,000-iteration loop (16,000 instructions) took 5 ms
  byte = 0.12,            -- per byte allocated on the host (64-bit); a 3-entry table ≈ 12 us
  c_call = 8,             -- a call into a C library function (string.sub, tonumber, math.*)
  -- API calls. fade/set: per call plus per zone (a 1-zone fade 75 us, all 60 in one call 1 ms).
  fade = 58, fade_zone = 17,
  level = 20, every = 50, after = 50, cancel = 50, get = 30, on = 10, print = 50,
  ["time.utc"] = 10, ["time.valid"] = 10, ["time.uptime"] = 10, location = 10,
  ["device.state"] = 600,
  ["sun.position"] = 1400, ["sun.crossing"] = 3000, ["sun.noon"] = 5000,
  program = 0, at = 50, animate = 50, stop_animation = 10, setmetatable = 10, ["string.find"] = 10,
  -- Prelude functions measured slower than their instructions suggest, from
  -- float arithmetic in C (`%`, math.floor): extra per call.
  ["color.hsv"] = 100,
}
local MAX_TIMERS, MAX_FIELDS, STR_MAX = 32, 16, 64
local PROFILE = os.getenv("LAMP_PROFILE")   -- set to print the busiest lines of an over-limit call

local function read(path)
  local f = assert(io.open(path, "r"))
  local s = f:read("a")
  f:close()
  return s
end

-- Zones from the firmware's generated table, as the lamp builds them.
local function load_zones()
  local zones = {all = {}, front = {}, outer = {}, back = {}}
  local chains = {[0] = "front", "outer", "back"}
  local src = read(ROOT .. "/firmware/core/zones_table.h")
  for chain, index, angle, radius, x, y in
      src:gmatch("{(%d), (%d+), ([%d.-]+)f, ([%d.-]+)f, ([%d.-]+)f, ([%d.-]+)f}") do
    local z = {id = #zones.all + 1, chain = chains[tonumber(chain)], index = tonumber(index),
               angle = tonumber(angle), radius = tonumber(radius), x = tonumber(x), y = tonumber(y)}
    zones.all[#zones.all + 1] = z
    table.insert(zones[z.chain], z)
  end
  assert(#zones.all == 60, "expected 60 zones in zones_table.h")
  zones.count = #zones.all
  return zones
end

-- A rough sun for the stubs: elevation follows a sinusoid over the UTC day,
-- rising through -0.833 degrees near 06:00 and peaking at 60 degrees at noon.
local DAY = 86400000
local function sun_elevation(ms)
  local f = (ms % DAY) / DAY
  return 60 * math.sin(2 * math.pi * (f - 0.25))
end
local function sun_crossing(ms, elevation, rising)
  local day0 = ms - ms % DAY
  local a = math.asin(math.max(-1, math.min(1, elevation / 60)))
  local f = rising and (0.25 + a / (2 * math.pi)) or (0.75 - a / (2 * math.pi))
  return day0 + math.floor(f * DAY)
end

local function copy(t)
  local o = {}
  for k, v in pairs(t) do o[k] = v end
  return o
end

function Lamp.new(opts)
  local self = setmetatable({}, Lamp)
  self.source = opts.source
  self.now = opts.utc or 1766232000000          -- 2025-12-20 12:00 UTC
  self.uptime = 0
  self.location = opts.location or {42.36, -71.06}
  self.state = {phase = "ready", wifi = "connected", provisioned = true, provisioning = false,
                wifi_configured = true, time_valid = true, preview = false}
  self.handlers, self.timers, self.next_timer = {}, {}, 1
  self.count, self.paused, self.native_us, self.native_kb, self.c_calls = 0, false, 0, 0, 0
  self.targets, self.level = {}, {value = 0, seconds = 0}
  self.log, self.stats = {}, {}
  self.calls = {fade = 0, level = 0}
  self.zones = load_zones()
  for i = 1, 60 do self.targets[i] = {color = {0, 0, 0, 0, 0}, seconds = 0} end
  self:build_env()
  return self
end

-- ---- the sandbox ----

function Lamp:build_env()
  local lamp = self
  local env = {}
  for _, k in ipairs{"pairs", "ipairs", "select", "type", "tostring", "tonumber", "error", "assert",
                     "pcall", "xpcall", "getmetatable", "rawget", "rawset", "rawequal", "rawlen", "next"} do
    env[k] = _G[k]
  end
  env.setmetatable = function(t, mt)
    assert(not (mt and rawget(mt, "__gc")), "__gc is not allowed")
    return setmetatable(t, mt)
  end
  env.string = copy(string)
  env.string.match, env.string.gmatch, env.string.gsub, env.string.dump = nil, nil, nil, nil
  env.string.find = function(s, p, init) return string.find(s, p, init, true) end
  env.table, env.math, env.utf8, env.coroutine = copy(table), copy(math), copy(utf8), copy(coroutine)
  -- Hooks are per thread: measure inside coroutines too, as the lamp's budget does.
  env.coroutine.resume = function(co, ...)
    local hook, mask, count = debug.gethook()
    if hook then debug.sethook(co, hook, mask, count) end
    return coroutine.resume(co, ...)
  end
  env._G = env

  env.print = function(...)
    local parts = {}
    for i = 1, select("#", ...) do parts[#parts + 1] = tostring((select(i, ...))) end
    lamp.log[#lamp.log + 1] = table.concat(parts, "\t")
  end

  env.program = function(spec)
    assert(not lamp.spec, "program{} may only be called once")
    lamp.spec = {params = lamp:check_fields(spec.params or {}, "param"),
                 inputs = lamp:check_fields(spec.inputs or {}, "input"), name = spec.name}
    env.params, env.inputs = {}, {}
    for k, f in pairs(lamp.spec.params) do env.params[k] = f.default end
    for k, f in pairs(lamp.spec.inputs) do env.inputs[k] = f.default end
  end

  env.on = function(event, fn)
    assert(({start = 1, input = 1, param = 1, time = 1, state = 1})[event], "unknown event " .. tostring(event))
    lamp.handlers[event] = fn
  end
  local function add_timer(kind, seconds, fn, min)
    assert(type(seconds) == "number" and type(fn) == "function", "bad timer arguments")
    local n = 0
    for _ in pairs(lamp.timers) do n = n + 1 end
    assert(n < MAX_TIMERS, "too many timers")
    local ms = math.max(math.floor(seconds * 1000 + 0.5), min)
    local id = lamp.next_timer
    lamp.next_timer = id + 1
    lamp.timers[id] = {kind = kind, interval = ms, due = lamp.uptime + ms, fn = fn, id = id}
    return id
  end
  env.every = function(s, fn) return add_timer("every", s, fn, 20) end
  env.after = function(s, fn) return add_timer("after", s, fn, 0) end
  env.cancel = function(id) lamp.timers[id] = nil end
  env.at = function() error("at() is not modelled") end

  local function check_color(c)
    assert(type(c) == "table", "colour must be a table")
    for i = 1, 5 do
      local v = c[i]
      assert(type(v) == "number" and v == v and v >= 0 and v < math.huge, "bad colour channel " .. tostring(v))
    end
    return {c[1], c[2], c[3], c[4], c[5]}
  end
  local function each_zone(target, fn)
    if type(target) == "number" then
      assert(target >= 1 and target <= 60 and math.type(target) == "integer", "bad zone " .. target)
      fn(target)
    elseif type(target) == "table" and target.id then
      fn(target.id)
    elseif type(target) == "table" then
      for _, t in ipairs(target) do each_zone(t, fn) end
    else
      error("bad target")
    end
  end
  env.fade = function(target, c, seconds)
    c = check_color(c)
    lamp.calls.fade = lamp.calls.fade + 1
    each_zone(target, function(id)
      lamp.targets[id] = {color = c, seconds = seconds or 0}
      lamp.native_us = lamp.native_us + Lamp.US.fade_zone
    end)
  end
  env.set = function(target, c) env.fade(target, c, 0) end
  env.get = function(zone)
    local id = type(zone) == "table" and zone.id or zone
    return copy(lamp.targets[id].color)
  end
  env.level = function(x, seconds)
    assert(type(x) == "number" and x == x, "bad level")
    lamp.calls.level = lamp.calls.level + 1
    lamp.level = {value = x, seconds = seconds or 0}
  end
  env.animate = function() error("animate() is not modelled") end
  env.stop_animation = function() end

  env.zones = self.zones
  env.device = {state = function() return copy(lamp.state) end}
  env.time = {
    utc = function() return lamp.state.time_valid and lamp.now or nil end,
    valid = function() return lamp.state.time_valid end,
    uptime = function() return lamp.uptime end,
  }
  env.location = function()
    if lamp.location then return lamp.location[1], lamp.location[2] end
  end
  env.sun = {
    position = function(_, _, ms) return sun_elevation(ms), 180 end,
    crossing = function(_, _, ms, elevation, rising) return sun_crossing(ms, elevation, rising) end,
    noon = function(_, _, ms) return ms - ms % DAY + DAY // 2 end,
  }
  -- The API is native on the lamp: the stand-ins' own work isn't counted
  -- (instructions or allocation); each call is charged its measured cost.
  local function native(fn, name)
    local cost = assert(Lamp.US[name], "no cost for " .. name)
    return function(...)
      local was = lamp.paused
      lamp.paused = true
      lamp.native_us = lamp.native_us + cost
      local kb = collectgarbage("count")
      local r = table.pack(pcall(fn, ...))
      lamp.native_kb = lamp.native_kb + (collectgarbage("count") - kb)
      lamp.paused = was
      if not r[1] then error(r[2], 2) end
      return table.unpack(r, 2, r.n)
    end
  end
  for _, k in ipairs{"print", "program", "on", "every", "after", "cancel", "at", "fade", "set", "get",
                     "level", "animate", "stop_animation", "location", "setmetatable"} do
    env[k] = native(env[k], k == "set" and "fade" or k)
  end
  env.string.find = native(env.string.find, "string.find")
  for _, t in ipairs{"device", "time", "sun"} do
    for k, v in pairs(env[t]) do env[t][k] = native(v, t .. "." .. k) end
  end
  self.env = env
  local prelude = read(ROOT .. "/firmware/programs/prelude.lua")
  assert(load(prelude, "=prelude", "t", env))()
  local hsv = env.color.hsv
  env.color.hsv = function(...)
    lamp.native_us = lamp.native_us + Lamp.US["color.hsv"]
    return hsv(...)
  end
end

function Lamp:check_fields(specs, what)
  local out, n = {}, 0
  for name, spec in pairs(specs) do
    n = n + 1
    assert(n <= MAX_FIELDS, "at most " .. MAX_FIELDS .. " " .. what .. "s")
    if type(spec) == "string" then spec = {spec} end
    local f = {type = spec[1], min = spec.min, max = spec.max, values = spec.values}
    if f.type == "number" or f.type == "integer" then
      f.default = spec.default or f.min or 0
    elseif f.type == "bool" then
      f.default = spec.default or false
    elseif f.type == "string" then
      f.maxlen = math.min(spec.maxlen or STR_MAX, STR_MAX)
      f.default = spec.default or ""
      assert(#f.default <= f.maxlen, what .. " " .. name .. ": default longer than maxlen")
    elseif f.type == "enum" then
      assert(type(f.values) == "table" and #f.values > 0, what .. " " .. name .. ": enum needs values")
      f.default = spec.default or f.values[1]
    else
      error(what .. " " .. name .. ": unknown type " .. tostring(f.type))
    end
    assert(self:valid(f, f.default), what .. " " .. name .. ": default out of range")
    out[name] = f
  end
  return out
end

function Lamp:valid(f, v)
  if f.type == "number" or f.type == "integer" then
    if type(v) ~= "number" or (f.type == "integer" and math.type(v) ~= "integer") then return false end
    return (not f.min or v >= f.min) and (not f.max or v <= f.max)
  elseif f.type == "bool" then
    return type(v) == "boolean"
  elseif f.type == "string" then
    return type(v) == "string" and #v <= f.maxlen
  else
    for _, x in ipairs(f.values) do if x == v then return true end end
    return false
  end
end

-- ---- running ----

-- The estimated lamp time of fn(...), in microseconds, and its parts.
function Lamp:measure(fn, ...)
  self.count, self.paused, self.native_us, self.native_kb, self.c_calls = 0, false, 0, 0, 0
  local lines = PROFILE and {}
  local getinfo = debug.getinfo
  local gccount = collectgarbage
  debug.sethook(function(event)
    if self.paused then return end
    local kb = gccount("count")          -- the hook's own allocation isn't the program's
    if event == "count" then
      self.count = self.count + 1
      if lines then
        local info = getinfo(2, "Sl")
        local k = info.short_src .. ":" .. (info.currentline or 0)
        lines[k] = (lines[k] or 0) + 1
      end
    elseif getinfo(2, "S").what == "C" then
      self.c_calls = self.c_calls + 1
    end
    self.native_kb = self.native_kb + (gccount("count") - kb)
  end, "c", 1)
  collectgarbage("stop")
  local kb = collectgarbage("count")
  local ok, err = pcall(fn, ...)
  debug.sethook()
  local bytes = math.max(0, (collectgarbage("count") - kb - self.native_kb) * 1024)
  collectgarbage("restart")
  local US = Lamp.US
  local parts = {instructions = self.count, bytes = math.floor(bytes), c_calls = self.c_calls,
                 native_us = self.native_us, lines = lines}
  parts.us = self.count * US.instruction + bytes * US.byte + self.c_calls * US.c_call + self.native_us
  return ok, err, parts
end

-- Calls fn(...) as the lamp would, failing if its estimate is over limit_us.
function Lamp:call(label, limit_us, fn, ...)
  local ok, err, m = self:measure(fn, ...)
  local s = self.stats[label] or {calls = 0, max = 0}
  s.calls = s.calls + 1
  if m.us > s.max then s.max, s.worst = m.us, m end
  self.stats[label] = s
  if not ok then error(label .. ": " .. tostring(err), 0) end
  if m.us > limit_us then
    if m.lines then
      local top = {}
      for k, v in pairs(m.lines) do top[#top + 1] = {k, v} end
      table.sort(top, function(a, b) return a[2] > b[2] end)
      for i = 1, math.min(15, #top) do io.stderr:write(string.format("%7d  %s\n", top[i][2], top[i][1])) end
    end
    error(string.format("%s: about %.1f ms on the lamp, over the %.1f ms limit (%s)",
                        label, m.us / 1000, limit_us / 1000, Lamp.describe(m)), 0)
  end
end

function Lamp.describe(m)
  return string.format("%d instructions, %d bytes, %d C calls, %.1f ms of API",
                       m.instructions, m.bytes, m.c_calls, m.native_us / 1000)
end

function Lamp:start()
  local chunk = assert(load(read(self.source), "=program", "t", self.env))
  self:call("top level", Lamp.START_LIMIT, chunk)
  assert(self.spec, "the program didn't call program{}")
  -- After the top level, a new global is almost always a missing `local`.
  setmetatable(self.env, {__newindex = function(_, k)
    error("assignment to undeclared global " .. tostring(k), 2)
  end})
  if self.handlers.start then self:call("start", Lamp.START_LIMIT, self.handlers.start) end
  return self
end

function Lamp:event(name, ...)
  if self.handlers[name] then self:call(name, Lamp.CALL_LIMIT, self.handlers[name], ...) end
end

-- Push mailbox values, validated like the lamp does, then deliver the events.
function Lamp:push(values)
  for name, v in pairs(values) do
    local f = self.spec.inputs[name]
    assert(f, "undeclared input " .. name)
    assert(self:valid(f, v), "input " .. name .. ": invalid value " .. tostring(v))
  end
  for name, v in pairs(values) do
    self.env.inputs[name] = v
    self:event("input", name, v)
  end
end

function Lamp:set_param(name, v)
  local f = assert(self.spec.params[name], "undeclared param " .. name)
  assert(self:valid(f, v), "param " .. name .. ": invalid value")
  self.env.params[name] = v
  self:event("param", name, v)
end

function Lamp:set_state(changes)
  for k, v in pairs(changes) do self.state[k] = v end
  self:event("state", copy(self.state))
end

function Lamp:timer_count()
  local n = 0
  for _ in pairs(self.timers) do n = n + 1 end
  return n
end

-- Advance the clock, running timers in order.
function Lamp:run(seconds)
  local stop = self.uptime + math.floor(seconds * 1000)
  while true do
    local next
    for _, t in pairs(self.timers) do
      if not next or t.due < next.due or (t.due == next.due and t.id < next.id) then next = t end
    end
    if not next or next.due > stop then break end
    self.now = self.now + (next.due - self.uptime)
    self.uptime = next.due
    if next.kind == "every" then
      next.due = next.due + next.interval
    else
      self.timers[next.id] = nil
    end
    self:call("timer", Lamp.CALL_LIMIT, next.fn, self.now)
  end
  self.now = self.now + (stop - self.uptime)
  self.uptime = stop
end

function Lamp:report()
  local names = {}
  for k in pairs(self.stats) do names[#names + 1] = k end
  table.sort(names)
  local out = {}
  for _, k in ipairs(names) do
    local st = self.stats[k]
    out[#out + 1] = string.format("%s: %d calls, worst about %.1f ms (%s)", k, st.calls, st.max / 1000,
                                  st.worst and Lamp.describe(st.worst) or "")
  end
  return table.concat(out, "\n")
end

return Lamp
