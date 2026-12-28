-- The built-in default program: an artificial sunrise in step with the real
-- one at the configured location (docs/lamp-firmware.md#the-sunrise-program).
--
-- The light follows the sun's elevation. It starts as a faint deep red on the
-- back ring, climbs the outer ring from the bottom, then opens out from the
-- centre of the front panel while warming to white. Some time after sunrise
-- it fades off. Dark otherwise, unless the force_on mailbox is set.

program {
  name = "sunrise",
  params = {
    start_elevation = {"number", min = -18, max = 0, default = -12},  -- degrees: first light
    full_elevation = {"number", min = -6, max = 20, default = 6},     -- degrees: full brightness
    off_after_min = {"number", min = 0, max = 720, default = 60},     -- after sunrise
    fade_off_min = {"number", min = 0, max = 120, default = 10},
    peak = {"number", min = 0, max = 1, default = 1},
    outer_peak = {"number", min = 0, max = 1, default = 0.6},       -- outer-ring relative peak
  },
  inputs = {
    level = {"number", min = 0, max = 1, default = 1},   -- live dimmer
    snooze = {"bool", default = false},                  -- true: dark for the rest of this morning
    force_on = {"bool", default = false},                -- full warm white until cleared
  },
}

local STEP = 10          -- seconds between updates; each update fades over the same time
local snooze_until = 0
local warned = false
local render_timer
local status_timer, status_phase

-- A dim outer-ring pulse communicates startup and recovery states even when
-- the lamp has no clock or network. The same program runs the sunrise once
-- the lamp is ready. The enrollment SAS temporarily overrides these targets.
local status_colors = {
  setup = color.rgb(0, 0, 1),
  provisioning = color.rgb(0, 0.7, 1),
  wifi_joining = color.rgb(1, 0.4, 0),
  wifi_failed = color.rgb(1, 0, 0),
  waiting_time = color.rgb(0.4, 0, 1),
}

local function stop_status()
  if status_timer then cancel(status_timer) end
  status_timer, status_phase = nil, nil
end

local function show_status(phase)
  if status_phase == phase then return end
  stop_status()
  status_phase = phase
  local c = status_colors[phase]
  local bright = false
  level(1, 0)
  fade(zones.front, color.off, 0.2)
  fade(zones.back, color.off, 0.2)
  local function pulse()
    bright = not bright
    fade(zones.outer, color.scale(c, bright and 0.15 or 0.015), 0.7)
  end
  pulse()
  status_timer = every(0.8, pulse)
end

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

-- Sunrise and solar noon, computed once per solar day and place. Computing
-- noon directly avoids a second crossing when the clock first synchronizes.
local cached = {}
local function times(now, lat, lon)
  local offset = math.floor(lon * 240000)
  local day = (now + offset) // 86400000
  if cached.day ~= day or cached.lat ~= lat or cached.lon ~= lon then
    local sunrise = sun.crossing(lat, lon, now, -0.833, true)
    local noon = sun.noon(lat, lon, now)
    cached = {day = day, lat = lat, lon = lon, t = {sunrise = sunrise, noon = noon}}
  end
  return cached.t
end

local function morning(now, lat, lon)
  local t = times(now, lat, lon)
  if not t.sunrise or now >= t.noon then
    return nil
  end
  return t
end

local function update(fade_s)
  fade_s = fade_s or STEP
  if render_timer then
    cancel(render_timer)
    render_timer = nil
  end
  local state = device.state()
  if not inputs.force_on and not state.preview and status_colors[state.phase] then
    show_status(state.phase)
    return
  end
  stop_status()
  local now = time.utc()
  local lat, lon = location()
  local p, f = 0, 0
  if inputs.force_on then
    p, f = 1, 1
  elseif now and lat and now >= snooze_until then
    -- Skip crossing calculations altogether when the sun is below the first
    -- visible elevation. This is especially helpful on a nighttime cold boot.
    local el = sun.position(lat, lon, now)
    local t = el > params.start_elevation and morning(now, lat, lon)
    if t then
      local span = math.max(params.full_elevation - params.start_elevation, 1)
      p = math.clamp((el - params.start_elevation) / span, 0, 1)
      -- Times are integer ms; adding a float would round to ~2 minutes (floats are single precision).
      local off_at = t.sunrise + math.floor(params.off_after_min * 60000)
      f = 1 - math.clamp((now - off_at) / math.max(params.fade_off_min * 60000, 1), 0, 1)
    end
  elseif now and not lat and not warned then
    print("no location set; staying dark")
    warned = true
  end

  level(params.peak * inputs.level, fade_s)
  if p <= 0 or f <= 0 then
    fade(zones.all, color.off, fade_s)
    return
  end
  local base = color.cct(1200 + 1800 * p)            -- deep red-orange to warm white
  local brightness = (0.01 + 0.99 * p * p) * f

  -- The partial sunrise has different colours in each zone. Render it in
  -- small batches so even an uncached execution stays within the Lua budget.
  local next_zone = 1
  local function render()
    render_timer = nil
    if p == 1 then
      fade(zones.front, color.scale(base, brightness), fade_s)
      fade(zones.back, color.scale(base, brightness), fade_s)
      fade(zones.outer, color.scale(base, brightness * params.outer_peak), fade_s)
      return
    end
    local last = math.min(next_zone + 11, #zones.all)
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

on("start", function() update(2) end)
on("state", function() update(2) end)
on("time", function() update(2) end)
on("param", function() update(2) end)
on("input", function(name, value)
  if name == "snooze" then
    snooze_until = 0
    local now, lat, lon = time.utc(), location()
    if value and now and lat then
      local t = morning(now, lat, lon)
      if t then snooze_until = t.noon end
    end
    update(3)
  else
    update(2)
  end
end)
every(STEP, function() update() end)
