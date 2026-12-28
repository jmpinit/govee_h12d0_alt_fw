-- Manual mode: show the scene from the web app at a set brightness, with an
-- optional effect. A single push from the app delivers several mailboxes, so
-- changes are coalesced into one apply() a moment later.
--
-- On the lamp a callback must stay well inside its 10 ms budget, and a
-- fade() on one zone costs about 75 us (docs/lua-programs.md#cost-on-the-lamp).
-- So changes are applied by a task that decodes and renders in small chunks,
-- and the moving effects run one timer per ring, each fading at most 20 zones.

local scene = require("scene")
local tasks = require("tasks")

local M = {}

M.inputs = {
  power = {"bool", default = true},
  brightness = {"number", min = 0, max = 1, default = 0.25},   -- master level, linear
  effect = {"enum", values = {"still", "breathe", "candle", "spin", "rainbow"}, default = "still"},
  speed = {"number", min = 0, max = 1, default = 0.3},
  fade = {"number", min = 0, max = 30, default = 0.8},          -- seconds for the next change
}
for k, v in pairs(scene.inputs) do M.inputs[k] = v end

local active = false
local pending                 -- the timer of a coalesced apply()
local job                     -- the task applying the latest change
local scene_version, decoded_version = 1, 0
local base, groups            -- from scene.decode()
local timers = {}             -- the running effect's timers
local spin_offset = {0, 0, 0, 0, 0}   -- per ring, kept across restarts so motion doesn't jump
local hues, outer_hues        -- the rainbow's colour tables, while it runs

local function repeat_every(seconds, fn)
  timers[#timers + 1] = every(seconds, fn)
end

local function stop_effect()
  for i = #timers, 1, -1 do
    cancel(timers[i])
    timers[i] = nil
  end
  hues, outer_hues = nil, nil          -- the rainbow's tables
end

local function by_speed(slow, fast)
  return math.lerp(slow, fast, inputs.speed)
end

-- Fade every zone to its scene colour (inside the apply task).
local function show_scene(t)
  for i, g in ipairs(groups) do
    fade(g.zones, g.color, t)
    if i % 8 == 0 then tasks.pause() end
  end
end

local effects = {}

function effects.still(t)
  show_scene(t)
  level(inputs.brightness, t)
end

-- The whole lamp swells between full brightness and about a tenth of it.
function effects.breathe(t)
  show_scene(t)
  local hi = inputs.brightness
  local lo = hi * 0.12
  local half = by_speed(7, 1.5)
  local up = true
  level(hi, t)
  repeat_every(half, function()
    up = not up
    level(up and hi or lo, half)
  end)
end

-- A few random zones dim briefly on every tick, mostly by a little. The
-- dimmed colours are made once per scene colour and level, so ticks rarely
-- allocate.
local CANDLE_LEVELS = {0.5, 0.65, 0.8, 0.9}
function effects.candle(t)
  show_scene(t)
  level(inputs.brightness, t)
  local tick = by_speed(0.25, 0.06)
  local dimmed = {}             -- [scene colour][level] = dimmed colour
  local random = math.random
  repeat_every(tick, function()
    for _ = 1, 6 do
      local id = random(zones.count)
      local q = random(#CANDLE_LEVELS)
      local d = dimmed[base[id]]
      if not d then
        d = {}
        dimmed[base[id]] = d
      end
      local c = d[q]
      if not c then
        c = color.scale(base[id], CANDLE_LEVELS[q])
        d[q] = c
      end
      fade(id, c, tick * 2)
    end
  end)
end

-- The painted pattern turns around each ring once per period. Each ring has
-- its own timer, one zone step per tick, and each zone fades to its
-- neighbour's colour over the step, which reads as smooth motion.
function effects.spin(t)
  level(inputs.brightness, t)
  local period = by_speed(40, 4)
  for r, ring in ipairs(scene.rings) do
    local n = #ring
    local function show(dur)
      local off = spin_offset[r]
      for k = 1, n do
        fade(ring[k], base[ring[(k - 1 - off) % n + 1].id], dur)
      end
    end
    show(t)
    tasks.pause()
    repeat_every(period / n, function()
      spin_offset[r] = (spin_offset[r] + 1) % n
      show(period / n)
    end)
  end
end

-- Saturated hues around the lamp by angle, turning slowly. Ignores the
-- scene. Hues come from a table in 10 degree steps (color.hsv costs 140 us on
-- the lamp), indexed with integers; fades smooth between steps. The tables
-- exist only while the rainbow runs: memory is tight (128 KB per program).
local HUES = 36
local hue_bin = {}
for _, z in ipairs(zones.all) do hue_bin[z.id] = math.floor(z.angle * HUES / 360) % HUES end

function effects.rainbow(t)
  level(inputs.brightness, t)
  hues, outer_hues = {}, {}
  local gain = params.outer_peak
  for i = 0, HUES - 1 do
    hues[i] = color.hsv(i * 360 / HUES, 1, 1)
    outer_hues[i] = color.scale(hues[i], gain)
    if i % 9 == 8 then tasks.pause() end
  end
  local period_ms = math.floor(by_speed(120, 8) * 1000)
  local tick = math.max(period_ms / HUES / 1000, 0.25)    -- at most one 10 degree step per tick
  for r, ring in ipairs(scene.rings) do
    local hue_table = r == 4 and outer_hues or hues           -- ring 4 is the outer ring
    local function show(dur)
      local shift = time.uptime() * HUES // period_ms
      for k = 1, #ring do
        local z = ring[k]
        fade(z, hue_table[(hue_bin[z.id] + shift) % HUES], dur)
      end
    end
    show(t)
    tasks.pause()
    repeat_every(tick, function() show(tick) end)
  end
end

-- Decode the scene if it changed, then start the effect.
local function apply()
  pending = nil
  if not active then return end
  if job then job.cancel() end
  stop_effect()
  job = tasks.run(function()
    if decoded_version ~= scene_version then
      local v = scene_version
      base, groups = scene.decode(params.outer_peak, tasks.pause)
      decoded_version = v
      tasks.pause()
    end
    local t = inputs.fade
    if not inputs.power then
      level(0, t)
    else
      (effects[inputs.effect] or effects.still)(t)
    end
    job = nil
  end)
end

local function schedule_apply()
  if active and not pending then
    pending = after(0.02, apply)
  end
end

function M.start()
  active = true
  scene_version = scene_version + 1
  schedule_apply()
end

function M.stop()
  active = false
  stop_effect()
  if pending then cancel(pending) end
  pending = nil
  if job then job.cancel() end
  job = nil
end

function M.input(name)
  if scene.inputs[name] then scene_version = scene_version + 1 end
  schedule_apply()
end

function M.param(name)
  if name == "outer_peak" then
    scene_version = scene_version + 1
    schedule_apply()
  end
end

return M
