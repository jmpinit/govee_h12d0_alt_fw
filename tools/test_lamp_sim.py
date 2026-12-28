"""Integration tests: the lamp core in the host simulator, driven by h12d0ctl.

Builds nothing itself: run `make host` first (`make test` does). Skipped if
build/host/lamp-sim is missing.
"""

import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from h12d0ctl import wire  # noqa: E402
from h12d0ctl.device import Device, DeviceError, TcpStream, UnknownDevice  # noqa: E402
from h12d0ctl.secure import ENROLL, HandshakeError, Session  # noqa: E402
from h12d0ctl.sshkeys import KeySigner, KnownDevices  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIM = os.path.join(ROOT, "build", "host", "lamp-sim")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Sim:
    def __init__(self, tmp, ntp=True, show=False):
        self.tmp = tmp
        self.flash = os.path.join(tmp, "flash.bin")
        self.port, self.ble_port = free_port(), free_port()
        self.ntp = ntp
        self.show = show
        self.proc = None

    def start(self):
        args = [SIM, "--port", str(self.port), "--ble-port", str(self.ble_port), "--flash", self.flash]
        if not self.ntp:
            args.append("--no-ntp")
        if self.show:
            args.append("--show")
        self.log = open(os.path.join(self.tmp, "sim.log"), "a")
        self.proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=self.log)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.1).close()
                return self
            except OSError:
                time.sleep(0.02)
        raise RuntimeError("simulator didn't start")

    def stop(self):
        if self.proc:
            self.proc.kill()
            self.proc.wait()
            self.proc = None
            self.log.close()

    def kill_after(self, seconds):
        time.sleep(seconds)
        self.stop()


