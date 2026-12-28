# Home web app

[homeapp/](../homeapp/) is a control page for everyday use of the lamp on the
home network. It talks to the lamp's `home` lighting program
([lua/home](../lua/home/), [lua-programs.md](lua-programs.md)), which is the
sunrise schedule plus a manual override.

```
 phone / laptop ──HTTP + WebSocket──▶ homeapp/server.py ──TCP :4242, input-role key──▶ lamp "home" program
 (any number of pages)                holds and saves the state,                         mailboxes
                                      pushes mailbox values
```

The page can't speak the lamp's authenticated protocol, so the server does it.
It holds the state, saves it to disk, keeps every open page in step, and
pushes the result to the lamp as mailbox values.

## Running it

Once per lamp, use the [dedicated admin key](provisioning.md#dedicated-lamp-keys)
to upload the program and enroll a separate key for the Home App.

```sh
make -C lua push                                   # upload the home program
ssh-keygen -t ed25519 -N '' -C homeapp -f ~/.config/h12d0/homeapp_ed25519
tools/h12d0 keys add ~/.config/h12d0/homeapp_ed25519.pub --role input
```

Then start the server:

```sh
make homeapp                    # = python3 homeapp/server.py
python3 homeapp/server.py --lamp 192.0.2.10 --port 8770   # if lamp.local doesn't resolve
```

It serves on every interface at port 8770 and logs the address to open, e.g.
`http://192.0.2.20:8770/`. On a phone, *Add to Home Screen* makes it an
app-like icon. The server loads its dedicated key from
`~/.config/h12d0/homeapp_ed25519` and pins the lamp through
`~/.config/h12d0/known_devices`. Set `H12D0_CONFIG` to use a separate
configuration directory for those files. The server needs a key it can load
without prompting, so keep the private file owned by the service user with
permissions `0600`. Keep its matching, labeled `.pub` file in the same
directory and use this key only for the Home App. `--sim` points the
server at the host simulator.

**Security.** The page has no login: anyone who can reach port 8770 can
change the light. The server's key has the `input` role, which can only push
mailbox values and read status. It can't upload programs, change settings or
Wi-Fi, or manage keys ([lamp-firmware.md](lamp-firmware.md#security-model)).

## Using it

- **Override** (top right): off means the lamp follows the sunrise schedule,
  including the startup and Wi-Fi status pulses. On means the lamp shows what
  the page sets. Touching any light control switches the override on, so
  there's no separate step to take control. Switch it off to hand back to the
  schedule.
- **Demos → Start sunrise demo:** replays the next scheduled sunrise, from first
  light through the normal fade-out, at the selected speed factor (1–600×).
  Adjust speed during the demo without jumping ahead or restarting. The demo
  takes the override; Stop restores the previous mode, and switching Override
  off immediately returns to the real schedule. Manual light controls cancel
  the demo.
- **Quick controls:** power, brightness, white presets from candle (1900 K)
  to cool (6500 K) with a colour-temperature slider, nine colours, and scenes.
  Relax, Read, Focus and Night light also set the brightness; Sunset, Ocean,
  Forest, Aurora (turning), Fireplace (flickering) and Rainbow keep it.
  Favourites saved below appear with the scenes (★). A white, colour or scene
  repaints the whole lamp and resets the section levels.
- **Fine-tune:** paint zones with a brush (drag), fill a ring, or pick a zone's
  colour. Each section (front centre, middle and edge, outer ring, back ring)
  has a fill swatch, an on/off switch and a level. Pick an effect (still,
  breathe, candle, spin, rainbow) and its speed, set the fade time for taps,
  and save, apply or delete favourites.
- **Preview:** the lamp at the top simulates the effect the way the program
  runs it, and dims with brightness. The front panel's rotation relative to
  the housing isn't known ([led-map.md](led-map.md)), so painted patterns may
  appear rotated on the lamp.
- **Lamp card:** connection, program, phase, Wi-Fi signal and the output cap.
  If the lamp's `max_level` setting is low, 100% brightness is still dim, and
  the card says so. An admin can raise it with
  `tools/h12d0 settings max_level=1`. The program also scales the outer ring
  by its `outer_peak` param (0.6). At full warm-white drive the ring blinked
  ([lamp-firmware.md](lamp-firmware.md#the-sunrise-program)).

The state (including favourites) is in `~/.config/h12d0/homeapp-state.json`.
The brush and whether *Fine-tune* is open are kept per browser.

## How it reaches the lamp

### Mailboxes

The `home` program declares these inputs, in addition to the sunrise's
`level`, `snooze` and `force_on`:

| Mailbox | Type | Meaning |
|---|---|---|
| `override` | bool | Manual scene instead of the schedule. Default `false` |
| `sunrise_demo` | bool | Replay the scheduled sunrise while override is on. Default `false` |
| `demo_speed` | number 1–600 | Demo solar-time speed factor. Default 120 |
| `power` | bool | Manual mode: on or off (master level 0) |
| `brightness` | number 0–1 | Master level, linear. The page's slider is perceptual: (percent/100)^2.2 |
| `effect` | enum | `still`, `breathe`, `candle`, `spin`, `rainbow` |
| `speed` | number 0–1 | Effect speed |
| `fade` | number 0–30 | Seconds for the transition to this change |
| `pal1`–`pal4` | string ≤ 60 | Four palette colours each: 15 hex digits per colour, 3 per channel (R, G, B, cool, warm), linear `000`–`fff` |
| `map` | string ≤ 60 | One hex digit per zone 1–60: its palette index |

A mailbox string can hold at most 64 bytes, and a program can declare at most
16 inputs ([lua-api.md](lua-api.md#declaring-program)). That rules out a
string per zone or per section with arbitrary colours. A palette of 16 colours
plus a 60-digit map lets every zone be painted, in four strings plus one, and
a whole-lamp colour is a 15-digit `pal1` and a map of zeros. The server
quantizes each zone's colour (paint × section level) to 12 bits. If a scene
has more than 16 distinct colours, it repeatedly merges the closest pair
(compared on the square roots of the channels, so dim colours stay distinct)
into their zone-weighted mean.

Every push carries `fade`. Drags send 0.25 s, so the lamp follows the slider
closely; taps send the *Fade* setting (0.8 s by default).

### The server's link to the lamp

`LampLink` in [server.py](../homeapp/server.py) keeps one authenticated
session (one of the lamp's four TCP channels) and pushes only the mailboxes
that differ from what the lamp holds, at most every 40 ms. While a slider is
dragged the pushes coalesce: the newest value wins. Every 5 s it reads
`status` and the mailboxes. If they differ, it pushes again. That catches a
lamp or program restart, which resets mailboxes to their defaults, and
changes from other tools. While the page's server runs, it decides these
mailboxes. If the lamp isn't running a program with these mailboxes, the page
says so and nothing is pushed.

JSON API, for scripts and shortcuts:

```sh
curl http://HOST:8770/api/state
curl -X POST http://HOST:8770/api/set -d '{"changes": {"override": true, "brightness": 30}, "fade": 2}'
curl -X POST http://HOST:8770/api/set -d '{"changes": {"override": false}}'
```

`changes` takes the state's keys: `override`, `power`, `brightness` (0–100),
`effect`, `speed` (0–100), `transition`, `paint` (60 × 5 linear values),
`sections`, `preset`, `favorites`.

### The program

[lua/home/main.lua](../lua/home/main.lua) switches between three modes:

- **schedule** ([lua/lib/sunrise.lua](../lua/lib/sunrise.lua)): the built-in
  sunrise, refactored to start and stop, with the status pulses from
  [lua/lib/status.lua](../lua/lib/status.lua);
- **demo**: uses the same sunrise schedule and rendering with a separate solar
  clock advanced by monotonic elapsed time at the selected speed factor;
- **manual** ([lua/home/manual.lua](../lua/home/manual.lua),
  [scene.lua](../lua/home/scene.lua)): the pushed scene and effect. Manual
  mode ignores the device phase, so a Wi-Fi outage doesn't interrupt it.

A push delivers one `input` event per mailbox. Manual mode coalesces them into
one update 20 ms later. The update runs as a task
([lua/lib/tasks.lua](../lua/lib/tasks.lua)) spread over several callbacks:
decoding 10 zones at a time, then fading 8 colour groups at a time, then
starting the effect. That keeps each callback to a few milliseconds on the
lamp ([lua-programs.md](lua-programs.md#cost-on-the-lamp)). Effects:

| Effect | How |
|---|---|
| still | One `fade()` per distinct colour |
| breathe | The master level swings between full and 12% (half-period 7 s → 1.5 s with speed) |
| candle | Every 0.25 → 0.06 s, six random zones fade to 50–90% of their colour |
| spin | Each ring has its own timer and turns once per 40 → 4 s; each zone fades to its neighbour's colour over one step |
| rainbow | Hue by zone angle from a 10° table, turning once per 120 → 8 s, one timer per ring |

## Tests

`make test` exercises the app's state, persistence, and connection to the
simulator, including the layout endpoint and sunrise demo.
