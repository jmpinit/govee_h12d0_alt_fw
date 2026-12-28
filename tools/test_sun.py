"""firmware/core/sun.c (float trig, as on the device) against h12d0ctl.sun (double) and published times."""

import math
import os
import random
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from h12d0ctl import sun  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def reference_elevation(lat, lon, t):
    decl, eot = sun._sun(t)
    minutes = (t % sun.DAY_MS) / 60000.0
    ha = math.radians((minutes + eot + 4 * lon) / 4 - 180)
    la = math.radians(lat)
    cz = math.sin(la) * math.sin(decl) + math.cos(la) * math.cos(decl) * math.cos(ha)
    return 90 - math.degrees(math.acos(max(-1, min(1, cz))))


@unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
class SunTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, "sun_test")
        subprocess.run(["cc", "-std=gnu11", "-O1", "-I", os.path.join(ROOT, "firmware", "core"), "-o", cls.exe,
                        os.path.join(ROOT, "tools", "sun_test", "sun_test.c"),
                        os.path.join(ROOT, "firmware", "core", "sun.c"), "-lm"], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def run_c(self, cases):
        args = [self.exe]
        for lat, lon, t in cases:
            args += [repr(lat), repr(lon), str(t)]
        out = subprocess.run(args, check=True, capture_output=True, text=True).stdout.split("\n")
        return [tuple(float(x) for x in line.split()) for line in out if line]

    def test_published(self):
        # London 2026-06-21: sunrise 03:43, sunset 20:21 UTC. Sydney 2026-12-21: 18:40 / 09:05 UTC.
        (rise, set_, _, _), = self.run_c([(51.5074, -0.1278, 1782043200000)])
        self.assertAlmostEqual(rise / 60000 % 1440, 3 * 60 + 43, delta=1.5)
        self.assertAlmostEqual(set_ / 60000 % 1440, 20 * 60 + 21, delta=1.5)
        (rise, set_, _, _), = self.run_c([(-33.8688, 151.2093, 1797854400000)])
        self.assertAlmostEqual(rise / 60000 % 1440, 18 * 60 + 40, delta=1.5)
        self.assertAlmostEqual(set_ / 60000 % 1440, 9 * 60 + 5, delta=1.5)

    def test_against_double_reference(self):
        rng = random.Random(7)
        cases = [(rng.uniform(-60, 60), rng.uniform(-180, 180), rng.randrange(1577836800000, 2208988800000))
                 for _ in range(400)]
        for (lat, lon, t), (rise, set_, el, _) in zip(cases, self.run_c(cases)):
            ref_rise = sun.crossing(lat, lon, t, rising=True)
            ref_set = sun.crossing(lat, lon, t, rising=False)
            if ref_rise is not None and rise >= 0:
                self.assertLess(abs(rise - ref_rise), 10000, (lat, lon, t))     # 10 s
            if ref_set is not None and set_ >= 0:
                self.assertLess(abs(set_ - ref_set), 10000, (lat, lon, t))
            self.assertAlmostEqual(el, reference_elevation(lat, lon, t), delta=0.01)


if __name__ == "__main__":
    unittest.main()
