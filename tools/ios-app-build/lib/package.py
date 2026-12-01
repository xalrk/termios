"""Assemble an app bundle, check its executable and write the .ipa, in one
Python process (each process start costs about a second under the TermiOS
interpreter). Python standard library only.

Usage:
  package.py --name NAME --bundle-id ID --executable FILE --payload DIR --ipa OUT
             [--version 1.0] [--build 1] [--min-ios 15.0] [--platform device|simulator]
             [--orientation all|portrait|landscape] [--resources DIR] [--info-extra PLIST]
             [--icon PNG] [--web-root DIR] [--edge-to-edge 0|1] [--allow-host HOST]...
"""

import argparse
import os
import plistlib
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import macho_check  # noqa: E402
import make_ipa  # noqa: E402
import make_plist  # noqa: E402

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
# Loose icon files, found through CFBundleIcons without an asset catalog.
ICON_FILES = ["AppIcon60x60@2x.png", "AppIcon60x60@3x.png", "AppIcon76x76@2x~ipad.png"]


def add_icon(app, info, icon):
    with open(icon, "rb") as handle:
        if handle.read(8) != PNG_SIGNATURE:
            raise ValueError(f"icon is not a PNG file: {icon}")
    for name in ICON_FILES:
        shutil.copyfile(icon, os.path.join(app, name))
    info["CFBundleIcons"] = {"CFBundlePrimaryIcon": {"CFBundleIconFiles": ["AppIcon60x60"]}}
    info["CFBundleIcons~ipad"] = {"CFBundlePrimaryIcon": {"CFBundleIconFiles": ["AppIcon60x60", "AppIcon76x76"]}}


def assemble(args):
    if os.path.basename(os.path.normpath(args.payload)) != "Payload":
        raise ValueError("--payload must name a directory called Payload")
    shutil.rmtree(args.payload, ignore_errors=True)
    app = os.path.join(args.payload, args.name + ".app")
    os.makedirs(app)
    if args.resources:
        shutil.copytree(args.resources, app, dirs_exist_ok=True, symlinks=False)
    if args.web_root:
        shutil.copytree(args.web_root, os.path.join(app, "www"), symlinks=False)
    executable = os.path.join(app, args.name)
    shutil.copyfile(args.executable, executable)
    os.chmod(executable, 0o755)

    info = make_plist.info_plist(args.name, args.bundle_id, args.version, args.build, args.min_ios,
                                 args.platform, args.orientation)
    if args.icon:
        add_icon(app, info, args.icon)
    if args.web_root:
        info["TermiOSWebAppAllowedHosts"] = sorted(set(h.lower() for h in args.allow_host))
        info["TermiOSWebAppEdgeToEdge"] = args.edge_to_edge == "1"
    if args.info_extra:
        with open(args.info_extra, "rb") as handle:
            extra = plistlib.load(handle)
        if not isinstance(extra, dict):
            raise ValueError(f"{args.info_extra} must hold a dictionary")
        info.update(extra)
    with open(os.path.join(app, "Info.plist"), "wb") as handle:
        plistlib.dump(info, handle, fmt=plistlib.FMT_XML, sort_keys=True)
    with open(os.path.join(app, "PkgInfo"), "wb") as handle:
        handle.write(b"APPL????")
    return app, executable


def main(argv=None):
    parser = argparse.ArgumentParser(description="Assemble, check and package an iOS app.")
    for name in ("--name", "--bundle-id", "--executable", "--payload", "--ipa"):
        parser.add_argument(name, required=True)
    parser.add_argument("--version", default="1.0")
    parser.add_argument("--build", default="1")
    parser.add_argument("--min-ios", default="15.0")
    parser.add_argument("--platform", default="device", choices=["device", "simulator"])
    parser.add_argument("--orientation", default="all", choices=sorted(make_plist.ORIENTATIONS))
    parser.add_argument("--resources")
    parser.add_argument("--info-extra")
    parser.add_argument("--icon")
    parser.add_argument("--web-root")
    parser.add_argument("--edge-to-edge", default="0", choices=["0", "1"])
    parser.add_argument("--allow-host", action="append", default=[])
    args = parser.parse_args(argv)
    try:
        app, executable = assemble(args)
        info = macho_check.load(executable)
        expected = "ios-simulator" if args.platform == "simulator" else "ios"
        results = macho_check.checks(info, expected)
        failed = [name for name, ok in results.items() if not ok]
        build = info.get("build_version", {})
        print(f"check: {len(results) - len(failed)} of {len(results)} passed; {build.get('platform')} "
              f"{build.get('minos')}, {len(info['imports'])} imports, classes: {', '.join(info['objc_classes'])}")
        for name in failed:
            print(f"check: FAIL {name}", file=sys.stderr)
        if failed:
            return 1
        make_ipa.make_ipa(args.payload, args.ipa)
    except (OSError, ValueError, macho_check.MachOError) as error:
        print(f"package: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
