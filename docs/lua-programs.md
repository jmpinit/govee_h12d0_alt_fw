# Writing and pushing lighting programs

Lighting programs live in [lua/](../lua/), one directory per program, with
modules shared between programs in `lua/lib/`. The program API is
[lua-api.md](lua-api.md).

```
lua/
  Makefile
  lib/status.lua       startup and Wi-Fi status pulses
  lib/sunrise.lua      the sunrise schedule as a mode that starts and stops
  lib/tasks.lua        work spread over several callbacks (coroutines)
  home/main.lua        program{} and mode switching (docs/home-app.md)
  home/manual.lua      the manual scene and its effects
  home/scene.lua       decoding the scene mailboxes
  test/lamp.lua        an API stand-in for testing with the host's Lua
  test/test_model.lua  checks its cost model against timings from the lamp
  test/test_home.lua   tests of the home program
```

## Modules and the bundle

The lamp runs one source file, and its sandbox has no `require`.
[scripts/lua_bundle.py](../scripts/lua_bundle.py) follows literal
`require("name")` calls from `main.lua`. It looks for `name.lua` in the
program's directory, then in `lua/lib/`. It writes one file to
`build/lua/<program>.lua`, with each module wrapped in a function and a small
`require` that runs a module once, on first use, and caches what it returns,
as Lua's does.

A module is ordinary Lua that returns a table. Modules run when first
required, which is before `program{}` if `main.lua` requires them at the top.
So they may use the API (`zones`, `color`, `every`…) but not `params` or
`inputs` while loading. A module can export its own `params` and `inputs`
declarations for `main.lua` to merge into `program{}`, as `sunrise.lua` does.

Errors on the lamp name a line of the bundle (`program:212: ...`).
`make -C lua where LINE=212` maps it back to a source file and line.

## Make targets

```sh
make -C lua                     # bundle every program, syntax-check with luac
make -C lua test                # and run lua/test/test_<program>.lua for each
make -C lua push                # test, then upload PROGRAM (default home) to LAMP (default lamp.local)
make -C lua push LAMP=192.0.2.10
make -C lua show                # diff the lamp's running program against the bundle
make -C lua where LINE=212
make lua / make lua-push        # the same from the top level
```

`push` uses `tools/h12d0 load`, so it needs an admin key. The lamp keeps the
uploaded program across reboots and firmware updates, and uses it instead of
the built-in sunrise until `tools/h12d0 builtin`
([lamp firmware](lamp-firmware.md)).

## Testing with the host's Lua

[lua/test/lamp.lua](../lua/test/lamp.lua) runs a program with Lua 5.4 on the
computer (`brew install lua`) in a stand-in for the lamp. It provides:

- a sandbox like the lamp's;
- the real prelude and zone table;
- declaration checks with the lamp's limits (16 fields, strings ≤ 64 bytes,
  defaults in range);
- mailbox validation;
- a simulated clock with timers, and a rough sun;
- each zone's target and the master level, for assertions.

Tests push mailboxes, change the device state and run the clock for minutes
in milliseconds.

After the top level has run, the stand-in makes assigning a new global an
error, since that is almost always a missing `local`.

## Cost on the lamp

Every callback has a 10 ms budget, and five overruns in ten minutes send the
lamp back to the built-in sunrise
([lua-api.md](lua-api.md)). In practice a program has much less than 10 ms:

- **The collector runs inside callbacks.** Lua's incremental collector takes
  its steps when the program allocates, and the firmware doesn't run it
  between callbacks. On the lamp a callback that allocated 20 small tables
  usually took under 1 ms, but 4 to 5 ms in about one call in six: a
  collector step landing inside it. The more the program has allocated, the
  more such steps it pays for.
- **Some API calls cost milliseconds.** The API is native, but not free.

So keep a callback's own work under about **4 ms**, leaving the rest for a
collector step. The first push of the home program faulted three times in a
few minutes: its 10-second sunrise update (`device.state()`,
`sun.position()` and a batch of fades, about 3 ms) overran when a collector
step landed in it. The built-in sunrise faulted the same way.

Timings measured on the lamp (firmware 0.2.0, each the worst of many runs, 1 ms resolution):

