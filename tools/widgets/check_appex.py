#!/usr/bin/env python3
"""Check the widget extension in built Termios app bundles (docs/WIDGETS.md).

check_appex.py WIDGETS_APP [PLAIN_APP ...]

WIDGETS_APP must hold exactly one extension, PlugIns/TermiosWidgets.appex,
with a valid Info.plist: the WidgetKit extension point, a bundle identifier
under the app's, the app's version and build, and its executable. Every
PLAIN_APP must hold no extension at all. Exits non-zero on the first problem.
"""

import os
import plistlib
import sys

EXTENSION = "TermiosWidgets.appex"
POINT = "com.apple.widgetkit-extension"


def fail(message):
    print(f"::error::{message}")
    sys.exit(1)


def info(bundle):
    path = os.path.join(bundle, "Info.plist")
    try:
        with open(path, "rb") as f:
            data = plistlib.load(f)
    except (OSError, plistlib.InvalidFileException, ValueError) as error:
        fail(f"{path}: {error}")
    if not isinstance(data, dict):
        fail(f"{path}: not a dictionary")
    return data


def extensions(app):
    plugins = os.path.join(app, "PlugIns")
    if not os.path.isdir(plugins):
        return []
    return sorted(name for name in os.listdir(plugins) if name.endswith(".appex"))


def check_widgets(app):
    found = extensions(app)
    if found != [EXTENSION]:
        fail(f"{app}: PlugIns holds {found or 'nothing'}, expected [{EXTENSION!r}]")
    appex = os.path.join(app, "PlugIns", EXTENSION)
    app_info, ext = info(app), info(appex)
    point = ext.get("NSExtension", {}).get("NSExtensionPointIdentifier")
    if point != POINT:
        fail(f"{EXTENSION}: extension point {point!r}, expected {POINT!r}")
    if ext.get("CFBundlePackageType") != "XPC!":
        fail(f"{EXTENSION}: package type {ext.get('CFBundlePackageType')!r}")
    app_id, ext_id = app_info.get("CFBundleIdentifier", ""), ext.get("CFBundleIdentifier", "")
    if not app_id or not ext_id.startswith(app_id + ".") or "." in ext_id[len(app_id) + 1:]:
        fail(f"{EXTENSION}: identifier {ext_id!r} is not directly under {app_id!r}")
    for key in ("CFBundleShortVersionString", "CFBundleVersion"):
        if ext.get(key) != app_info.get(key):
            fail(f"{EXTENSION}: {key} {ext.get(key)!r} differs from the app's {app_info.get(key)!r}")
    executable = ext.get("CFBundleExecutable", "")
    if not executable or not os.path.isfile(os.path.join(appex, executable)):
        fail(f"{EXTENSION}: executable {executable!r} missing")
    if ext.get("MinimumOSVersion") != app_info.get("MinimumOSVersion"):
        fail(f"{EXTENSION}: MinimumOSVersion {ext.get('MinimumOSVersion')!r} differs from the app's")
    if app_info.get("NSSupportsLiveActivities") is not True:
        fail(f"{app}: NSSupportsLiveActivities is not set")
    print(f"{appex}: {ext_id} {ext.get('CFBundleShortVersionString')} ({ext.get('CFBundleVersion')}), "
          f"iOS {ext.get('MinimumOSVersion')}, {POINT}")


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    check_widgets(argv[1])
    for app in argv[2:]:
        found = extensions(app)
        if found:
            fail(f"{app}: holds {found}; this variant must have no extension")
        print(f"{app}: no extension")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
