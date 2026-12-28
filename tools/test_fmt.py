"""Build tools/fmt_test against firmware/fmt.c and compare it with the host libc."""

import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


@unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
class FmtTest(unittest.TestCase):
    def test_matches_libc(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = os.path.join(tmp, "fmt_test")
            subprocess.run(["cc", "-std=gnu11", "-O1", "-Wno-format", "-Wno-format-security",
                            "-DFMT_PREFIX=fmt_", "-o", exe,
                            os.path.join(ROOT, "tools", "fmt_test", "fmt_test.c"),
                            os.path.join(ROOT, "firmware", "fmt.c"), "-lm"], check=True)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:])


if __name__ == "__main__":
    unittest.main()
