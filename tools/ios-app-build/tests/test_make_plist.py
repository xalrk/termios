"""Tests for lib/make_plist.py."""

import os
import plistlib
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib"))
import make_plist  # noqa: E402


class InfoPlistTests(unittest.TestCase):
    def test_device_plist(self):
        info = make_plist.info_plist("Hello", "dev.example.hello")
        self.assertEqual(info["CFBundleExecutable"], "Hello")
        self.assertEqual(info["CFBundleIdentifier"], "dev.example.hello")
        self.assertEqual(info["CFBundleSupportedPlatforms"], ["iPhoneOS"])
        self.assertEqual(info["MinimumOSVersion"], "15.0")
        self.assertEqual(info["UILaunchScreen"], {})
        self.assertNotIn("UIMainStoryboardFile", info)

    def test_simulator_plist(self):
        info = make_plist.info_plist("Hello", "dev.example.hello", platform="simulator")
        self.assertEqual(info["CFBundleSupportedPlatforms"], ["iPhoneSimulator"])

    def test_rejects_bad_values(self):
        for kwargs in ({"name": "Hello World", "bundle_id": "dev.example.a"},
                       {"name": "../x", "bundle_id": "dev.example.a"},
                       {"name": "Hello", "bundle_id": "nodots"},
                       {"name": "Hello", "bundle_id": "dev.example.a", "min_ios": "15.x"},
                       {"name": "Hello", "bundle_id": "dev.example.a", "platform": "mac"}):
            with self.assertRaises(ValueError):
                make_plist.info_plist(**kwargs)

    def test_main_writes_readable_xml(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "Info.plist")
            status = make_plist.main(["--name", "Lists", "--bundle-id", "dev.example.lists",
                                      "--version", "1.2", "--build", "7", "--platform", "simulator", out])
            self.assertEqual(status, 0)
            with open(out, "rb") as handle:
                raw = handle.read()
            self.assertTrue(raw.startswith(b"<?xml"))
            info = plistlib.loads(raw)
            self.assertEqual(info["CFBundleShortVersionString"], "1.2")
            self.assertEqual(info["CFBundleVersion"], "7")

    def test_main_reports_bad_input(self):
        with tempfile.TemporaryDirectory() as tmp:
            saved, sys.stderr = sys.stderr, open(os.devnull, "w")
            try:
                status = make_plist.main(["--name", "Bad Name", "--bundle-id", "dev.example.a",
                                          os.path.join(tmp, "Info.plist")])
            finally:
                sys.stderr.close()
                sys.stderr = saved
            self.assertEqual(status, 2)


if __name__ == "__main__":
    unittest.main()
