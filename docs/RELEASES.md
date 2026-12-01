# Versioning and releases

No Termios release has been published yet: the repository has no release tags
and no GitHub releases. The only builds are the workflow artifacts of the
`IPA build` workflow (`Termios.ipa` and `Termios-probe.ipa`, described in the
[README](../README.md)), and nothing has been checked on a physical device.

## Version numbers

| Value | Form | Where it comes from |
|---|---|---|
| Release version | `YEAR.MONTH.N`, for example `2026.12.0` | Chosen by the release workflow, or given when it is started. |
| Build number | `<upstream build>.<run>`, for example `828.5` | The upstream build number and the number of the workflow run. |
| Release tag | `termios-v<version>` | Created when a release is published. |

Each release must have a higher version than every earlier one: SideStore and
AltStore use the version to recognise an update. Without a requested version
the workflow takes the current month and one above the highest release of that
month.

`MARKETING_VERSION` in `app/AppARM64.xcconfig` (2.6.1) and the
`CURRENT_PROJECT_VERSION` entries in `iSH.xcodeproj/project.pbxproj` (828) are
the ios-linuxkit version this fork tracks. The release workflow does not change
these files; it passes the release version and build number to `xcodebuild` for
the release package only. Tags of the form `v2.6.1` belong to ios-linuxkit, the
upstream project, and are not Termios releases.

## Release workflow

`.github/workflows/release.yml` (**Release**) runs only when started from the
Actions tab. Its inputs:

| Input | Default | Effect |
|---|---|---|
| `version` | empty | The release version; empty picks the next free version for the month. |
| `publish` | off | Create the GitHub release and update the source catalogue. |
| `prerelease` | off | Mark the release as a prerelease and leave the source catalogue unchanged. |

Every run tests `tools/release`, plans the version, builds the app for a device
with the bundle identifier `dev.termios.app`, packages `Termios-<version>.ipa`
signed ad hoc with the app-group entitlement, and checks the package. It then
writes the release notes and the AltStore/SideStore source catalogue
(`apps.json`, from `tools/release/source-template.json`). Without `publish`
these are uploaded as workflow artifacts and nothing else changes.

With `publish` on, the run is refused unless it was started from the `dev`
branch. It creates the release under the tag `termios-v<version>` with the
package as its one asset, checks the published download against the package,
and, for a full release, commits the new `apps.json` to the `source` branch.
[Installing](INSTALLING.md) describes the packages and the source from the
user's side.

The **Release tools** workflow (`.github/workflows/release-tools.yml`) runs the
unit tests of `tools/release` on pushes that change it.

## Before publishing

Nothing in the tree checks a package on a device. Before the first release, the
signed app needs a check on a physical device: startup, terminal input and
scrolling, repeated workloads, background and resume, an update over an earlier
install, and memory use. A successful build alone is insufficient.

The inherited Fastlane configuration in `fastlane/` targets upstream iSH and is
not used by any workflow.