| Work | Time on the lamp |
|---|---|
| Lua VM | about 3 M instructions a second (8,000-iteration loop: 5 ms) |
| Allocating a table | about 25 µs, including the collector's work over time |
| `fade()` of one zone | about 75 µs; `fade(zones.all, ...)` once: 1 ms |
| `level()` | 20 µs |
| `after()` + `cancel()` | about 100 µs |
| `time.utc()` | 10 µs |
| `string.sub()` + `tonumber()` | about 20 µs |
| `color.hsv()` | about 140 µs |
| `device.state()` | about 0.6 ms |
| `sun.position()` | about 1.4 ms |
| `sun.crossing()` | about 3 ms |
| `sun.noon()` | about 5 ms |

What that means for programs:

- Don't call `device.state()` on every update. Keep the table from `start`
  and from each `state` event.
- Do the expensive sun calls in a callback of their own, once a day.
  `lib/sunrise.lua` works out sunrise in a task of its own and estimates
  noon from the longitude (mean solar noon, within about 16 minutes), since
  noon is only the cutoff for the morning.
- Fading the whole lamp zone by zone (60 fades, about 4.5 ms) is too much for
  one callback. Fade groups of zones that share a colour with one call, or
  give each ring its own timer (the home program's spin and rainbow), or
  spread the work with `lib/tasks.lua`.
- Precompute colours (`color.hsv` is slow), but mind the memory.

**`lib/tasks.lua`** runs a function as a coroutine. Each `tasks.pause()` ends
the callback, and the task resumes in a new one straight after (`after(0)`),
with a fresh budget. The home program decodes a scene 10 zones at a time this
way, and renders it 8 colour groups at a time.

**Memory.** A program has 128 KiB. The environment and prelude take about
47 KB, and the compiled home program about 55 KB of what remains, which
leaves under 20 KB of room for its data. Allocation failures end the program with "not enough
memory". In the simulator the rainbow first failed this way, holding two
72-colour tables alongside the rest. It now builds 36-colour tables when it
starts and drops them when it stops. Watch `lua mem` in `tools/h12d0 status`
after a change. On the lamp the home program ranges from about 75 to 126 KB
as the collector cycles.

### The stand-in's cost model

The stand-in estimates each callback's time on the lamp and fails a test when
one is over 4 ms (`LAMP_CALL_LIMIT=` in µs changes it), or 120 ms for the top
level and `start`. The estimate is:

- 0.32 µs per Lua VM instruction;
- 0.12 µs per byte allocated (as measured by the host's Lua), for the
  allocation and the collector's work over time;
- 8 µs per C function call;
- the measured time of each API call, from the table above (`Lamp.US` in
  [lua/test/lamp.lua](../lua/test/lamp.lua)).

It leaves out the collector's pauses, which are what the margin under 10 ms
is for. [lua/test/test_model.lua](../lua/test/test_model.lua) runs the
snippets that were timed on the lamp through the model, and fails if an
estimate is optimistic or far too pessimistic. `make -C lua test` runs it
first. Measure again and update both files if the firmware changes.

The tests print the worst estimate per kind of callback. `LAMP_PROFILE=1`
prints the busiest source lines of any call over the limit. Under this model,
the home program's worst callbacks are about 3.3 ms (`start` in schedule mode,
which calls `device.state()` and `sun.position()`) and 3.2 ms (the task that
calls `sun.crossing()`). An effect's tick is at most about 1.6 ms (one ring of
20 fades).

**Lua 5.4's count hook overcounts for counts above 1.** With
`debug.sethook(f, "", 10)` a 1,000-iteration loop measured 3,340
instructions; with a count of 1 it measured 2,011, which is exact. The
stand-in counts every instruction. Hooks are per coroutine, so the stand-in's
`coroutine.resume` installs the hook in the coroutine too. The whole home
suite runs in about 3 s.

`make test` runs the same suite, then
[tools/test_home_program.py](../tools/test_home_program.py) loads the bundle
into the host simulator's real VM. There, every effect, malformed scenes, fast
pushes from an input-role key and out-of-range values must leave the program
running with no faults. This is where the memory limit is enforced: the
stand-in doesn't model it.
