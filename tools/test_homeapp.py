"""The home web app (homeapp/, docs/home-app.md): the scene encoding, and the
server end to end against the host simulator running the home program."""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.request

from cryptography.hazmat.primitives import serialization

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, os.path.join(ROOT, "homeapp"))
import scene  # noqa: E402
from h12d0ctl.sshkeys import KeySigner, format_public  # noqa: E402
from test_home_program import home_source  # noqa: E402
from test_lamp_sim import SIM, LampSimTest, free_port  # noqa: E402


def decode(mb):
    """The program's view of the mailboxes: zone colours as 12-bit tuples."""
    pal = []
    for p in range(1, 5):
        s = mb[f"pal{p}"]
        for k in range(0, len(s), 15):
            pal.append(tuple(int(s[k + i * 3:k + i * 3 + 3], 16) for i in range(5)))
    return [pal[int(ch, 16)] for ch in mb["map"]]


class SceneTest(unittest.TestCase):
    def test_default_state_encodes_warm_white(self):
        mb = scene.mailboxes(scene.default_state(), 0.8)
        self.assertEqual(mb["map"], "0" * 60)
        self.assertEqual(mb["pal1"], "000000000000fff")
        self.assertEqual(mb["pal2"], "")
        self.assertFalse(mb["override"])
        self.assertAlmostEqual(mb["brightness"], 0.4 ** 2.2)

    def test_sections_scale_zones(self):
        st = scene.default_state()
        st["sections"]["back"] = {"on": True, "level": 50}
        st["sections"]["outer"] = {"on": False, "level": 100}
        zones = decode(scene.mailboxes(st, 1))
        self.assertEqual(zones[0], (0, 0, 0, 0, 4095))
        self.assertEqual(zones[28], (0, 0, 0, 0, 0))                 # outer off
        self.assertEqual(zones[48], (0, 0, 0, 0, round(0.5 ** 2.2 * 4095)))

    def test_every_zone_distinct_merges_to_16(self):
        st = scene.default_state()
        st["paint"] = [[i / 59, 1 - i / 59, (i % 7) / 6, 0, 0] for i in range(60)]
        t = time.monotonic()
        mb = scene.mailboxes(st, 1)
        self.assertLess(time.monotonic() - t, 0.5)
        self.assertEqual(len(set(decode(mb))), 16)
        self.assertTrue(all(len(mb[f"pal{p}"]) == 60 for p in range(1, 5)))

    def test_merged_gradient_stays_close(self):
        st = scene.default_state()
        st["paint"] = [[i / 59, 1 - i / 59, 0.5, 0, 0] for i in range(60)]
        zones = decode(scene.mailboxes(st, 1))
        self.assertEqual(len(set(zones)), 16)
        for i, z in enumerate(zones):
            want = [round(v * 4095) for v in st["paint"][i]]
            self.assertLess(max(abs(a - b) for a, b in zip(z, want)), 300, i)   # ~4 of 59 steps

    def test_16_colours_are_exact(self):
        st = scene.default_state()
        colours = [[(i % 4) / 3, (i // 4) / 3, 0.5, 0, i / 15] for i in range(16)]
        st["paint"] = [colours[i % 16] for i in range(60)]
        zones = decode(scene.mailboxes(st, 1))
        for i, z in enumerate(zones):
            self.assertEqual(z, tuple(round(v * 4095) for v in colours[i % 16]))

    def test_validation(self):
        with self.assertRaises(ValueError):
            scene.validate({"effect": "strobe"})
        with self.assertRaises(ValueError):
            scene.validate({"paint": [[0, 0, 0, 0, 0]] * 59})
        with self.assertRaises(ValueError):
            scene.validate({"override": 1})
        with self.assertRaises(ValueError):
            scene.validate({"bogus": 1})
        self.assertEqual(scene.validate({"brightness": 250})["brightness"], 100)

    def test_load_ignores_bad_saved_values(self):
        st = scene.load({"brightness": "x", "power": False, "paint": "nope"})
        self.assertFalse(st["power"])
        self.assertEqual(st["brightness"], 40)
        self.assertEqual(len(st["paint"]), 60)


def write_key(path, signer=None):
    key = signer._key if signer else None
    data = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.OpenSSH,
                             serialization.NoEncryption())
    with open(path, "wb") as f:
        f.write(data)
    os.chmod(path, 0o600)
    with open(path + ".pub", "w") as f:
        f.write(format_public(signer.public, "homeapp@light.home") + "\n")


@unittest.skipUnless(os.path.exists(SIM), "run `make host` first")
class HomeAppServerTest(LampSimTest):
    def setUp(self):
        super().setUp()
        self.enroll()
        with self.connect() as d:
            d.load_program(home_source(), "home")
        self.cfg = os.path.join(self.tmp, "cfg")
        os.makedirs(self.cfg)
        shutil.copy(self.known.path, os.path.join(self.cfg, "known_devices.sim"))
        key = os.path.join(self.cfg, "homeapp_ed25519")
        write_key(key, self.input)
        self.http_port = free_port()
        self.server_log = open(os.path.join(self.tmp, "server.log"), "w")
        self.server = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "homeapp", "server.py"), "--sim", "--lamp-port", str(self.sim.port),
             "--bind", "127.0.0.1", "--port", str(self.http_port),
             "--state", os.path.join(self.tmp, "state.json")],
            env=dict(os.environ, H12D0_CONFIG=self.cfg),
            stdout=subprocess.DEVNULL, stderr=self.server_log)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", self.http_port), timeout=0.1).close()
                break
            except OSError:
                time.sleep(0.05)
        self.wait_for(lambda s: s["lamp"].get("compatible"))

    def tearDown(self):
        self.server.kill()
        self.server.wait()
        self.server_log.close()
        super().tearDown()

    def api(self, path, body=None):
        req = urllib.request.Request(f"http://127.0.0.1:{self.http_port}{path}",
                                     data=json.dumps(body).encode() if body is not None else None,
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=5) as r:
            return json.load(r)

    def wait_for(self, pred, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            s = self.api("/api/state")
            if pred(s):
                return s
            time.sleep(0.1)
        with open(os.path.join(self.tmp, "server.log")) as f:
            self.fail(f"timed out; state {s['lamp']}\n{f.read()}")

    def lamp_inputs(self, pred, timeout=8):
        deadline = time.monotonic() + timeout
        with self.connect() as d:
            while True:
                got = d.inputs()
                if pred(got) or time.monotonic() > deadline:
                    return got
                time.sleep(0.1)

    def test_page_and_layout_served(self):
        with urllib.request.urlopen(f"http://127.0.0.1:{self.http_port}/", timeout=5) as r:
            page = r.read()
            self.assertIn(b"Override", page)
            self.assertIn(b'id="demos-title">Demos', page)
        self.assertEqual(len(self.api("/layout.json")["bands"]), 5)

    def test_set_reaches_the_lamp(self):
        paint = [[1, 0, 0, 0, 0]] * 28 + [[0, 0, 1, 0, 0]] * 32
        self.api("/api/set", {"changes": {"override": True, "brightness": 60, "effect": "candle", "paint": paint},
                              "fade": 1.5})
        got = self.lamp_inputs(lambda i: i["override"] and i["effect"] == "candle")
        self.assertTrue(got["override"])
        self.assertEqual(got["effect"], "candle")
        self.assertAlmostEqual(got["brightness"], 0.6 ** 2.2, places=5)
        self.assertEqual(got["map"], "0" * 28 + "1" * 32)
        self.assertEqual(got["pal1"], "fff000000000000" + "000000fff000000")
        self.assertAlmostEqual(got["fade"], 1.5, places=5)
        with self.connect() as d:
            self.assertEqual(d.status()["faults"], 0)

    def test_sunrise_demo_reaches_the_lamp(self):
        self.api("/api/set", {"changes": {"override": False}})
        self.api("/api/set", {"changes": {"sunrise_demo": True, "demo_speed": 180}})
        got = self.lamp_inputs(lambda i: i["sunrise_demo"])
        self.assertTrue(got["sunrise_demo"])
        self.assertTrue(got["override"])
        self.assertEqual(got["demo_speed"], 180)
        active = self.wait_for(lambda s: s["lamp"].get("sunrise_demo_active"))
        self.assertIsInstance(active["lamp"]["sunrise_demo_started"], (int, float))
        self.api("/api/set", {"changes": {"demo_speed": 600}})
        got = self.lamp_inputs(lambda i: i["demo_speed"] == 600)
        self.assertTrue(got["sunrise_demo"])
        self.api("/api/set", {"changes": {"override": False}})
        got = self.lamp_inputs(lambda i: not i["sunrise_demo"] and not i["override"])
        self.assertFalse(got["sunrise_demo"])
        self.assertFalse(got["override"])
        stopped = self.wait_for(lambda s: s["lamp"].get("sunrise_demo_active") is False)
        self.assertIsNone(stopped["lamp"]["sunrise_demo_started"])
        self.assertFalse(scene.load({"sunrise_demo": True})["sunrise_demo"])

    def test_bad_change_is_refused(self):
        with self.assertRaises(urllib.error.HTTPError) as cm:
            self.api("/api/set", {"changes": {"effect": "strobe"}})
        self.assertEqual(cm.exception.code, 400)

    def test_lamp_restart_gets_state_again(self):
        self.api("/api/set", {"changes": {"override": True, "effect": "spin"}})
        self.lamp_inputs(lambda i: i["override"])
        with self.connect() as d:
            d.restart()                          # mailboxes back to their defaults
        got = self.lamp_inputs(lambda i: i["override"] and i["effect"] == "spin", timeout=15)
        self.assertTrue(got["override"])
        self.assertEqual(got["effect"], "spin")

    def test_state_survives_server_restart(self):
        self.api("/api/set", {"changes": {"brightness": 77, "override": True}})
        time.sleep(1.5)                          # saved after a second
        self.server.kill()
        self.server.wait()
        with open(os.path.join(self.tmp, "state.json")) as f:
            self.assertEqual(json.load(f)["brightness"], 77)


for _name in [n for n in dir(LampSimTest) if n.startswith("test_")]:
    setattr(HomeAppServerTest, _name, None)
del _name
del LampSimTest

if __name__ == "__main__":
    unittest.main()
