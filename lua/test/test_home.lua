-- Tests of the home program (lua/home) against the API stand-in, with the
-- host's Lua 5.4: `make -C lua test`, or from the repository root
--   lua5.4 lua/test/test_home.lua build/lua/home.lua

local Lamp = dofile((os.getenv("H12D0_ROOT") or ".") .. "/lua/test/lamp.lua")
local SOURCE = arg[1] or "build/lua/home.lua"

local tests, failures = {}, 0
local function test(name, fn) tests[#tests + 1] = {name = name, fn = fn} end

local function near(a, b, eps) return math.abs(a - b) <= (eps or 1e-6) end
local function assert_color(got, want, what)
  for i = 1, 5 do
    if not near(got[i], want[i], 1e-3) then
      error(string.format("%s: channel %d is %.4f, expected %.4f", what, i, got[i], want[i]), 2)
    end
  end
end

-- Encoding as the web app does it (homeapp/server.py).
local function hex_color(c)
  local s = ""
  for i = 1, 5 do s = s .. string.format("%03x", math.floor(c[i] * 4095 + 0.5)) end
  return s
end
local function scene(palette, map)
  local strings = {"", "", "", ""}
  for i, c in ipairs(palette) do
    local p = (i - 1) // 4 + 1
    strings[p] = strings[p] .. hex_color(c)
  end
  return {pal1 = strings[1], pal2 = strings[2], pal3 = strings[3], pal4 = strings[4], map = map}
end
local function quantize(c)
  local q = {}
  for i = 1, 5 do q[i] = math.floor(c[i] * 4095 + 0.5) / 4095 end
  return q
end

-- 16 distinct colours, zone id i on palette (i - 1) % 16.
local PALETTE = {}
for i = 1, 16 do
  PALETTE[i] = {(i % 2) * 0.9, (i % 3) / 2, (i % 5) / 4, i / 16, (16 - i) / 16}
end
local MAP = {}
for id = 1, 60 do MAP[id] = string.format("%x", (id - 1) % 16) end
MAP = table.concat(MAP)

local function new() return Lamp.new{source = SOURCE}:start() end
local function manual(lamp, extra)
  local v = scene(PALETTE, MAP)
  v.override = true
  for k, x in pairs(extra or {}) do v[k] = x end
  lamp:push(v)
  lamp:run(0.1)
end

local EFFECTS = {"still", "breathe", "candle", "spin", "rainbow"}

test("declares a valid program", function()
  local lamp = new()
  assert(lamp.spec.name == "home")
  local n = 0
  for _ in pairs(lamp.spec.inputs) do n = n + 1 end
  assert(n <= 16, "too many inputs")
  assert(lamp.env.inputs.override == false)
end)

test("schedule is dark at night with valid time", function()
  local lamp = Lamp.new{source = SOURCE, utc = 1766214000000}   -- 07:00 UTC is before the stub's dawn? no: after
  lamp.now = 1766188800000 + 2 * 3600000                       -- 02:00 UTC: stub sun is far below
  lamp:start()
  lamp:run(30)
  for id = 1, 60 do assert_color(lamp.targets[id].color, {0, 0, 0, 0, 0}, "zone " .. id) end
end)

test("schedule renders a sunrise in batches", function()
  local lamp = Lamp.new{source = SOURCE}
  lamp.now = 1766188800000 + 5 * 3600000 + 40 * 60000          -- 05:40 UTC: stub sun near -6 degrees
  lamp:start()
  lamp:run(60)
  local lit = 0
  for id = 1, 60 do if lamp.targets[id].color[5] > 0 or lamp.targets[id].color[1] > 0 then lit = lit + 1 end end
  assert(lit > 0, "nothing lit during the sunrise")
end)

test("demo replays the real sunrise at the selected speed", function()
  local lamp = new()
  manual(lamp, {brightness = 0.5})
  lamp:push{demo_speed = 120, sunrise_demo = true}
  lamp:run(10.15)

  -- The stub sun crosses -12 degrees at this UTC time. Compare the demo
  -- targets to the real schedule after the same 20 minutes of solar time.
  local day = 86400000
  local dawn = math.floor(lamp.now / day) * day + math.floor((0.25 + math.asin(-12 / 60) / (2 * math.pi)) * day)
  local scheduled = Lamp.new{source = SOURCE, utc = dawn + 1200000}:start()
  scheduled:run(0.2)
  for id = 1, 60 do
    assert_color(lamp.targets[id].color, scheduled.targets[id].color, "demo matches schedule zone " .. id)
  end

  -- Speed changes must advance from the current solar time.
  local back = lamp.zones.back[1].id
  local before = lamp.targets[back].color[1]
  lamp:push{demo_speed = 600}
  lamp:run(0.15)
  assert(near(lamp.targets[back].color[1], before, 0.02), "speed change jumped ahead")
  lamp:run(5)
  assert(lamp.targets[1].color[5] > 0.1, "front did not brighten at faster speed")
  lamp:run(20)
  for id = 1, 60 do assert_color(lamp.targets[id].color, {0, 0, 0, 0, 0}, "after fade-out") end
  assert(lamp:timer_count() == 0)
  lamp:push{sunrise_demo = false}
  lamp:run(0.1)
  assert_color(lamp.targets[1].color, quantize(PALETTE[1]), "restored scene")
  assert(near(lamp.level.value, 0.5))
end)

test("override off follows the real schedule even with a demo requested", function()
  local lamp = Lamp.new{source = SOURCE, utc = 1766188800000 + 5 * 3600000 + 40 * 60000}:start()
  lamp:run(0.2)
  local back = lamp.zones.back[1].id
  local before = lamp.targets[back].color
  lamp:push{demo_speed = 600, sunrise_demo = true}
  lamp:run(0.2)
  assert_color(lamp.targets[back].color, before, "demo settings ignored in schedule")
  lamp:push{override = true}
  lamp:run(5)
  lamp:push{override = false}
  lamp:run(0.2)
  local scheduled = Lamp.new{source = SOURCE, utc = lamp.now}:start()
  scheduled:run(0.2)
  for id = 1, 60 do assert_color(lamp.targets[id].color, scheduled.targets[id].color, "restored schedule zone " .. id) end
end)

test("snooze keeps the sunrise dark", function()
  local lamp = Lamp.new{source = SOURCE}
  lamp.now = 1766188800000 + 5 * 3600000 + 40 * 60000          -- 05:40 UTC: stub sun near -6 degrees
  lamp:start()
  lamp:push{snooze = true}
  lamp:run(60)
  for id = 1, 60 do assert_color(lamp.targets[id].color, {0, 0, 0, 0, 0}, "zone " .. id) end
  lamp:push{snooze = false}
  lamp:run(30)
  local lit = 0
  for id = 1, 60 do if lamp.targets[id].color[1] > 0 then lit = lit + 1 end end
  assert(lit > 0, "still dark after the snooze was cleared")
end)

test("status pulse while joining Wi-Fi, then back to the schedule", function()
  local lamp = new()
  lamp:set_state{phase = "wifi_joining", wifi = "joining"}
  lamp:run(2)
  local outer = lamp.zones.outer[1].id
  assert(lamp.targets[outer].color[1] > 0, "no amber pulse on the outer ring")
  lamp:set_state{phase = "ready", wifi = "connected"}
  lamp:run(2)
  assert(lamp:timer_count() <= 2, "status timer left running: " .. lamp:timer_count())
end)

test("override shows the pushed scene on every zone", function()
  local lamp = new()
  manual(lamp, {brightness = 0.5, fade = 0.4})
  for id = 1, 60 do
    local want = quantize(PALETTE[(id - 1) % 16 + 1])
    if lamp.zones.all[id].chain == "outer" then
      for i = 1, 5 do want[i] = want[i] * 0.6 end
    end
    assert_color(lamp.targets[id].color, want, "zone " .. id)
    assert(near(lamp.targets[id].seconds, 0.4), "fade time")
  end
  assert(near(lamp.level.value, 0.5), "level " .. lamp.level.value)
end)

test("override ignores status phases", function()
  local lamp = new()
  manual(lamp)
  lamp:set_state{phase = "wifi_failed", wifi = "failed"}
  lamp:run(2)
  assert_color(lamp.targets[1].color, quantize(PALETTE[1]), "zone 1")
end)

test("power off and on", function()
  local lamp = new()
  manual(lamp, {brightness = 0.7})
  lamp:push{power = false}
  lamp:run(0.1)
  assert(lamp.level.value == 0)
  assert(lamp:timer_count() == 0, "timers left with power off")
  lamp:push{power = true}
  lamp:run(0.1)
  assert(near(lamp.level.value, 0.7))
end)

test("one push applies once", function()
  local lamp = new()
  manual(lamp)
  local before = lamp.calls.level
  lamp:push(scene({{1, 0, 0, 0, 0}}, string.rep("0", 60)))
  lamp:push{brightness = 0.3, fade = 0.2}
  lamp:run(0.1)
  assert(lamp.calls.level - before == 1, "applied " .. (lamp.calls.level - before) .. " times")
end)

for _, effect in ipairs(EFFECTS) do
  for _, speed in ipairs{0, 0.5, 1} do
    test(string.format("effect %s at speed %.1f", effect, speed), function()
      local lamp = new()
      manual(lamp, {effect = effect, speed = speed})
      lamp:run(90)
      assert(lamp:timer_count() <= 6, "timers: " .. lamp:timer_count())   -- spin, rainbow: one per ring
      -- Slider drags: brightness changes every 100 ms.
      for i = 1, 30 do
        lamp:push{brightness = i / 30, fade = 0.25}
        lamp:run(0.1)
      end
      assert(lamp:timer_count() <= 6, "timers after drags: " .. lamp:timer_count())
    end)
  end
end

test("spin moves the pattern around the outer ring", function()
  local lamp = new()
  manual(lamp, {effect = "spin", speed = 1})
  local outer = lamp.zones.outer
  local before = lamp.targets[outer[1].id].color
  lamp:run(1)
  local after = lamp.targets[outer[1].id].color
  local moved = false
  for i = 1, 5 do if not near(before[i], after[i], 1e-3) then moved = true end end
  assert(moved, "outer ring didn't move")
end)

test("rainbow lights every zone", function()
  local lamp = new()
  manual(lamp, {effect = "rainbow"})
  lamp:run(5)
  for id = 1, 60 do
    local c = lamp.targets[id].color
    assert(c[1] + c[2] + c[3] > 0.1, "zone " .. id .. " dark")
  end
end)

test("leaving the override returns to the schedule", function()
  local lamp = new()
  manual(lamp, {effect = "spin"})
  lamp:push{override = false}
  lamp:run(20)
  assert(lamp:timer_count() <= 2, "timers: " .. lamp:timer_count())
  -- Midday in the stub, after the morning: dark.
  for id = 1, 60 do assert_color(lamp.targets[id].color, {0, 0, 0, 0, 0}, "zone " .. id) end
end)

test("malformed scene strings are tolerated", function()
  local lamp = new()
  manual(lamp, {pal1 = "zz-ff00", pal2 = "", map = "g!"})
  lamp:run(1)
  manual(lamp, {pal1 = string.rep("f", 60), map = ""})
  lamp:run(1)
end)

test("outer_peak param rescales the outer ring", function()
  local lamp = new()
  manual(lamp, scene({{0, 0, 0, 0, 1}}, string.rep("0", 60)))
  lamp:set_param("outer_peak", 0.3)
  lamp:run(0.1)
  assert(near(lamp.targets[lamp.zones.outer[1].id].color[5], 0.3, 1e-3))
  assert(near(lamp.targets[1].color[5], 1, 1e-3))
end)

test("snooze while overridden", function()
  local lamp = new()
  manual(lamp)
  lamp:push{snooze = true}
  lamp:run(1)
  assert_color(lamp.targets[1].color, quantize(PALETTE[1]), "zone 1")
end)

local worst = Lamp.new{source = SOURCE}
for _, t in ipairs(tests) do
  local lamp_new = Lamp.new
  local made
  Lamp.new = function(o) made = lamp_new(o); return made end
  local ok, err = pcall(t.fn)
  Lamp.new = lamp_new
  if made then
    for label, s in pairs(made.stats) do
      local w = worst.stats[label] or {calls = 0, max = 0}
      w.calls = w.calls + s.calls
      if s.max > w.max then w.max, w.worst = s.max, s.worst end
      worst.stats[label] = w
    end
  end
  if ok then
    io.write("ok    ", t.name, "\n")
  else
    failures = failures + 1
    io.write("FAIL  ", t.name, "\n      ", tostring(err), "\n")
  end
end
io.write(string.format("\nWorst case per callback, estimated for the lamp (limit %.1f ms; top level and start %.0f ms):\n",
                       Lamp.CALL_LIMIT / 1000, Lamp.START_LIMIT / 1000), worst:report(), "\n")
io.write(string.format("\n%d tests, %d failed\n", #tests, failures))
os.exit(failures == 0 and 0 or 1)