@unittest.skipUnless(os.path.exists(SIM), "run `make host` first")
class LampSimTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.sim = Sim(self.tmp).start()
        self.admin = KeySigner.generate("admin")
        self.input = KeySigner.generate("input")
        self.known = KnownDevices(os.path.join(self.tmp, "known"))

    def tearDown(self):
        self.sim.stop()
        shutil.rmtree(self.tmp)

    def enroll(self, ssid="TestNet", **extra):
        d = Device.enroll(TcpStream("127.0.0.1", self.sim.ble_port), self.admin)
        with d:
            d.prov_key(self.input.public, "input", "home automation")
            settings = {"name": "lamp-test", "lat": 42.36, "lon": -71.06, "tz": "EST5EDT,M3.2.0,M11.1.0",
                        "time_ms": int(time.time() * 1000)}
            if ssid:
                settings.update(ssid=ssid, psk="pw")
            settings.update(extra)
            d.prov_apply(**settings)
            events = []
            while not events or events[-1][0] not in ("done", "failed"):
                events.append(d.next_event(10))
            self.known.add("lamp-test", d.session.device_pub)
            return events, d.session.device_pub

    def connect(self, signer=None, **kw):
        return Device.connect("127.0.0.1", self.sim.port, signer=signer or self.admin, known=self.known, **kw)

    # ---- provisioning ----

    def test_provision_and_status(self):
        events, _ = self.enroll()
        self.assertEqual([e for e, _ in events], ["joining", "connected", "done"])
        with self.connect() as d:
            s = d.status()
            self.assertTrue(s["provisioned"])
            self.assertEqual(s["name"], "lamp-test")
            self.assertEqual(s["role"], "admin")
            self.assertEqual(s["program"], "sunrise")
            self.assertTrue(s["time_valid"])
            self.assertEqual(d.settings()["lat"], 42.36)
            roles = sorted(r for r, _, _ in d.keys())
            self.assertEqual(roles, ["admin", "input"])

    def test_provision_wifi_failure_keeps_setup_mode(self):
        events, _ = self.enroll(ssid="fail-net")
        self.assertEqual(events[-1][0], "failed")
        # Still unprovisioned: enrollment works again.
        events, _ = self.enroll(ssid="TestNet")
        self.assertEqual(events[-1][0], "done")

    def test_enroll_refused_once_provisioned(self):
        self.enroll()
        time.sleep(3.5)     # BLE stops advertising once Wi-Fi works
        with self.assertRaises((HandshakeError, OSError, ConnectionError, TimeoutError)):
            Device.enroll(TcpStream("127.0.0.1", self.sim.ble_port), KeySigner.generate())

    def test_enroll_session_cannot_do_admin_ops(self):
        d = Device.enroll(TcpStream("127.0.0.1", self.sim.ble_port), self.admin)
        with d:
            with self.assertRaises(DeviceError) as cm:
                d.status()
            self.assertEqual(cm.exception.status, 2)

    def test_ble_only_provisioning(self):
        events, _ = self.enroll(ssid=None)
        self.assertEqual(events[-1][0], "done")
        time.sleep(3.5)
        # Still reachable over the BLE stand-in, as the only transport.
        s = Session(TcpStream("127.0.0.1", self.sim.ble_port), self.admin)
        self.assertEqual(s.role, 1)
        s.close()

    # ---- authentication ----

    def test_unknown_key_refused(self):
        self.enroll()
        with self.assertRaises(HandshakeError):
            self.connect(KeySigner.generate())

    def test_input_role(self):
        self.enroll()
        with self.connect(self.input) as d:
            self.assertEqual(d.status()["role"], "input")
            d.push(level=0.3)
            for call in (lambda: d.set_params(peak=0.5), lambda: d.load_program("print(1)"),
                         lambda: d.keys(), lambda: d.settings(), lambda: d.set_wifi("x", "y"), d.retry_wifi):
                with self.assertRaises(DeviceError) as cm:
                    call()
                self.assertEqual(cm.exception.status, 2)

    def test_device_identity_pinned(self):
        self.enroll()
        other = KnownDevices(os.path.join(self.tmp, "other"))
        with self.assertRaises(UnknownDevice):
            Device.connect("127.0.0.1", self.sim.port, signer=self.admin, known=other)
        other.add("127.0.0.1", b"\x01" * 32)   # a different key under this name
        with self.assertRaises(UnknownDevice) as cm:
            Device.connect("127.0.0.1", self.sim.port, signer=self.admin, known=other)
        self.assertIn("CHANGED", str(cm.exception))

    def _raw_session(self):
        return Session(TcpStream("127.0.0.1", self.sim.port), self.admin)

    def test_tampered_frame_closes_session(self):
        self.enroll()
        s = self._raw_session()
        s.send(bytes([wire.PING]))
        s.recv()
        # Flip a ciphertext bit in the next frame.
        original = s.stream.write
        s.stream.write = lambda data: original(data[:-1] + bytes([data[-1] ^ 1]))
        s.send(bytes([wire.PING]))
        with self.assertRaises((ConnectionError, TimeoutError)):
            s.recv(2)
        s.close()

    def test_replayed_frame_closes_session(self):
        self.enroll()
        s = self._raw_session()
        sent = []
        original = s.stream.write
        s.stream.write = lambda data: (sent.append(data), original(data))[1]
        s.send(bytes([wire.PING]))
        s.recv()
        original(sent[-1])              # the same frame again
        with self.assertRaises((ConnectionError, TimeoutError)):
            s.recv(2)
        s.close()

    def test_garbage_handshake(self):
        self.enroll()
        sock = socket.create_connection(("127.0.0.1", self.sim.port))
        sock.sendall(struct.pack("<H", 39) + os.urandom(39))
        sock.settimeout(2)
        self.assertEqual(sock.recv(100), b"")       # closed without a reply
        sock.close()
        with self.connect() as d:                   # still serving
            d.ping()

    # ---- programs ----

    def wait_state(self, d, want, timeout=3.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            s = d.status()
            if s["program_state"] == want:
                return s
            time.sleep(0.1)
        self.fail(f"program state {s['program_state']} ({s['program_error']}), wanted {want}")

    def test_sandbox_contains_abuse(self):
        self.enroll()
        cases = {
            "while true do end": "CPU budget",
            "every(0.1, function() while true do end end)": "CPU budget",
            "every(0.1, function() while true do pcall(function() while true do end end) end end)": "CPU budget",
            "on('start', function() while true do coroutine.resume(coroutine.create("
            "function() while true do end end)) end end)": "CPU budget",
            "every(0.1, function() coroutine.wrap(function() while true do end end)() end)": "CPU budget",
            "local co = coroutine.create(function() while true do for i = 1, 100 do end "
            "coroutine.yield() end end) every(0.1, function() while true do coroutine.resume(co) end end)":
                "CPU budget",
            "local t = {} for i = 1, 1e9 do t[i] = string.rep('x', 1000) .. i end": "memory",
            "local s = string.rep('x', 1 << 30)": "memory",
            "os.execute('true')": "global 'os'",
            "io.open('/etc/passwd')": "global 'io'",
            "load('return 1')()": "global 'load'",
            "require('os')": "global 'require'",
            "string.dump(print)": "field 'dump'",
            "string.gsub(('a'):rep(30), '(a-)*b', '')": "field 'gsub'",
            "local function f() return f() + 1 end f()": "",
            "setmetatable({}, {__gc = function() while true do end end})": "__gc",
            "for i = 1, 100 do every(1, function() end) end": "timers",
        }
        with self.connect() as d:
            for src, expect in cases.items():
                d.load_program(src, "abuse")
                s = self.wait_state(d, "faulted")
                self.assertIn(expect, s["program_error"], src)
            d.ping()

    def test_replaced_params_and_inputs_tables(self):
        self.enroll()
        prog = """
        program { name = "evil", params = { x = {"number", default = 1} },
                  inputs = { y = {"number", default = 0} } }
        params = 5
        inputs = setmetatable({}, {__newindex = function() while true do end end})
        got = 0
        on("input", function(name, v) got = v end)
        on("param", function(name, v) print("param", v) end)
        every(0.2, function() print("got", got) end)
        """
        with self.connect() as d:
            d.load_program(prog, "evil")
            self.wait_state(d, "running")
            d.push(y=3)
            d.set_params(x=2)
            time.sleep(0.6)
            s = d.status()
            self.assertEqual(s["program_state"], "running", s["program_error"])
            logs = [t for _, _, t in d.logs()]
            self.assertTrue(any(t.endswith("got\t3.0") for t in logs), logs[-5:])
            self.assertTrue(any("param\t2.0" in t for t in logs), logs[-5:])

    def test_rejected_upload_keeps_running_program(self):
        self.enroll()
        with self.connect() as d:
            d.load_program("every(1, function() end)", "good")
            self.wait_state(d, "running")
            with self.assertRaises(DeviceError):
                d.load_program("function broken(", "bad")
            with self.assertRaises(DeviceError):
                d.load_program(b"\x1bLua\x54\x00junk", "binary")
            s = d.status()
            self.assertEqual((s["program"], s["program_state"]), ("good", "running"))

    def test_mailboxes_coalesce_and_validate(self):
        self.enroll()
        prog = """
        program { name = "counter", inputs = { n = {"integer", min = 0, max = 1000000},
                                               rate = {"number", min = 0.1, max = 5.3},
                                               mode = {"enum", values = {"a", "b"}},
                                               label = {"string", maxlen = 8} } }
        calls = 0
        on("input", function(name, v) calls = calls + 1 end)
        every(0.5, function() print("calls", calls, inputs.n) end)
        """
        with self.connect() as d:
            d.load_program(prog, "counter")
            self.wait_state(d, "running")
            # Pipeline the pushes, faster than the device's ticks.
            for i in range(200):
                d.session.send(bytes([wire.PUSH]) + wire.mapping({"n": i}))
            for i in range(200):
                d.session.recv()
            d.push(mode="b", label="hi")
            d.push(rate=0.1)                    # exactly the (single-precision) bounds
            d.push(rate=5.3)
            for bad in ({"rate": 0.0999}, {"rate": 5.31}, {"n": -1}, {"n": 1.5}, {"mode": "c"}, {"label": "too long!"}, {"nope": 1}, {"n": "x"}):
                with self.assertRaises(DeviceError):
                    d.push(**bad)
            time.sleep(1.2)
            got = d.inputs()
            self.assertAlmostEqual(got.pop("rate"), 5.3, places=5)
            self.assertEqual(got, {"label": "hi", "mode": "b", "n": 199})
            lines = [t for _, _, t in d.logs() if "calls" in t]
            calls = int(lines[-1].split()[2])
            self.assertLess(calls, 200)        # coalesced: fewer deliveries than pushes
            self.assertTrue(lines[-1].endswith("199"), lines[-3:])

    def test_params_persist_across_reboot(self):
        self.enroll()
        with self.connect() as d:
            d.set_params(off_after_min=45, peak=0.5)
            d.load_program('program{name="p", params={x={"number", default=1}}} '
                           'every(1, function() end)', "p")
            d.set_params(x=7)
        time.sleep(2.5)                         # params are saved after 2 s
        self.sim.stop()
        self.sim.start()
        with self.connect() as d:
            s = d.status()
            self.assertEqual(s["program"], "p")
            self.assertEqual(d.params(), {"x": 7.0})
            d.use_builtin()
            self.assertEqual(d.status()["program"], "sunrise")
            self.assertEqual(d.params()["off_after_min"], 60.0)     # not the old program's
            self.assertEqual(d.settings()["name"], "lamp-test")

    def test_repeated_faults_fall_back_to_builtin(self):
        self.enroll()
        with self.connect() as d:
            d.load_program("error('boom')", "crasher")
            # Backoff 1+2+4+8 s before the fifth fault triggers the fallback.
            deadline = time.monotonic() + 25
            while time.monotonic() < deadline and d.status()["program"] != "sunrise":
                time.sleep(0.5)
            s = d.status()
            self.assertEqual((s["program"], s["program_state"]), ("sunrise", "running"))

    def test_preview_runs_sunrise(self):
        self.enroll()
        with self.connect() as d:
            d.push(level=1.0)
            # 2026-12-20, Boston: civil dawn ~06:40 EST, sunrise ~07:10 EST.
            start = 1797765600000 + 5 * 3600 * 1000 + 50 * 60 * 1000   # 05:50 EST = 10:50 UTC
            d.preview(start, 600.0, 3 * 3600)
            self.assertTrue(d.status()["preview"])
            time.sleep(7)       # ~70 program minutes: past sunrise
            lit = [line for _, _, line in d.logs()]
            self.assertTrue(any("started" in t for t in lit))
            d.preview_stop()
            self.assertFalse(d.status()["preview"])

    def test_sunrise_force_on_preserves_schedule(self):
        from datetime import datetime, timezone

        self.sim.stop()
        self.sim.show = True
        self.sim.start()
        self.enroll()

        def expect_light(on):
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                with open(os.path.join(self.tmp, "sim.log")) as log:
                    frames = re.findall(r" F([\d.]+) O([\d.]+) B([\d.]+)", log.read())
                if frames and (sum(map(float, frames[-1])) > 0.001) == on:
                    return tuple(map(float, frames[-1]))
                time.sleep(0.1)
            self.fail(f"expected light {'on' if on else 'off'}, latest frame: {frames[-1:]}")

        # Boston, 01:00 and 07:30 EST on the same winter morning.
        night = int(datetime(2026, 12, 20, 6, tzinfo=timezone.utc).timestamp() * 1000)
        morning = int(datetime(2026, 12, 20, 12, 30, tzinfo=timezone.utc).timestamp() * 1000)
        with self.connect() as admin, self.connect(self.input) as client:
            admin.preview(night, 20, 3600)
            expect_light(False)
            client.push(force_on=True)
            front, outer, back = expect_light(True)
            self.assertAlmostEqual(outer / front, 0.6, delta=0.05)
            self.assertAlmostEqual(back / front, 1.0, delta=0.05)
            client.push(force_on=False)
            expect_light(False)
            admin.preview(morning, 20, 3600)
            expect_light(True)
            self.assertEqual(client.status()["program_state"], "running")
            self.assertEqual(admin.inputs()["force_on"], False)

    def test_wifi_change_falls_back(self):
        self.enroll()
        with self.connect() as d:
            d.set_wifi("fail-new", "x")
        time.sleep(1.5)
        with self.connect() as d:
            self.assertEqual(d.settings()["ssid"], "TestNet")
            self.assertEqual(d.status()["wifi"], "connected")
            d.set_wifi("OtherNet", "y")
        time.sleep(0.8)
        with self.connect() as d:
            self.assertEqual(d.settings()["ssid"], "OtherNet")

    def test_device_state_on_wifi_retry(self):
        self.enroll()
        with self.connect() as d:
            d.load_program('''
                local function report(s)
                    print("device phase", s.phase, s.wifi, s.provisioned)
                end
                on("start", function() report(device.state()) end)
                on("state", report)
            ''', "state-test")
            d.retry_wifi()
        time.sleep(0.6)
        with self.connect() as d:
            self.assertEqual(d.status()["phase"], "ready")
            self.assertEqual(d.settings()["ssid"], "TestNet")
            lines = [text for _, _, text in d.logs()]
            self.assertTrue(any("device phase\twifi_joining\tjoining\ttrue" in text for text in lines), lines)
            self.assertTrue(any("device phase\tready\tconnected\ttrue" in text for text in lines), lines)

    def test_startup_without_clock(self):
        self.enroll()
        self.sim.stop()
        self.sim.ntp = False
        self.sim.show = True
        self.sim.start()
        time.sleep(0.6)
        with self.connect() as d:
            self.assertEqual(d.status()["phase"], "waiting_time")
            self.assertEqual(d.status()["program_state"], "running")
            d.set_time()
            self.assertEqual(d.status()["phase"], "ready")

    def test_ble_recovery_with_failed_saved_wifi(self):
        self.enroll(ssid=None)
        with self.connect() as d:
            d.set_wifi("fail-network", "pw")
        time.sleep(1.2)
        self.sim.stop()
        self.sim.start()
        time.sleep(1.2)
        with Device.connect("127.0.0.1", self.sim.ble_port, signer=self.admin, known=self.known) as d:
            self.assertFalse(d.settings()["ble_always"])
            self.assertEqual(d.status()["phase"], "wifi_failed")
            self.assertEqual(d.settings()["ssid"], "fail-network")
            d.retry_wifi()
            self.assertEqual(d.status()["phase"], "wifi_joining")

    def test_last_admin_protected(self):
        self.enroll()
        with self.connect() as d:
            with self.assertRaises(DeviceError):
                d.remove_key(self.admin.public)
            with self.assertRaises(DeviceError):
                d.add_key(self.admin.public, "input")
            d.add_key(KeySigner.generate().public, "admin", "spare")
            d.remove_key(self.input.public)
        with self.assertRaises(HandshakeError):
            self.connect(self.input)

    def test_factory_reset_by_power_cycles(self):
        self.enroll()
        time.sleep(3.5)          # this boot counts as stable
        for _ in range(5):
            self.sim.stop()
            self.sim.start()
            time.sleep(0.5)      # each boot lost power within 3 s
        # The fifth unstable boot wiped the configuration.
        d = Device.enroll(TcpStream("127.0.0.1", self.sim.ble_port), KeySigner.generate())
        d.close()


if __name__ == "__main__":
    unittest.main()
