"""Tests for termios_release. Run with: python3 -I -m unittest discover -s tools/release"""

import datetime
import json
import os
import plistlib
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import termios_release as tr  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = "example/termios"
SHA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
COMMIT = "a" * 40
DATE = "2026-12-01T10:00:00Z"


def load_template():
    with open(os.path.join(HERE, "source-template.json"), encoding="utf-8") as f:
        return json.load(f)


def facts(version="2026.12.0", build="828.5", size=1234, sha=SHA, **extra):
    result = {
        "app": "Termios.app",
        "bundleIdentifier": "io.github.xalrk.termios",
        "version": version,
        "buildVersion": build,
        "minOSVersion": "15.0",
        "size": size,
        "sha256": sha,
        "entitlements": ["com.apple.security.application-groups"],
        "privacy": {"NSLocationWhenInUseUsageDescription": "Location for guest programs."},
        "extensions": 0,
    }
    result.update(extra)
    return result


def generate(version="2026.12.0", previous=None, **kwargs):
    return tr.generate_source(
        load_template(), facts(version=version), previous, repo=REPO,
        tag=tr.tag_for(version), commit=COMMIT, date=DATE,
        description="Changes since v2.6.1:\n• Example", **kwargs)


class VersionTests(unittest.TestCase):
    def test_parse_accepts_three_integers(self):
        self.assertEqual(tr.parse_version("2026.12.3"), (2026, 12, 3))

    def test_parse_rejects_other_forms(self):
        for text in ("2026.12", "2026.12.3.1", "2026.012.3", "v2026.12.3", "2026.12.3-beta", "", None):
            with self.assertRaises(tr.ReleaseError, msg=text):
                tr.parse_version(text)

    def test_ordering_is_numeric(self):
        self.assertGreater(tr.parse_version("2026.12.10"), tr.parse_version("2026.12.9"))
        self.assertGreater(tr.parse_version("2027.1.0"), tr.parse_version("2026.12.99"))

    def test_default_is_first_release_of_month(self):
        version = tr.next_version("", ["v2.6.1", "arm64-openjdk21-prod-20260513-r6"],
                                  datetime.date(2026, 12, 1))
        self.assertEqual(version, "2026.12.0")

    def test_default_counts_up_within_month(self):
        tags = ["termios-v2026.12.0", "termios-v2026.12.1", "termios-v2026.11.4"]
        self.assertEqual(tr.next_version("", tags, datetime.date(2026, 12, 20)), "2026.12.2")

    def test_default_resets_in_new_month(self):
        tags = ["termios-v2026.12.7"]
        self.assertEqual(tr.next_version("", tags, datetime.date(2027, 1, 2)), "2027.1.0")

    def test_requested_version_must_increase(self):
        tags = ["termios-v2026.12.2"]
        self.assertEqual(tr.next_version("2026.12.3", tags, datetime.date(2026, 12, 1)), "2026.12.3")
        for requested in ("2026.12.2", "2026.12.1", "2026.11.9"):
            with self.assertRaises(tr.ReleaseError):
                tr.next_version(requested, tags, datetime.date(2026, 12, 1))

    def test_requested_version_stays_above_upstream_line(self):
        with self.assertRaises(tr.ReleaseError):
            tr.next_version("2.7.0", [], datetime.date(2026, 12, 1))

    def test_clock_behind_latest_release_is_rejected(self):
        with self.assertRaises(tr.ReleaseError):
            tr.next_version("", ["termios-v2027.1.0"], datetime.date(2026, 12, 1))

    def test_unrelated_and_malformed_tags_are_ignored(self):
        tags = ["v9.9.9", "termios-vnext", "termios-v2026.12", "termios-v2026.12.4"]
        self.assertEqual(tr.versions_from_tags(tags), [(2026, 12, 4)])

    def test_build_number(self):
        self.assertEqual(tr.build_number("828", "17"), "828.17")
        for bad in (("828", "0"), ("", "1"), ("828.1", "2"), ("828", "x")):
            with self.assertRaises(tr.ReleaseError):
                tr.build_number(*bad)

    def test_upstream_values(self):
        pbx = "CURRENT_PROJECT_VERSION = 828;\n" * 4
        self.assertEqual(tr.upstream_build_number(pbx), "828")
        with self.assertRaises(tr.ReleaseError):
            tr.upstream_build_number(pbx + "CURRENT_PROJECT_VERSION = 829;\n")
        self.assertEqual(tr.upstream_marketing_version("// x\nMARKETING_VERSION = 2.6.1\n"), "2.6.1")


