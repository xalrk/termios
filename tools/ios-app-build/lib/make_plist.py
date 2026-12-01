"""Write the Info.plist of a programmatic-UI iOS app. Python standard library only.

Usage:
  make_plist.py --name NAME --bundle-id ID [--version 1.0] [--build 1]
                [--min-ios 15.0] [--platform device|simulator]
                [--orientation all|portrait|landscape] OUT
"""

import argparse
import plistlib
import re
import sys

NAME = re.compile(r"^[A-Za-z][A-Za-z0-9_-]{0,63}$")
BUNDLE_ID = re.compile(r"^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$")
VERSION = re.compile(r"^[0-9]+(\.[0-9]+){0,2}$")
PORTRAIT = "UIInterfaceOrientationPortrait"
UPSIDE_DOWN = "UIInterfaceOrientationPortraitUpsideDown"
LANDSCAPE = ["UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"]
ORIENTATIONS = {
    # iPhone list, iPad list
    "all": ([PORTRAIT] + LANDSCAPE, [PORTRAIT, UPSIDE_DOWN] + LANDSCAPE),
    "portrait": ([PORTRAIT], [PORTRAIT, UPSIDE_DOWN]),
    "landscape": (LANDSCAPE, LANDSCAPE),
}


def info_plist(name, bundle_id, version="1.0", build="1", min_ios="15.0", platform="device", orientation="all"):
    if not NAME.match(name):
        raise ValueError(f"invalid app name: {name!r}")
    if not BUNDLE_ID.match(bundle_id):
        raise ValueError(f"invalid bundle identifier: {bundle_id!r}")
    for label, value in (("version", version), ("build", build), ("minimum iOS version", min_ios)):
        if not VERSION.match(value):
            raise ValueError(f"invalid {label}: {value!r}")
    if platform not in ("device", "simulator"):
        raise ValueError(f"invalid platform: {platform!r}")
    if orientation not in ORIENTATIONS:
        raise ValueError(f"invalid orientation: {orientation!r}")
    iphone, ipad = ORIENTATIONS[orientation]
    return {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleDisplayName": name,
        "CFBundleExecutable": name,
        "CFBundleIdentifier": bundle_id,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": name,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleSupportedPlatforms": ["iPhoneSimulator" if platform == "simulator" else "iPhoneOS"],
        "CFBundleVersion": build,
        "LSRequiresIPhoneOS": True,
        "MinimumOSVersion": min_ios,
        "UIDeviceFamily": [1, 2],
        # An empty launch screen dictionary gives a full-screen launch without a storyboard.
        "UILaunchScreen": {},
        "UIRequiredDeviceCapabilities": ["arm64"],
        "UISupportedInterfaceOrientations": iphone,
        "UISupportedInterfaceOrientations~ipad": ipad,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description="Write an iOS app Info.plist.")
    parser.add_argument("--name", required=True)
    parser.add_argument("--bundle-id", required=True)
    parser.add_argument("--version", default="1.0")
    parser.add_argument("--build", default="1")
    parser.add_argument("--min-ios", default="15.0")
    parser.add_argument("--platform", default="device", choices=["device", "simulator"])
    parser.add_argument("--orientation", default="all", choices=sorted(ORIENTATIONS))
    parser.add_argument("out")
    args = parser.parse_args(argv)
    try:
        info = info_plist(args.name, args.bundle_id, args.version, args.build, args.min_ios, args.platform,
                          args.orientation)
    except ValueError as error:
        print(f"make_plist: {error}", file=sys.stderr)
        return 2
    with open(args.out, "wb") as handle:
        plistlib.dump(info, handle, fmt=plistlib.FMT_XML, sort_keys=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
