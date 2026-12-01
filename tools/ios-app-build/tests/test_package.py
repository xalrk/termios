"""Tests for lib/package.py."""

import os
import plistlib
import sys
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib"))
sys.path.insert(0, HERE)
import package  # noqa: E402
import test_macho_check  # noqa: E402


class PackageTests(unittest.TestCase):
    def run_package(self, tmp, *extra):
        exe = os.path.join(tmp, "exe")
        with open(exe, "wb") as handle:
            handle.write(test_macho_check.build())
        saved = sys.stdout
        sys.stdout = open(os.devnull, "w")
        try:
            return package.main(["--name", "Demo", "--bundle-id", "dev.example.demo", "--executable", exe,
                                 "--payload", os.path.join(tmp, "Payload"), "--ipa", os.path.join(tmp, "Demo.ipa"),
                                 *extra])
        finally:
            sys.stdout.close()
            sys.stdout = saved

    def test_web_app_bundle(self):
        with tempfile.TemporaryDirectory() as tmp:
            web = os.path.join(tmp, "www")
            os.makedirs(web)
            with open(os.path.join(web, "index.html"), "w") as handle:
                handle.write("<p>hi</p>")
            icon = os.path.join(tmp, "icon.png")
            with open(icon, "wb") as handle:
                handle.write(b"\x89PNG\r\n\x1a\n" + b"\0" * 16)
            extra = os.path.join(tmp, "info.plist")
            with open(extra, "wb") as handle:
                plistlib.dump({"NSAppTransportSecurity": {"NSAllowsLocalNetworking": True}}, handle)
            status = self.run_package(tmp, "--web-root", web, "--allow-host", "API.example.com", "--icon", icon,
                                      "--orientation", "portrait", "--info-extra", extra, "--edge-to-edge", "1")
            self.assertEqual(status, 0)
            with zipfile.ZipFile(os.path.join(tmp, "Demo.ipa")) as archive:
                names = archive.namelist()
                info = plistlib.loads(archive.read("Payload/Demo.app/Info.plist"))
            self.assertIn("Payload/Demo.app/www/index.html", names)
            self.assertIn("Payload/Demo.app/AppIcon60x60@3x.png", names)
            self.assertEqual(info["TermiosWebAppAllowedHosts"], ["api.example.com"])
            self.assertTrue(info["TermiosWebAppEdgeToEdge"])
            self.assertEqual(info["UISupportedInterfaceOrientations"], ["UIInterfaceOrientationPortrait"])
            self.assertTrue(info["NSAppTransportSecurity"]["NSAllowsLocalNetworking"])

    def test_rejects_icon_that_is_not_png(self):
        with tempfile.TemporaryDirectory() as tmp:
            icon = os.path.join(tmp, "icon.png")
            with open(icon, "w") as handle:
                handle.write("not a png")
            saved = sys.stderr
            sys.stderr = open(os.devnull, "w")
            try:
                self.assertEqual(self.run_package(tmp, "--icon", icon), 1)
            finally:
                sys.stderr.close()
                sys.stderr = saved


if __name__ == "__main__":
    unittest.main()