class UrlTests(unittest.TestCase):
    def test_download_url(self):
        self.assertEqual(
            tr.download_url(REPO, "termios-v2026.12.0", tr.asset_name("2026.12.0")),
            "https://github.com/example/termios/releases/download/termios-v2026.12.0/Termios-2026.12.0.ipa")

    def test_raw_url(self):
        self.assertEqual(tr.raw_url(REPO, "source", "apps.json"),
                         "https://raw.githubusercontent.com/example/termios/source/apps.json")

    def test_template_placeholders_are_filled(self):
        text = json.dumps(generate())
        self.assertNotIn("{repo}", text)
        self.assertNotIn("{commit}", text)
        self.assertIn(f"https://raw.githubusercontent.com/{REPO}/{COMMIT}/docs/icon-256.png", text)


class FactsTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def make_ipa(self):
        path = os.path.join(self.tmp.name, "Termios.ipa")
        info = {
            "CFBundleIdentifier": "io.github.xalrk.termios",
            "CFBundleShortVersionString": "2026.12.0",
            "CFBundleVersion": "828.5",
            "MinimumOSVersion": "15.0",
            "NSCameraUsageDescription": "Camera for guest programs.",
            "NSLocationTemporaryUsageDescriptionDictionary": {"x": "y"},
            "UIRequiresFullScreen": True,
        }
        extension = {"CFBundleIdentifier": "io.github.xalrk.termios.ext",
                     "NSMicrophoneUsageDescription": "Microphone."}
        with zipfile.ZipFile(path, "w") as z:
            z.writestr("Payload/Termios.app/Info.plist", plistlib.dumps(info, fmt=plistlib.FMT_BINARY))
            z.writestr("Payload/Termios.app/Termios", b"\0" * 16)
            z.writestr("Payload/Termios.app/PlugIns/Ext.appex/Info.plist", plistlib.dumps(extension))
            z.writestr("Payload/Termios.app/Frameworks/X.framework/Info.plist",
                       plistlib.dumps({"NSSiriUsageDescription": "not an extension"}))
        return path

    def make_entitlements(self, header=b""):
        path = os.path.join(self.tmp.name, "app.entitlements")
        data = plistlib.dumps({
            "com.apple.security.application-groups": ["group.io.github.xalrk.termios"],
            "application-identifier": "TEAM.io.github.xalrk.termios",
            "get-task-allow": False,
        })
        with open(path, "wb") as f:
            f.write(header + data)
        return path

    def test_reads_package(self):
        ipa = self.make_ipa()
        result = tr.ipa_facts(ipa, [self.make_entitlements()])
        self.assertEqual(result["bundleIdentifier"], "io.github.xalrk.termios")
        self.assertEqual(result["version"], "2026.12.0")
        self.assertEqual(result["buildVersion"], "828.5")
        self.assertEqual(result["minOSVersion"], "15.0")
        self.assertEqual(result["size"], os.path.getsize(ipa))
        self.assertEqual(result["sha256"], tr.sha256_file(ipa))
        self.assertRegex(result["sha256"], tr.SHA256_RE)
        self.assertEqual(result["entitlements"], ["com.apple.security.application-groups"])
        self.assertEqual(result["privacy"], {
            "NSCameraUsageDescription": "Camera for guest programs.",
            "NSLocationTemporaryUsageDescriptionDictionary": tr.DEFAULT_PRIVACY_TEXT,
            "NSMicrophoneUsageDescription": "Microphone.",
        })
        self.assertEqual(result["extensions"], 1)

    def test_signature_blob_header_is_skipped(self):
        path = self.make_entitlements(header=b"\xfa\xde\x71\x71\x00\x00\x01\x00")
        self.assertEqual(tr.read_entitlements([path]), ["com.apple.security.application-groups"])

    def test_debuggable_package_declares_get_task_allow(self):
        path = os.path.join(self.tmp.name, "debug.entitlements")
        with open(path, "wb") as f:
            f.write(plistlib.dumps({"get-task-allow": True}))
        self.assertEqual(tr.read_entitlements([path]), ["get-task-allow"])


