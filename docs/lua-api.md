# Lighting program API

Lighting programs are Lua 5.4 source files that run on the lamp
([lamp-firmware.md](lamp-firmware.md)). A program declares its parameters and
mailboxes, registers event handlers and sets *targets*. The lamp's native
light engine does the per-frame work: fades, interpolation and the master
level at 50 Hz. A program typically runs Lua only a few times a minute.
Programs can be split into modules and tested on the computer; see
[lua-programs.md](lua-programs.md).

```sh
tools/h12d0 load pulse.lua         # syntax-checked, stored, started
tools/h12d0 push rate=2            # from any machine with an enrolled key (input role is enough)
tools/h12d0 params hue=30          # admin
tools/h12d0 logs -f                # print() output and errors
```

## A complete example

```lua
program {
  name = "pulse",
  params = { hue = {"number", min = 0, max = 360, default = 200} },   -- set by admins, persisted
  inputs = { rate = {"number", min = 0.1, max = 5, default = 1},      -- mailboxes: pushed values
             on = {"bool", default = true} },
}

local bright = false
local function step()
  if not inputs.on then fade(zones.all, color.off, 1) return end
  bright = not bright
  local v = bright and 1 or 0.2
  fade(zones.all, color.hsv(params.hue, 1, v), 1 / inputs.rate)      -- native fade
end

local timer
local function restart()
  if timer then cancel(timer) end
  timer = every(1 / inputs.rate, step)
end

on("start", restart)
on("input", function(name) if name == "rate" then restart() end end)
```

## Declaring: `program{}`

Call it at most once, at the top. Each field spec is a table whose first entry
is the type, or just the type as a string:

| Type | Options | Lua value |
|---|---|---|
| `"number"` | `min`, `max`, `default` | float |
| `"integer"` | `min`, `max`, `default` | integer |
| `"bool"` | `default` | boolean |
| `"string"` | `maxlen` (≤ 64), `default` | string |
| `"enum"` | `values = {"a", "b", ...}`, `default` | string |

- **`params`** are settings, changed by admins with `h12d0 params`. They're
  persisted for this program, and survive reboots and restarts. Read them from
  the global table `params`.
- **`inputs`** are *mailboxes*: values that machines push with `h12d0 push`
  or `Device.push()`. Anyone holding an input or admin key can push. Read them
  from `inputs`.

The lamp validates every pushed value against the declaration before the
program sees it: type, range, enum membership and length. Undeclared names
are refused. Values are latest-wins: however fast they arrive, the program
gets at most one `input` event per mailbox per main-loop pass, carrying the
newest value. There are at most 16 params and 16 inputs.

## Events

```lua
on("start", fn)              -- once, after the program's top level has run
on("input", fn(name, value)) -- a mailbox changed (inputs[name] is already updated)
on("param", fn(name, value)) -- a param changed
on("time", fn)               -- the clock became valid or stepped, or location/TZ/preview changed
on("state", fn(state))       -- the physical device state changed
```

One handler per event; registering again replaces it.

## Device state and startup animations

The same Lua program can draw a startup or recovery animation and then
transition into its normal lighting behavior. Use `device.state()` at the
top level or inside `start` to read the initial state, and register a
`state` handler to receive changes. Each call or event receives a fresh table.

| Field | Value |
|---|---|
| `phase` | `setup`, `provisioning`, `wifi_joining`, `wifi_failed`, `waiting_time`, or `ready` |
| `wifi` | `off`, `joining`, `connected`, or `failed` |
| `provisioned` | Whether setup has been completed |
| `provisioning` | An enrollment session is active |
| `wifi_configured` | A network is saved or being tested |
| `time_valid` | The physical device clock is valid |
| `preview` | A virtual-clock preview is active |

For example, a program can pulse the outer ring during joining and switch
to its normal animation when the device is ready.

```lua
local timer
local function render(state)
  if timer then cancel(timer); timer = nil end
  if state.phase == "ready" or state.preview then
    fade(zones.all, color.cct(2800), 1)
    return
  end
  local c = state.phase == "wifi_failed" and color.rgb(1, 0, 0) or color.rgb(0, 0, 1)
  local bright = true
  set(zones.all, color.off)
  timer = every(0.8, function()
    fade(zones.outer, color.scale(c, bright and 0.15 or 0.015), 0.7)
    bright = not bright
  end)
end
on("start", function() render(device.state()) end)
on("state", render)
```

The built-in sunrise runs even before provisioning, showing a dim
outer-ring pulse (blue for setup, cyan for provisioning, amber for joining,
red for join failure, violet while waiting for valid time). The verified
enrollment color sequence temporarily overrides the program's output.
The sunrise schedule takes over when ready. `force_on` and previews can
still render while offline. Uploaded programs can implement their own
state indication using this API.

## Timers

```lua
local id = every(seconds, fn(now))   -- repeating, minimum 0.02 s
local id = after(seconds, fn)        -- once
local id = at("HH:MM", fn(now))      -- daily at local time (needs a valid clock)
cancel(id)
```

