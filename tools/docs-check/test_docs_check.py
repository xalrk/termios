"""Tests for docs_check.py. The style cases are those of scripts/check-docs-style.test.ts."""

import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import docs_check  # noqa: E402


def rules(text):
    return {hit[1] for hit in docs_check.inspect(text)}


class StyleTests(unittest.TestCase):
    def test_jargon_without_rejecting_technical_instructions(self):
        self.assertIn("internal jargon", rules("This tranche completes the source ledger and acceptance gates."))
        self.assertEqual(docs_check.inspect(
            "Build the app, verify its signature and test typing on the iPhone.\n"
            "Use `jit_layout_read` to inspect the runtime configuration."), [])

    def test_filler_contrast_and_generic_headings(self):
        found = rules("## Overview\nIt is worth noting that this is seamless.\nThis is not a cache; it is the database.\n"
                      "We do not claim a speedup.\nThe work remains pending.")
        for rule in ("generic heading", "filler", "manufactured contrast", "editorial claim", "passive status"):
            self.assertIn(rule, found)

    def test_code_quotations_and_tables_are_skipped(self):
        self.assertEqual(docs_check.inspect(
            "The iOS app uses gadgets. Apple AOT device tests have not run.\nUse `--summary` for output.\n"
            "```sh\necho \"honestly seamless\"\n```\n> It is worth noting a quoted source.\n| Historical | seamless |"), [])


class AnchorTests(unittest.TestCase):
    def test_slugs_follow_github(self):
        self.assertEqual(docs_check.slug("termios open, xdg-open"), "termios-open-xdg-open")
        self.assertEqual(docs_check.slug("`mount -t ios`"), "mount--t-ios")
        self.assertEqual(docs_check.slug("Continued processing (iOS 26 and later)"),
                         "continued-processing-ios-26-and-later")

    def test_repeated_headings_are_numbered(self):
        with tempfile.NamedTemporaryFile("w", suffix=".md", delete=False) as handle:
            handle.write("# A\n## Notes\n```\n## Not a heading\n```\n## Notes\n")
        try:
            self.assertEqual(docs_check.anchors_of(handle.name), {"a", "notes", "notes-1"})
        finally:
            os.unlink(handle.name)


class CommandTests(unittest.TestCase):
    def test_command_pattern(self):
        found = lambda text: [m.group(1) for m in docs_check.COMMAND.finditer(text)]
        self.assertEqual(found("termios keepalive on"), ["keepalive"])
        self.assertEqual(found("/usr/local/bin/termios selftest"), [])
        self.assertEqual(found("termios-keepalive on"), [])
        self.assertEqual(found("man termios"), [])

    def test_table_is_read(self):
        names, extra = docs_check.dispatcher_subcommands()
        self.assertIn("info", names)
        self.assertEqual(extra, {"selftest", "doctor", "help", "diff", "dev", "sessions"})

    def test_programs_are_found(self):
        programs = docs_check.program_subcommands()
        for name in ("busy", "wake-lock", "wake-unlock", "setup", "remote", "mcp", "jit", "bus", "ssh-agent"):
            self.assertIn(name, programs)
        self.assertNotIn("args", programs)


if __name__ == "__main__":
    unittest.main()