class SourceTests(unittest.TestCase):
    def test_schema_fields(self):
        source = generate()
        for key in ("name", "identifier", "subtitle", "description", "iconURL", "website", "tintColor", "apps"):
            self.assertIn(key, source)
        app = source["apps"][0]
        for key in ("name", "bundleIdentifier", "developerName", "subtitle", "localizedDescription",
                    "iconURL", "tintColor", "category", "versions", "appPermissions"):
            self.assertIn(key, app)
        version = app["versions"][0]
        self.assertEqual(version, {
            "version": "2026.12.0",
            "buildVersion": "828.5",
            "date": DATE,
            "localizedDescription": "Changes since v2.6.1:\n• Example",
            "downloadURL": "https://github.com/example/termios/releases/download/termios-v2026.12.0/Termios-2026.12.0.ipa",
            "size": 1234,
            "sha256": SHA,
            "minOSVersion": "15.0",
        })
        self.assertEqual(app["appPermissions"]["entitlements"], ["com.apple.security.application-groups"])
        self.assertIn("NSLocationWhenInUseUsageDescription", app["appPermissions"]["privacy"])

    def test_legacy_fields_mirror_latest(self):
        app = generate()["apps"][0]
        latest = app["versions"][0]
        self.assertEqual(app["version"], latest["version"])
        self.assertEqual(app["versionDate"], latest["date"])
        self.assertEqual(app["downloadURL"], latest["downloadURL"])
        self.assertEqual(app["size"], latest["size"])

    def test_new_version_is_listed_first(self):
        first = generate("2026.12.0")
        second = generate("2026.12.10", previous=first)
        third = tr.generate_source(
            load_template(), facts(version="2027.1.0", build="828.9"), second, repo=REPO,
            tag="termios-v2027.1.0", commit=COMMIT, date=DATE, description="x")
        self.assertEqual([v["version"] for v in third["apps"][0]["versions"]],
                         ["2027.1.0", "2026.12.10", "2026.12.0"])

    def test_history_is_trimmed(self):
        source = None
        for patch in range(5):
            source = generate(f"2026.12.{patch}", previous=source, max_versions=3)
        self.assertEqual([v["version"] for v in source["apps"][0]["versions"]],
                         ["2026.12.4", "2026.12.3", "2026.12.2"])

    def test_republishing_or_going_back_is_rejected(self):
        published = generate("2026.12.5")
        for version in ("2026.12.5", "2026.12.4"):
            with self.assertRaises(tr.ReleaseError):
                generate(version, previous=published)

    def test_bundle_identifier_must_match_template(self):
        with self.assertRaises(tr.ReleaseError):
            tr.generate_source(load_template(), facts(bundleIdentifier="other.app"), None,
                               repo=REPO, tag="t", commit=COMMIT, date=DATE, description="")

    def test_json_is_valid_and_strict(self):
        text = tr.dump_source(generate())
        self.assertTrue(text.endswith("\n"))
        self.assertIn("•", text)

        def reject(constant):
            raise ValueError(constant)

        parsed = json.loads(text, parse_constant=reject)
        self.assertEqual(parsed, generate())

    def test_iso_date(self):
        moment = datetime.datetime(2026, 12, 1, 11, 30, 15, 123456,
                                   tzinfo=datetime.timezone(datetime.timedelta(hours=1)))
        self.assertEqual(tr.iso_date(moment), "2026-12-01T10:30:15Z")


