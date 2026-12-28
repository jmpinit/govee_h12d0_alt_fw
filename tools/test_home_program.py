"""The home lighting program (lua/home, docs/home-app.md).

- The host-Lua tests in lua/test/test_home.lua (behaviour and instruction
  budgets), if lua5.4 is installed.
- The bundle in the host simulator's real VM: it must pass the lamp's
  declaration checks and sandbox, and survive every effect, malformed scenes
  and fast pushes from an input-role key without a fault.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
from lua_bundle import bundle  # noqa: E402
from test_lamp_sim import SIM, LampSimTest  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAIN = os.path.join(ROOT, "lua", "home", "main.lua")
LIB = os.path.join(ROOT, "lua", "lib")
LUA = shutil.which("lua5.4") or shutil.which("lua")


def home_source():
    return bundle(MAIN, [LIB])[0]


@unittest.skipUnless(LUA, "needs lua5.4")
class HomeProgramLuaTest(unittest.TestCase):
    def test_host_lua_suite(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "home.lua")
            with open(path, "w") as f:
                f.write(home_source())
            r = subprocess.run([LUA, "lua/test/test_home.lua", path], cwd=ROOT, capture_output=True, text=True,
                               env=dict(os.environ, H12D0_ROOT=ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


@unittest.skipUnless(os.path.exists(SIM), "run `make host` first")
class HomeProgramSimTest(LampSimTest):
    def load_home(self):
        self.enroll()
        with self.connect() as d:
            d.load_program(home_source(), "home")
            time.sleep(0.3)
            s = d.status()
            self.assertEqual((s["program"], s["program_state"]), ("home", "running"), s["program_error"])

    def assert_healthy(self, d):
        s = d.status()
        self.assertEqual(s["program_state"], "running", s["program_error"])
        self.assertEqual(s["faults"], 0, s["program_error"])

    def test_home_schema(self):
        self.load_home()
        with self.connect(self.input) as d:
            schema = d.schema()
            for name in ("override", "power", "brightness", "effect", "speed", "fade", "map",
                         "pal1", "pal2", "pal3", "pal4", "level", "snooze", "force_on"):
                self.assertIn(name, schema["inputs"])
            self.assertIn("outer_peak", schema["params"])
            self.assertFalse(d.inputs()["override"])

    def test_home_effects_and_pushes(self):
        self.load_home()
        pal = "".join(f"{i * 273:03x}" * 5 for i in range(4))     # 4 colours
        with self.connect(self.input) as d:
            d.push(override=True, pal1=pal, pal2=pal, pal3=pal, pal4=pal,
                   map="0123456789abcdef" * 3 + "0123456789ab", brightness=0.4, fade=0.3)
            for effect in ("still", "breathe", "candle", "spin", "rainbow"):
                for speed in (0.0, 1.0):
                    d.push(effect=effect, speed=speed)
                    time.sleep(0.4)
                    for i in range(10):
                        d.push(brightness=i / 10, fade=0.2)
                    self.assert_healthy(d)
            d.push(pal1="zz", map="!", power=False)
            time.sleep(0.2)
            d.push(power=True, override=False)
            time.sleep(0.5)
            self.assert_healthy(d)
            got = d.inputs()
            self.assertFalse(got["override"])
            self.assertEqual(got["pal1"], "zz")

    def test_home_rejects_bad_values(self):
        self.load_home()
        from h12d0ctl.device import DeviceError
        with self.connect(self.input) as d:
            for bad in ({"effect": "strobe"}, {"brightness": 2.0}, {"map": "0" * 61}):
                with self.assertRaises(DeviceError):
                    d.push(**bad)
            self.assert_healthy(d)


# Only the home tests from this module; LampSimTest's own tests run from test_lamp_sim.
for _name in [n for n in dir(LampSimTest) if n.startswith("test_")]:
    setattr(HomeProgramSimTest, _name, None)
del _name
del LampSimTest

if __name__ == "__main__":
    unittest.main()