`now` is UTC in integer milliseconds (0 if the clock isn't set). There are at
most 32 timers. Timers run on program time, so a preview speeds them up.

## Animation

```lua
animate(fps, fn(t, dt))   -- per-frame callback, at most 50 fps; t, dt in seconds
stop_animation()
```

Use this only for effects that fades can't express. Each frame is a Lua call
with the 10 ms budget.

## Light

Zones are numbered 1–60. A *target* is a zone id, a zone table (anything with
an `id` field), or an array of targets, such as `zones.all`, `zones.front`,
`zones.outer` or `zones.back`.

```lua
fade(target, color, seconds)   -- native transition from the current value
set(target, color)             -- immediately
get(zone) -> color             -- current target value
level(x [, seconds])           -- master level 0..1 for the whole program
```

A colour is `{red, green, blue, cool_white, warm_white}`, each 0–1 (linear
drive). The helpers from the prelude:

```lua
color.off
color.rgb(r, g, b)               color.rgbw(r, g, b, cw, ww)
color.hsv(h, s, v)               -- RGB emitters only; h in degrees
color.cct(kelvin [, level])      -- approximate colour temperature, 1000-6500 K (uncalibrated)
color.scale(c, k)                color.mix(a, b, t)
```

The lamp scales everything by its `max_level` setting (0.02 by default during
development) and by a power limiter.

## Zones

`zones.all` lists all 60 zones, and `zones.front` (28), `zones.outer` (20)
and `zones.back` (12) list the chains. `zones.count` is 60. Each zone is a
table:

| Field | Meaning |
|---|---|
| `id` | 1–60 |
| `chain` | `"front"`, `"outer"` or `"back"` |
| `index` | position along its chain, from 0 |
| `x`, `y` | position, with the front panel's centre at 0,0, y up, and the panel's radius about 1 |
| `angle` | degrees around the centre |
| `radius` | distance from the centre (rings at 1.1 and 1.2) |

`zones.where(fn)` returns the zones for which `fn(zone)` is true. The
positions come from the webcam map in `hardware/layout.json`
([led-map.md](led-map.md)); `scripts/gen_zones.py` turns it into a C table.

## Time and the sun

```lua
time.utc()        -> integer ms, or nil if the clock isn't valid
time.valid()      -> boolean
time.uptime()     -> program-time ms (monotonic; runs fast during a preview)
time.localtime([ms]) -> {year, month, day, hour, min, sec, wday, yday, dst}   (configured TZ)
time.mktime{year=, month=, day=, hour=, min=, sec=} -> UTC ms

location()        -> lat, lon   (nothing if not configured)
sun.position(lat, lon, ms) -> elevation, azimuth   (degrees)
sun.noon(lat, lon, ms) -> solar noon in UTC ms
sun.times(lat, lon, ms) -> {astronomical_dawn, nautical_dawn, dawn, sunrise, noon,
                            sunset, dusk, nautical_dusk, astronomical_dusk}
sun.crossing(lat, lon, ms, elevation, rising) -> ms or nil
```

`sun.times` covers the local solar day containing `ms`. Events that don't
happen that day, such as sunrise in a polar winter, are missing. The sun
functions are slow on the lamp: `sun.position` about 1.4 ms, `sun.crossing`
about 3 ms, `sun.noon` about 5 ms, and `sun.times` more than either. Compute
the day's times once, in a callback of their own, and cache them
([lua-programs.md](lua-programs.md#cost-on-the-lamp)).

### Numbers and time

Lua floats here are **single precision**; integers are 64-bit. Keep
timestamps as integers. Adding a float to one rounds the result to about 2
minutes:

```lua
local off_at = t.sunrise + math.floor(minutes * 60000)   -- integer: exact
local bad    = t.sunrise + minutes * 60000                -- float: ±1 minute
```

Differences of times are small, and can be floats: `(now - t.sunrise) / 60000`
is fine.

## Output

`print(...)` writes to the lamp's log, which you can read with `h12d0 logs`.
It's limited to 20 lines a second.

## Sandbox

What a program can use:

- **Libraries:** `string`, `table`, `math`, `utf8`, `coroutine`, and the safe
  base functions (`pairs`, `ipairs`, `select`, `type`, `tostring`, `tonumber`,
  `error`, `assert`, `pcall`, `xpcall`, `setmetatable` without `__gc`,
  `getmetatable`, `rawget`, `rawset`, `rawequal`, `rawlen`, `next`).
- **Removed:** `io`, `os`, `debug`, `package`, `require`, `load`, `loadfile`,
  `dofile`, `collectgarbage`, `string.dump`. Lua patterns (`string.match`,
  `gmatch`, `gsub`) are removed because they can backtrack exponentially, and
  `string.find` does plain matching only.
- **Source only:** uploads are loaded in text mode, so bytecode is refused.
  They're syntax-checked before they replace the running program, and a
  rejected upload leaves the current program running.
- **Memory:** 128 KiB per program. On RAM builds the shared heap is smaller,
  about 110 KiB.
- **CPU:** the top level and `start` may run for 200 ms, and every other call
  for 10 ms. The budget covers coroutines, and `pcall` can't catch the error.
  Native recursion is limited to 120 levels.

A program that errors or exceeds a limit is stopped. Its memory is freed and
the lights hold their last targets. It restarts after 1, 2, 4 … 32 s. After 5
faults within 10 minutes the lamp falls back to the built-in sunrise.
`h12d0 status` shows the error and `h12d0 logs` shows the history.

On the hardware Lua runs about 2 M VM instructions a second, so 10 ms is
roughly 20,000 instructions. A 60-zone loop doing a little arithmetic and a
`fade` per zone takes a few milliseconds.

## Previewing

`h12d0 preview [--start HH:MM] [--speed 120] [--duration SECONDS]` restarts
the program on a virtual clock: `time.utc()`, timers, fades and `time.uptime`
all run `speed` times faster from the start time. Without `--start` it
previews the next sunrise. `h12d0 preview --stop` returns to real time.
