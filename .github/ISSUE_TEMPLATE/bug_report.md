---
name: Bug report
about: Something in Termios crashes, hangs or behaves differently from Linux
labels: bug
---

Describe the failure and the smallest command that reproduces it.

## Environment

- Termios version and build, from the bottom of Settings (if you built it yourself, also the output of `git rev-parse HEAD`):
- Device and iOS version, or the Linux host for the command-line runtime:
- How the app was installed (SideStore, AltStore, another sideloading tool, or Xcode):
- Linux system, if you changed it from the one Termios comes with, and the versions of the packages involved (`apk list -I NAME`):
- Environment variables that matter, if any:

## Reproduction

```text
Exact commands
```

## Result

- Exit status:
- Actual output:
- Expected output:

For `Bad system call`, `Illegal instruction`, or `Segmentation fault`, include the relevant guest `dmesg` output. For an iOS crash, attach the symbolicated crash report from **Settings → Privacy & Security → Analytics & Improvements → Analytics Data** when available.

Do not put security vulnerabilities, credentials, or private user data in a public issue. Use the private reporting route in [SECURITY.md](https://github.com/xalrk/termios/blob/master/SECURITY.md).
