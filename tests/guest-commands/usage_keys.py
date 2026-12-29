#!/usr/bin/env python3
"""Checks the privacy usage texts (NS...UsageDescription) of every app plist
against the code: each key has code that can show its prompt, and each API
below that needs a key has it in app/Info.plist (iOS ends an app that asks
without one).

    python3 -I tests/guest-commands/usage_keys.py [PROJECT-DIRECTORY]
"""
import pathlib
import plistlib
import re
import sys

# Key -> the calls or classes that make iOS read it. The local network has no
# single API: any connection of a guest program to the network can trigger
# its prompt, so the key is always needed.
NEEDS = {
    "NSBluetoothAlwaysUsageDescription": r"\bCB(Central|Peripheral)Manager\b",
    "NSCameraUsageDescription":
        r"\bAVCaptureSession\b|UIImagePickerControllerSourceTypeCamera\b|\bVNDocumentCameraViewController\b",
    "NSCalendarsUsageDescription": r"\bEKEventStore\b",
    "NSCalendarsFullAccessUsageDescription": r"\bEKEventStore\b",
    "NSRemindersUsageDescription": r"\bEKEventStore\b",
    "NSRemindersFullAccessUsageDescription": r"\bEKEventStore\b",
    "NSContactsUsageDescription": r"\bCNContactStore\b",
    # The share sheet's Save Image and Save Video.
    "NSPhotoLibraryAddUsageDescription": r"\bUIActivityViewController\b|\bPHPhotoLibrary\b|"
                                         r"\bUIImageWriteToSavedPhotosAlbum\b",
    "NSPhotoLibraryUsageDescription": r"\bPHAsset\b|\bPHPhotoLibrary requestAuthorization",
    "NSFaceIDUsageDescription": r"\bLAContext\b",
    "NSMicrophoneUsageDescription": r"\bAVAudioRecorder\b|\binputNode\b|requestRecordPermission",
    "NSMotionUsageDescription": r"\bCM(Altimeter|Pedometer|MotionActivityManager|HeadphoneMotionManager)\b",
    "NSSpeechRecognitionUsageDescription": r"\bSFSpeechRecognizer\b",
    "NSLocalNetworkUsageDescription": None,
    "NSLocationWhenInUseUsageDescription": r"\bCLLocationManager\b",
    "NSLocationAlwaysAndWhenInUseUsageDescription": r"requestAlwaysAuthorization",
    # Read only before iOS 11, kept for requestAlwaysAuthorization.
    "NSLocationAlwaysUsageDescription": r"requestAlwaysAuthorization",
    "NSAppleMusicUsageDescription": r"\bMPMediaLibrary\b|\bMPMediaQuery\b|\bMPMusicPlayerController\b",
    "NFCReaderUsageDescription": r"\bNFC(NDEF|Tag)ReaderSession\b",
    "NSHealthShareUsageDescription": r"\bHKHealthStore\b",
    "NSHealthUpdateUsageDescription": r"\bHKHealthStore\b",
    "NSHomeKitUsageDescription": r"\bHMHomeManager\b",
    "NSUserTrackingUsageDescription": r"\bATTrackingManager\b",
    "NSNearbyInteractionUsageDescription": r"\bNISession\b",
    "NSFocusStatusUsageDescription": r"\bINFocusStatusCenter\b",
    "NSSiriUsageDescription": r"requestSiriAuthorization",
}
SOURCES = (".m", ".mm", ".c", ".h", ".swift")
SKIP = {"terminal"}  # vendored web front end


def main():
    project = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    app = project / "app"
    text = []
    for path in sorted(app.rglob("*")):
        if path.suffix in SOURCES and SKIP.isdisjoint(path.relative_to(app).parts):
            text.append(path.read_text(encoding="utf-8", errors="replace"))
    code = "\n".join(text)
    failures = []
    main_keys = set()
    for plist in sorted(app.rglob("Info.plist")):
        with plist.open("rb") as handle:
            keys = {key for key in plistlib.load(handle) if re.fullmatch(r"(NS)?\w+UsageDescription", key)}
        if plist == app / "Info.plist":
            main_keys = keys
        for key in sorted(keys):
            if key not in NEEDS:
                failures.append(f"{plist.relative_to(project)}: {key} is not known to this check")
            elif NEEDS[key] is not None and not re.search(NEEDS[key], code):
                failures.append(f"{plist.relative_to(project)}: {key} has no code that asks for it")
    for key, pattern in sorted(NEEDS.items()):
        if (pattern is None or re.search(pattern, code)) and key not in main_keys:
            failures.append(f"app/Info.plist: {key} is missing, and the code asks for it")
    for failure in failures:
        print("FAIL", failure)
    print(f"usage keys: {len(main_keys)} in app/Info.plist, {len(failures)} problems")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
