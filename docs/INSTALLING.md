# Installing

No Termios release has been published yet, and checks on a physical device have only begun (one iPhone: install, start-up and the self-test). This guide describes release packages and the update source as they will work once the first release is out; until then the links below return "not found" and the only builds are the workflow artifacts described in the [README](../README.md): `Termios.ipa` and `Termios-probe.ipa`, which the `IPA build` workflow makes on pushes to the `integration` and `master` branches that change the app, and when it is started from the Actions tab. Releases will be published from `master` ([Releases](RELEASES.md)).

Termios is installed by sideloading: SideStore or AltStore signs the package with the Apple ID of the person installing it and installs it on the device. Both run on the phone, so no computer is needed after the installer itself is set up.

## Requirements

- iOS or iPadOS 15.0 or later.
- [SideStore](https://sidestore.io/) (including the SideStore built into LiveContainer) or [AltStore](https://altstore.io/), set up and working with an Apple ID.
- One free app slot: an Apple ID without a paid developer membership can have three sideloaded apps active at once, and SideStore or AltStore uses one of them.

## Release packages

Each release on the [releases page](https://github.com/xalrk/termios/releases) has one asset, `Termios-<version>.ipa`, and release notes listing the changes, the package size and its SHA-256 checksum.

Versions have the form `YEAR.MONTH.N`, for example `2026.12.0` for the first release of December 2026. Each release has a higher version than the one before, which is how SideStore and AltStore recognise an update. The build number has the form `<upstream build>.<run>` and identifies the workflow run that produced the package. Releases are tagged `termios-v<version>`; tags of the form `v2.6.1` belong to ios-linuxkit, the upstream project.

## Install from a release

1. Open the release on the phone and download `Termios-<version>.ipa` to Files.
2. In SideStore or AltStore, open **My Apps**, tap **+** and choose the downloaded file.
3. Sign in with the Apple ID if asked, and wait for the installation to finish.

The installer can also download the package itself. With SideStore, open a link of this form in Safari:

```text
sidestore://install?url=https://github.com/xalrk/termios/releases/download/termios-v<version>/Termios-<version>.ipa
```

AltStore accepts the same link with `altstore://` in place of `sidestore://`.

A package installed this way does not receive updates. Add the source, described next, and install from it instead.

## Add the source for updates

The source is a catalogue in the format that SideStore and AltStore read. It lists the current release and recent earlier ones:

```text
https://raw.githubusercontent.com/xalrk/termios/source/apps.json
```

1. In SideStore or AltStore, open **Sources**, tap **+** and paste the address above.
2. Open the Termios source and install Termios from it.

Opening `sidestore://source?url=https://raw.githubusercontent.com/xalrk/termios/source/apps.json` in Safari adds the source in one step; AltStore accepts the same link with `altstore://`.

When a release with a higher version appears, Termios is listed under **Updates** in **My Apps**. Updating replaces the app and keeps its files, because the update has the same bundle identifier as the installed app. GitHub serves the catalogue with a cache lifetime of five minutes, so a new release can take that long to appear.

SideStore identifies a source by its address. Add the source with exactly the address above; another address for the same file counts as a different source.

Prereleases are published on the releases page only. The source lists full releases.

## Free Apple ID limits

Apple limits apps signed with an Apple ID that has no paid developer membership:

- The signature lasts seven days. SideStore and AltStore refresh it before it expires; if a refresh is missed, Termios stops opening until it is refreshed, and its files are kept. Termios shows the expiry date at the bottom of its Settings, under the version, and posts one notification two days before it when notifications are already allowed.
- Three sideloaded apps can be active at a time, including SideStore or AltStore.
- Ten App IDs can be registered in seven days. Termios uses one App ID and one app group.

A paid membership extends the signature to one year and removes the three-app limit.

## Signing

Release packages are signed ad hoc: the signature carries the app-group entitlement `group.io.github.xalrk.termios` and no Apple certificate, so iOS does not install the package as it is. SideStore and AltStore replace the signature with one made for the installing Apple ID. They usually add the team identifier to the bundle identifier and the app group, for example `io.github.xalrk.termios.ABCDE12345` and `group.io.github.xalrk.termios.ABCDE12345`. Termios reads its app group from its own entitlements at startup, so the renamed group works without changes.

Each release declares the entitlements and privacy usage descriptions of its package in the source. AltStore refuses a package that uses a permission the source does not declare.

## Verify the checksum

The release notes and the source list the SHA-256 checksum and size of the package. When installing from the source, SideStore checks the downloaded package against both and AltStore checks the checksum; either stops if a value differs.

To check a downloaded package by hand, compute its checksum with any SHA-256 tool and compare it with the value in the release notes:

```sh
shasum -a 256 Termios-<version>.ipa
```

On Linux, `sha256sum Termios-<version>.ipa` prints the same value.

## Build from source

The [README](../README.md) describes building the package with GitHub Actions or Xcode. [Releases](RELEASES.md) describes version numbers and the release workflow.
