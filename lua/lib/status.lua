-- Startup and recovery indication: a dim pulse on the outer ring whose colour
-- names the device phase (docs/lua-api.md#device-state-and-startup-animations).
-- The same colours as the built-in sunrise.

local M = {}

M.colors = {
  setup = color.rgb(0, 0, 1),
  provisioning = color.rgb(0, 0.7, 1),
  wifi_joining = color.rgb(1, 0.4, 0),
  wifi_failed = color.rgb(1, 0, 0),
  waiting_time = color.rgb(0.4, 0, 1),
}

local timer, shown

-- Whether this state calls for a status pulse instead of normal lighting.
function M.needed(state)
  return M.colors[state.phase] ~= nil
end

function M.stop()
  if timer then cancel(timer) end
  timer, shown = nil, nil
end

-- Pulse for state.phase. Does nothing if that phase is already showing.
function M.show(phase)
  if shown == phase then return end
  M.stop()
  shown = phase
  local c = M.colors[phase]
  local bright = false
  level(1, 0)
  fade(zones.front, color.off, 0.2)
  fade(zones.back, color.off, 0.2)
  local function pulse()
    bright = not bright
    fade(zones.outer, color.scale(c, bright and 0.15 or 0.015), 0.7)
  end
  pulse()
  timer = every(0.8, pulse)
end

return M
