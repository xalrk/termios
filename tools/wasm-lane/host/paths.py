"""Where the lane's parts live in the repository, for the test host and tests.

The runner page is an app resource (app/JitLane.bundle); the guest front end
is installed into the guest from the root filesystem overlay
(app/RootfsPatch.bundle); the pinned packages are fetched into
tools/wasm-lane/vendor, which serves as TERMIOS_JIT_HOME in the tests.
"""
import os
import sys

HOST = os.path.dirname(os.path.abspath(__file__))
LANE = os.path.dirname(HOST)
REPO = os.path.dirname(os.path.dirname(LANE))
BUNDLE = os.path.join(REPO, "app", "JitLane.bundle")
GUEST = os.path.join(REPO, "app", "RootfsPatch.bundle", "files", "usr", "local")
GUEST_LIB = os.path.join(GUEST, "lib", "termios-jit")
FRONT_END = os.path.join(GUEST, "bin", "termios-jit")
VENDOR = os.path.join(LANE, "vendor")

os.environ.setdefault("TERMIOS_JIT_HOME", LANE)
for directory in (GUEST_LIB, HOST):
    if directory not in sys.path:
        sys.path.insert(0, directory)
