-- home: the sunrise schedule with a manual override, for the home web app
-- (docs/home-app.md).
--
-- With override = false (the default after every restart) this behaves like
-- the built-in sunrise, including the startup and recovery pulses. With
-- override = true it shows the scene the web app pushed, whatever the phase.

local sunrise = require("sunrise")
local manual = require("manual")

local inputs_spec = {override = {"bool", default = false}}
for k, v in pairs(sunrise.inputs) do inputs_spec[k] = v end
for k, v in pairs(manual.inputs) do inputs_spec[k] = v end

program {
  name = "home",
  params = sunrise.params,
  inputs = inputs_spec,
}

local mode, demo

local function select_mode(fade_s)
  local replay = inputs.override and inputs.sunrise_demo
  local want = inputs.override and not replay and manual or sunrise
  if want == mode and demo == replay then return end
  if mode then mode.stop() end
  mode, demo = want, replay
  mode.start(fade_s, demo)
end

on("start", function()
  sunrise.set_state(device.state())
  select_mode(2)
end)

on("input", function(name, value)
  if name == "override" or name == "sunrise_demo" then
    select_mode(1.5)
  elseif sunrise.inputs[name] then
    sunrise.input(name, value)       -- tracks snooze even while overridden
  elseif mode == manual then
    manual.input(name, value)
  end
end)

on("param", function(name)
  if mode == sunrise then sunrise.update(2) else manual.param(name) end
end)

on("time", function()
  if mode == sunrise then sunrise.update(2) end
end)

on("state", function(state)
  sunrise.set_state(state)
  if mode == sunrise then sunrise.update(2) end
end)
