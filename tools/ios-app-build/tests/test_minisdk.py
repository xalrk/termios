"""Tests for lib/minisdk.py: annotations, stub generation, checks and hints."""

import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib"))
import minisdk  # noqa: E402

HEADER = """#define MINISDK_CLASS(lib, version)
MINISDK_CLASS(UIKit, 2.0)
@interface UIWidget : NSObject
- (void)spin MINISDK_IOS(16.0);
@end
@interface UIWidget (Extras)
@end
MINISDK_FUNC(UIKit, 2.0) int UIWidgetCount(void);
MINISDK_DATA(Foundation, 4.0) extern NSString *const NSWidgetKey;
"""


class MiniSdkTests(unittest.TestCase):
    def setUp(self):
        self.sdk = tempfile.mkdtemp()
        os.makedirs(os.path.join(self.sdk, "include", "UIKit"))
        with open(os.path.join(self.sdk, "include", "UIKit", "UIKit.h"), "w") as handle:
            handle.write(HEADER)
        with open(os.path.join(self.sdk, "compiler-runtime.txt"), "w") as handle:
            handle.write("libobjc _objc_msgSend  # sends\nlibc++ __Znwm weak  # new\n")

    def tearDown(self):
        shutil.rmtree(self.sdk)

    def test_reads_annotations(self):
        found = {(d["kind"], d["name"], d["library"]) for d in minisdk.declarations(self.sdk)}
        self.assertEqual(found, {("class", "UIWidget", "UIKit"), ("func", "UIWidgetCount", "UIKit"),
                                 ("data", "NSWidgetKey", "Foundation")})

    def test_writes_stubs_that_check_clean(self):
        self.assertTrue(minisdk.check(self.sdk))  # nothing written yet
        minisdk.write(self.sdk)
        self.assertEqual(minisdk.check(self.sdk), [])
        with open(minisdk.stub_path(self.sdk, "UIKit")) as handle:
            text = handle.read()
        self.assertTrue(text.startswith("--- !tapi-tbd\n"))
        self.assertIn("install-name:    '/System/Library/Frameworks/UIKit.framework/UIKit'", text)
        self.assertIn("objc-classes:    [ UIWidget ]", text)
        self.assertIn("_UIWidgetCount", text)
        with open(minisdk.stub_path(self.sdk, "libc++")) as handle:
            self.assertIn("weak-symbols:    [ __Znwm ]", handle.read())

    def test_check_finds_edits_and_extra_stubs(self):
        minisdk.write(self.sdk)
        path = minisdk.stub_path(self.sdk, "Foundation")
        with open(path, "a") as handle:
            handle.write("# edited\n")
        extra = minisdk.stub_path(self.sdk, "Stray")
        os.makedirs(os.path.dirname(extra))
        open(extra, "w").close()
        problems = "\n".join(minisdk.check(self.sdk))
        self.assertIn("Foundation.tbd: does not match", problems)
        self.assertIn("Stray.tbd: no declaration names this library", problems)

    def test_unannotated_class_is_an_error(self):
        with open(os.path.join(self.sdk, "include", "UIKit", "UIKit.h"), "a") as handle:
            handle.write("@interface UIBare : NSObject\n@end\n")
        with self.assertRaises(minisdk.SdkError):
            minisdk.declarations(self.sdk)

    def test_hints(self):
        log = "\n".join([
            "main.m:3:5: error: no visible @interface for 'UIWidget' declares the selector 'wobble'",
            "main.m:4:5: error: 'spin' is only available on iOS 16.0 or newer [-Werror,-Wunguarded-availability]",
            "ld64.lld: error: undefined symbol: _OBJC_CLASS_$_UIGizmo",
            "ld64.lld: error: undefined symbol: _OBJC_CLASS_$_UIWidget",
            "ld64.lld: error: undefined symbol: _objc_fancyNew",
        ])
        text = "\n".join(minisdk.hints(log, self.sdk))
        self.assertIn("declare the method 'wobble' of UIWidget in sdk/include/UIKit/UIKit.h", text)
        self.assertIn("raise MIN_IOS", text)
        self.assertIn("class UIGizmo is used but not declared", text)
        self.assertIn("UIWidget is declared for UIKit", text)
        self.assertIn("sdk/compiler-runtime.txt", text)

    def test_real_sdk_is_consistent(self):
        self.assertEqual(minisdk.check(minisdk.DEFAULT_SDK), [])


if __name__ == "__main__":
    unittest.main()
