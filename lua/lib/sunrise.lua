-- The sunrise schedule as a mode a program can start and stop. It behaves
-- like the built-in program (firmware/programs/sunrise.lua,
-- docs/lamp-firmware.md#the-sunrise-program): the light follows the sun's
-- elevation, starting as a faint deep red on the back ring, climbing the
-- outer ring from the bottom, then opening out from the centre of the front
-- panel while warming to white. Some time after sunrise it fades off.
--
-- The program declares M.params and M.inputs in its program{}, forwards
-- the "input" events named in M.inputs to M.input, and passes device states
-- to M.set_state (device.state() costs 0.6 ms on the lamp, so it isn't
-- called on every update).
--
-- Differences from the built-in: sunrise is worked out in a callback of its
-- own and noon is estimated (sun.crossing and sun.noon take about 3 and 5 ms
-- on the lamp, which with the rest of an update overran the 10 ms budget),
-- and snooze=true keeps the next morning dark if it isn't morning yet.

local status = require("status")
local tasks = require("tasks")

local M = {}

M.params = {
  start_elevation = {"number", min = -18, max = 0, default = -12},  -- degrees: first light
  full_elevation = {"number", min = -6, max = 20, default = 6},     -- degrees: full brightness
  off_after_min = {"number", min = 0, max = 720, default = 60},     -- after sunrise
  fade_off_min = {"number", min = 0, max = 120, default = 10},
  peak = {"number", min = 0, max = 1, default = 1},
  outer_peak = {"number", min = 0, max = 1, default = 0.6},       -- outer-ring relative peak
}

M.inputs = {
  level = {"number", min = 0, max = 1, default = 1},   -- live dimmer
  snooze = {"bool", default = false},                  -- true: dark for the rest of this morning
  sunrise_demo = {"bool", default = false},          -- replay the scheduled sunrise
  demo_speed = {"number", min = 1, max = 600, default = 120}, -- virtual seconds per real second
  force_on = {"bool", default = false},                -- full warm white until cleared
}

local demo, demo_job
local STEP = 10          -- seconds between updates; each update fades over the same time
local active = false
local snooze_until, snooze_wanted = 0, false
local warned = false
local step_timer, render_timer, computing
local state = {phase = "ready"}

-- How far along a zone is at overall progress p (0..1).
local function coverage(z, p)
  if z.chain == "back" then
    return math.smoothstep(0.0, 0.3, p)
  elseif z.chain == "outer" then
    local height = (z.y / z.radius + 1) / 2          -- 0 at the bottom, 1 at the top
    local s = 0.1 + 0.35 * height
    return math.smoothstep(s, s + 0.3, p)
  else
    local s = 0.35 + 0.3 * math.min(z.radius, 1)     -- centre first
    return math.smoothstep(s, s + 0.35, p)
  end
end

-- Sunrise and solar noon for the solar day containing now, or nil while
-- sunrise is being worked out (sun.crossing takes about 3 ms on the lamp, so
-- it runs in a callback of its own and the update follows). Noon is only the
-- morning's cutoff, so mean solar noon from the longitude is close enough
-- (within about 16 minutes); sun.noon would take 5 ms.
local DAY = 86400000
local cached = {}
local function times(now, lat, lon)
  local offset = math.floor(lon * 240000)
  local day = (now + offset) // DAY
  if cached.day == day and cached.lat == lat and cached.lon == lon then
    return cached.t
  end
  if not computing then
    computing = tasks.run(function()
      local sunrise = sun.crossing(lat, lon, now, -0.833, true)
      cached = {day = day, lat = lat, lon = lon, t = {sunrise = sunrise, noon = day * DAY + DAY // 2 - offset}}
      tasks.pause()
      computing = nil
      M.update(2)
    end)
  end
  return nil
end

local function cancel_render()
  if render_timer then
    cancel(render_timer)
    render_timer = nil
  end
end

-- The demo has its own solar clock. Keep elapsed time continuous when the
-- speed changes, without altering time.utc() or the real morning's snooze.
local function demo_now()
  return demo.utc + math.floor((time.uptime() - demo.uptime) * demo.speed)
end

local function set_demo_timer()
  if step_timer then cancel(step_timer) end
  local step = math.max(0.25, STEP / demo.speed)
  step_timer = every(step, function() M.update(step) end)
  return step
end

function M.update(fade_s)
  if not active then return end
  fade_s = fade_s or STEP
  cancel_render()
  if not demo and not inputs.force_on and not state.preview and status.needed(state) then
    status.show(state.phase)
    return
  end
  status.stop()
  local now = time.utc()
  local lat, lon = location()
  if demo then
    if not demo.utc then return end   -- first light is being calculated
    now = math.min(demo_now(), demo.finish)
  end
  local p, f = 0, 0
  if inputs.force_on and not demo then
    p, f = 1, 1
  elseif now and lat then
    -- Skip the sun times altogether while the sun is below first light.
    local el = sun.position(lat, lon, now)
    if el > params.start_elevation then
      local t = times(now, lat, lon)
      if not t then return end                 -- being worked out; updates when known
      if t.sunrise and now < t.noon then
        if not demo and snooze_wanted then
          snooze_until, snooze_wanted = t.noon, false
        end
        if demo or now >= snooze_until then
          local span = math.max(params.full_elevation - params.start_elevation, 1)
          p = math.clamp((el - params.start_elevation) / span, 0, 1)
          -- Times are integer ms; adding a float would round to ~2 minutes (floats are single precision).
          local off_at = t.sunrise + math.floor(params.off_after_min * 60000)
          f = 1 - math.clamp((now - off_at) / math.max(params.fade_off_min * 60000, 1), 0, 1)
        end
      end
    end
  elseif now and not lat and not warned then
    print("no location set; staying dark")
    warned = true
  end

  if demo and now >= demo.finish then
    p, f = 0, 0
    if step_timer then cancel(step_timer) end
    step_timer = nil
  end
  level(params.peak * inputs.level, fade_s)
  if p <= 0 or f <= 0 then
    fade(zones.all, color.off, fade_s)
    return
  end
  local base = color.cct(1200 + 1800 * p)            -- deep red-orange to warm white
  local brightness = (0.01 + 0.99 * p * p) * f

  -- A partial sunrise has a different colour in each zone. Render it in
  -- small batches so each call stays well within the Lua budget.
  local next_zone = 1
  local function render()
    render_timer = nil
    if p == 1 then
      fade(zones.front, color.scale(base, brightness), fade_s)
      fade(zones.back, color.scale(base, brightness), fade_s)
      fade(zones.outer, color.scale(base, brightness * params.outer_peak), fade_s)
      return
    end
    local last = math.min(next_zone + 9, #zones.all)
    for i = next_zone, last do
      local z = zones.all[i]
      local gain = z.chain == "outer" and params.outer_peak or 1
      fade(z, color.scale(base, coverage(z, p) * brightness * gain), fade_s)
    end
    next_zone = last + 1
    if next_zone <= #zones.all then
      render_timer = after(0.02, render)
    end
  end
  render_timer = after(0.02, render)
end

function M.start(fade_s, replay)
  active = true
  if not replay then
    step_timer = every(STEP, function() M.update() end)
    M.update(fade_s or 2)
    return
  end

  demo = {}
  status.stop()
  fade(zones.all, color.off, 0.5)
  demo_job = tasks.run(function()
    local now = time.utc()
    local lat, lon = location()
    if not now or not lat then
      print("sunrise demo requires time and location")
      return
    end
    local dawn = sun.crossing(lat, lon, now, params.start_elevation, true)
    tasks.pause()
    if not dawn or dawn < now then
      dawn = sun.crossing(lat, lon, now + DAY, params.start_elevation, true)
      tasks.pause()
    end
    if not dawn then
      print("no upcoming first light for sunrise demo")
      return
    end
    local rise = sun.crossing(lat, lon, dawn, -0.833, true)
    tasks.pause()
    if not rise then
      print("no upcoming sunrise for demo")
      return
    end
    local offset = math.floor(lon * 240000)
    local day = (dawn + offset) // DAY
    local noon = day * DAY + DAY // 2 - offset
    local off = rise + math.floor((params.off_after_min + params.fade_off_min) * 60000)
    -- Cache the same times used by the schedule, then start the virtual clock.
    cached = {day = day, lat = lat, lon = lon, t = {sunrise = rise, noon = noon}}
    demo.utc, demo.uptime, demo.speed = dawn, time.uptime(), inputs.demo_speed
    demo.finish = math.min(noon, off)
    demo_job = nil
    local step = set_demo_timer()
    M.update(step)
  end)
end

function M.stop()
  active = false
  demo = nil
  if demo_job then demo_job.cancel() end
  demo_job = nil
  if step_timer then cancel(step_timer) end
  step_timer = nil
  if computing then computing.cancel() end
  computing = nil
  cancel_render()
  status.stop()
end

function M.set_state(s)
  state = s
end

function M.input(name, value)
  if name == "demo_speed" then
    if demo and demo.utc and step_timer then
      demo.utc, demo.uptime, demo.speed = demo_now(), time.uptime(), value
      local step = set_demo_timer()
      M.update(step)
    end
  elseif name == "snooze" then
    snooze_until, snooze_wanted = 0, value
    M.update(3)
  else
    M.update(2)
  end
end

return M
