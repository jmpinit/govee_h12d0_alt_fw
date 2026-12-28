-- Checks the cost model in lua/test/lamp.lua against timings measured on the
-- lamp (December 20, 2026, firmware 0.2.0, flash build at 192 MHz). Each
-- snippet ran in its own timer callback on the lamp and was timed with
-- time.uptime() (1 ms resolution). The worst of many runs is given, which for
-- the allocating snippets includes collector steps.
--
--   lua5.4 lua/test/test_model.lua

local Lamp = dofile((os.getenv("H12D0_ROOT") or ".") .. "/lua/test/lamp.lua")

local CASES = {
  -- name, measured ms, snippet, collector included in the measurement
  {"loop2000", 1, "local s = 0 for i = 1, 2000 do s = s + i end"},
  {"loop8000", 5, "local s = 0 for i = 1, 8000 do s = s + i end"},
  {"tab200", 5, "local j for i = 1, 200 do j = {i, i, i} end", true},
  {"col100", 6, "local j for i = 1, 100 do j = color.scale({1, 0.5, 0.2, 0, 0}, 0.5) end", true},
  {"fade60", 5, "for i = 1, 60 do fade(i, color.off, 1) end"},
  {"fadeall", 1, "fade(zones.all, color.off, 1)"},
  {"state10", 6, "for i = 1, 10 do device.state() end"},
  {"utc100", 1, "for i = 1, 100 do time.utc() end"},
  {"level50", 1, "for i = 1, 50 do level(1, 1) end"},
  {"timers20", 2, "for i = 1, 20 do cancel(after(100, print)) end"},
  {"sub200", 4, "local s = string.rep('0f3', 20) for i = 1, 200 do tonumber(string.sub(s, i % 50 + 1, i % 50 + 3), 16) end"},
  {"hsv50", 7, "for i = 1, 50 do color.hsv(i * 7, 1, 1) end"},
  {"sunpos5", 7, "local lat, lon = location() for i = 1, 5 do sun.position(lat, lon, time.utc()) end"},
  {"noon", 5, "local lat, lon = location() sun.noon(lat, lon, time.utc())"},
  {"crossing", 3, "local lat, lon = location() sun.crossing(lat, lon, time.utc(), -0.833, true)"},
}

local lamp = Lamp.new{}
local failures = 0
io.write(string.format("%-10s %8s %8s  %s\n", "case", "lamp ms", "model ms", "parts"))
for _, c in ipairs(CASES) do
  local name, measured, src, gc = c[1], c[2], c[3], c[4]
  local fn = assert(load(src, "=" .. name, "t", lamp.env))
  local ok, err, m = lamp:measure(fn)
  assert(ok, err)
  local model = m.us / 1000
  -- The model may be pessimistic, but not optimistic: a callback it passes
  -- must not take longer on the lamp. Timings are whole milliseconds, and
  -- the measurements with collector steps include pauses the model leaves
  -- to the margin under the limit.
  local low = gc and measured * 0.25 or math.max(measured - 1, measured * 0.6)
  local high = measured * 2.5 + 1
  local verdict = (model >= low and model <= high) and "ok" or "OFF"
  if verdict ~= "ok" then failures = failures + 1 end
  io.write(string.format("%-10s %8d %8.2f  %s  %s\n", name, measured, model, Lamp.describe(m), verdict))
end
io.write(string.format("\n%d cases, %d off\n", #CASES, failures))
os.exit(failures == 0 and 0 or 1)
