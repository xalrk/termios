"""Tests for lib/make_ipa.py."""

import os
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib"))
import make_ipa  # noqa: E402


def make_payload(root):
    app = os.path.join(root, "Payload", "Hello.app")
    os.makedirs(app)
    with open(os.path.join(app, "Hello"), "wb") as handle:
        handle.write(b"\xcf\xfa\xed\xfe" + b"\0" * 60)
    os.chmod(os.path.join(app, "Hello"), 0o755)
    with open(os.path.join(app, "Info.plist"), "w") as handle:
        handle.write("<plist/>")
    os.chmod(os.path.join(app, "Info.plist"), 0o644)
    return os.path.join(root, "Payload")


class MakeIpaTests(unittest.TestCase):
    def test_layout_and_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "Hello.ipa")
            make_ipa.make_ipa(make_payload(tmp), out)
            with zipfile.ZipFile(out) as archive:
                names = archive.namelist()
                self.assertEqual(names, ["Payload/Hello.app/", "Payload/Hello.app/Hello",
                                         "Payload/Hello.app/Info.plist"])
                modes = {i.filename: (i.external_attr >> 16) & 0o777 for i in archive.infolist()}
                self.assertEqual(modes["Payload/Hello.app/Hello"], 0o755)
                self.assertEqual(modes["Payload/Hello.app/Info.plist"], 0o644)
                self.assertEqual(archive.read("Payload/Hello.app/Info.plist"), b"<plist/>")

    def test_output_is_reproducible(self):
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(tmp)
            first, second = os.path.join(tmp, "a.ipa"), os.path.join(tmp, "b.ipa")
            make_ipa.make_ipa(payload, first)
            os.utime(os.path.join(payload, "Hello.app", "Hello"), (1, 1))
            make_ipa.make_ipa(payload, second)
            with open(first, "rb") as a, open(second, "rb") as b:
                self.assertEqual(a.read(), b.read())

    def test_rejects_symlinks_and_wrong_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(tmp)
            os.symlink("Hello", os.path.join(payload, "Hello.app", "link"))
            with self.assertRaises(ValueError):
                make_ipa.make_ipa(payload, os.path.join(tmp, "x.ipa"))
            with self.assertRaises(ValueError):
                make_ipa.make_ipa(os.path.join(payload, "Hello.app"), os.path.join(tmp, "y.ipa"))


if __name__ == "__main__":
    unittest.main()