class ValidateTests(unittest.TestCase):
    def test_generated_catalogue_is_valid(self):
        self.assertEqual(tr.validate_source(generate(), facts()), [])

    def test_template_alone_is_incomplete(self):
        problems = tr.validate_source(load_template())
        self.assertTrue(any("versions must be a non-empty list" in p for p in problems))

    def assertProblem(self, source, text, package=None):
        problems = tr.validate_source(source, package)
        self.assertTrue(any(text in p for p in problems), problems)

    def test_detects_bad_values(self):
        cases = [
            ("date", "2026-12-01T10:00:00.5Z", "date"),
            ("date", "1 December 2026", "date"),
            ("downloadURL", "http://example.com/a.ipa", "downloadURL"),
            ("sha256", SHA.upper(), "sha256"),
            ("size", "1234", "size"),
            ("size", 0, "size"),
            ("buildVersion", 828, "buildVersion"),
            ("version", "2026.12", "MAJOR.MINOR.PATCH"),
        ]
        for key, value, text in cases:
            source = generate()
            source["apps"][0]["versions"][0][key] = value
            self.assertProblem(source, text)

    def test_detects_order_and_duplicates(self):
        source = generate("2026.12.1", previous=generate("2026.12.0"))
        versions = source["apps"][0]["versions"]
        versions.reverse()
        self.assertProblem(source, "newest first")
        versions.append(dict(versions[0]))
        self.assertProblem(source, "duplicate version")

    def test_detects_missing_usage_description(self):
        source = generate()
        source["apps"][0]["appPermissions"]["privacy"]["NSCameraUsageDescription"] = None
        self.assertProblem(source, "usage description")

    def test_detects_undeclared_permissions(self):
        source = generate()
        package = facts(entitlements=["com.apple.security.application-groups", "keychain-access-groups"],
                        privacy={"NSCameraUsageDescription": "x"})
        self.assertProblem(source, "undeclared entitlements", package)
        self.assertProblem(source, "undeclared privacy", package)

    def test_detects_package_mismatch(self):
        self.assertProblem(generate(), "latest size", facts(size=99))

    def test_rejects_marketplace_apps(self):
        source = generate()
        source["apps"][0]["marketplaceID"] = "1"
        self.assertProblem(source, "marketplaceID")


class NotesTests(unittest.TestCase):
    def notes(self, subjects):
        return tr.release_notes(
            version="2026.12.0", build="828.5", upstream_version="2.6.1", base_label="v2.6.1",
            subjects=subjects, sha256=SHA, size=1234,
            source_url=tr.raw_url(REPO, "source", "apps.json"),
            install_doc_url="https://github.com/example/termios/blob/termios-v2026.12.0/docs/INSTALLING.md",
            asset="Termios-2026.12.0.ipa")

    def test_contents(self):
        text = self.notes(["Add a thing", "Fix a thing"])
        self.assertIn("Termios 2026.12.0 (build 828.5), based on ios-linuxkit 2.6.1.", text)
        self.assertIn("## Changes since v2.6.1", text)
        self.assertIn("- Add a thing\n- Fix a thing", text)
        self.assertIn(SHA, text)
        self.assertIn("1234 bytes", text)
        self.assertIn("https://raw.githubusercontent.com/example/termios/source/apps.json", text)

    def test_long_history_is_truncated(self):
        text = self.notes([f"Change {i}" for i in range(tr.MAX_NOTE_LINES + 5)])
        self.assertIn("- 5 earlier changes are not listed.", text)
        self.assertNotIn(f"Change {tr.MAX_NOTE_LINES}\n", text)

    def test_source_description(self):
        text = tr.source_description("v2.6.1", [f"C{i}" for i in range(25)])
        self.assertTrue(text.startswith("Changes since v2.6.1:\n• C0"))
        self.assertTrue(text.endswith("• 5 earlier changes are listed in the release notes."))
        self.assertIn("No source changes", tr.source_description("x", []))


class PublishTests(unittest.TestCase):
    def test_first_publish_has_no_parent(self):
        tree, commit = tr.publish_commit_requests(
            files={"apps.json": "b1"}, parent=None, parent_tree=None, message="Publish Termios 2026.12.0")
        self.assertNotIn("base_tree", tree)
        self.assertEqual(tree["tree"], [{"path": "apps.json", "mode": "100644", "type": "blob", "sha": "b1"}])
        self.assertEqual(commit, {"message": "Publish Termios 2026.12.0", "parents": []})

    def test_later_publish_builds_on_parent(self):
        tree, commit = tr.publish_commit_requests(
            files={"apps.json": "b2"}, parent="c1", parent_tree="t1", message="m")
        self.assertEqual(tree["base_tree"], "t1")
        self.assertEqual(commit["parents"], ["c1"])


if __name__ == "__main__":
    unittest.main()
