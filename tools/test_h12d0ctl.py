"""Unit tests for the h12d0ctl client pieces that don't need a device."""

import os
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from h12d0ctl import sshkeys, sun, tzposix, wire  # noqa: E402
from h12d0ctl.cli import parse_value  # noqa: E402


class WireTest(unittest.TestCase):
    def test_values_round_trip(self):
        values = {"a": None, "b": True, "c": False, "d": -5, "e": 2.5, "f": "héllo", "g": 1 << 40}
        r = wire.Reader(wire.mapping(values))
        self.assertEqual(r.mapping(), values)
        self.assertEqual(r.left(), 0)

    def test_truncated(self):
        with self.assertRaises(ValueError):
            wire.Reader(wire.mapping({"x": "long string"})[:-3]).mapping()

    def test_cli_values(self):
        self.assertEqual([parse_value(s) for s in ("true", "off", "nil", "12", "0x10", "1.5", "x")],
                         [True, False, None, 12, 16, 1.5, "x"])


class SshKeysTest(unittest.TestCase):
    def test_parse_and_fingerprint_match_ssh_keygen(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, sshkeys.ADMIN_KEY)
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", sshkeys.ADMIN_KEY_LABEL, "-f", path], check=True)
            pub, comment = sshkeys.load_public(path + ".pub")
            self.assertEqual((len(pub), comment), (32, sshkeys.ADMIN_KEY_LABEL))
            out = subprocess.run(["ssh-keygen", "-lf", path + ".pub"], check=True, capture_output=True, text=True)
            self.assertIn(sshkeys.fingerprint(pub), out.stdout)
            with open(path + ".pub") as f:
                self.assertEqual(sshkeys.format_public(pub, sshkeys.ADMIN_KEY_LABEL), f.read().strip())
            with patch.object(sshkeys, "CONFIG_DIR", d):
                signer = sshkeys.load_signer()
                with self.assertRaisesRegex(sshkeys.LampKeyError, sshkeys.HOMEAPP_KEY):
                    sshkeys.load_signer(homeapp=True)
            self.assertEqual(signer.public, pub)
            from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
            Ed25519PublicKey.from_public_bytes(pub).verify(signer.sign(b"msg"), b"msg")
            with open(path + ".pub", "w") as f:
                f.write(sshkeys.format_public(sshkeys.KeySigner.generate().public, sshkeys.ADMIN_KEY_LABEL))
            with patch.object(sshkeys, "CONFIG_DIR", d):
                with self.assertRaisesRegex(sshkeys.LampKeyError, "does not match"):
                    sshkeys.load_signer()

    def test_signer_does_not_search_other_key_files(self):
        with tempfile.TemporaryDirectory() as d, patch.object(sshkeys, "CONFIG_DIR", d):
            path = os.path.join(d, "other_key")
            with open(path, "w") as f:
                f.write("unrelated file")
            with self.assertRaisesRegex(sshkeys.LampKeyError, "missing dedicated lamp key"):
                sshkeys.load_signer()
            path_pub = os.path.join(d, sshkeys.ADMIN_KEY + ".pub")
            with open(path_pub, "w") as f:
                f.write(sshkeys.format_public(sshkeys.KeySigner.generate().public, sshkeys.ADMIN_KEY_LABEL))
            os.symlink(path, os.path.join(d, sshkeys.ADMIN_KEY))
            with self.assertRaisesRegex(sshkeys.LampKeyError, "cannot open dedicated lamp key"):
                sshkeys.load_signer()

    def test_rejects_ssh_config_directory_through_symlink(self):
        with tempfile.TemporaryDirectory() as d:
            ssh_dir = os.path.join(d, ".ssh")
            os.mkdir(ssh_dir)
            alias = os.path.join(d, "lamp-config")
            os.symlink(ssh_dir, alias)
            for config in (ssh_dir, alias):
                with patch.object(sshkeys, "CONFIG_DIR", config), patch.object(sshkeys, "_open_key") as opener:
                    with self.assertRaisesRegex(sshkeys.LampKeyError, "outside SSH directories"):
                        sshkeys.load_signer()
                    with self.assertRaisesRegex(sshkeys.LampKeyError, "outside SSH directories"):
                        sshkeys.load_public(os.path.join(config, "example.pub"))
                    with self.assertRaisesRegex(sshkeys.LampKeyError, "outside SSH directories"):
                        sshkeys.KnownDevices()
                    opener.assert_not_called()

    def test_rejects_renamed_login_key_before_opening_private_file(self):
        with tempfile.TemporaryDirectory() as d, patch.object(sshkeys, "CONFIG_DIR", d):
            path = os.path.join(d, sshkeys.ADMIN_KEY)
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "personal-test", "-f", path],
                           check=True)
            with patch.object(sshkeys, "_open_key", wraps=sshkeys._open_key) as opener:
                with self.assertRaisesRegex(sshkeys.LampKeyError, "missing a dedicated lamp key label"):
                    sshkeys.load_signer()
                self.assertEqual([str(call.args[0]) for call in opener.call_args_list], [os.path.realpath(path + ".pub")])

    def test_rejects_rsa(self):
        with self.assertRaises(ValueError):
            sshkeys.parse_public("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQ== x")

    def test_known_devices(self):
        with tempfile.TemporaryDirectory() as d:
            k = sshkeys.KnownDevices(os.path.join(d, "sub", "known"))
            k.add("lamp", b"\x02" * 32)
            k2 = sshkeys.KnownDevices(k.path)
            self.assertEqual(k2.name_of(b"\x02" * 32), "lamp")


class TzTest(unittest.TestCase):
    def test_posix_footer(self):
        self.assertEqual(tzposix.posix_tz("America/New_York"), "EST5EDT,M3.2.0,M11.1.0")
        self.assertEqual(tzposix.posix_tz("Etc/UTC"), "UTC0")
        self.assertIsNone(tzposix.posix_tz("Not/AZone"))


class SunTest(unittest.TestCase):
    def test_london(self):
        # Published times: 21 June 2026 sunrise 04:43 BST, sunset 21:21 BST; 1 Jan sunrise 08:06 GMT.
        june = sun.crossing(51.5074, -0.1278, 1782043200000)
        self.assertAlmostEqual(june / 60000 % 1440, 3 * 60 + 43, delta=2)
        set_ = sun.crossing(51.5074, -0.1278, 1782043200000, rising=False)
        self.assertAlmostEqual(set_ / 60000 % 1440, 20 * 60 + 21, delta=2)
        jan = sun.crossing(51.5074, -0.1278, 1767268800000)
        self.assertAlmostEqual(jan / 60000 % 1440, 8 * 60 + 6, delta=2)

    def test_polar_night(self):
        self.assertIsNone(sun.crossing(78.2, 15.6, 1797854400000))     # Svalbard, December


if __name__ == "__main__":
    unittest.main()
