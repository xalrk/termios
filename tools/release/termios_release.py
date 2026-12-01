#!/usr/bin/env python3
"""Release helpers for Termios builds.

Plans the version and build number of a release, reads the facts of a built
.ipa, writes the AltStore/SideStore source catalogue and the release notes,
checks the catalogue against the rules the installers apply when they parse
it, and publishes the catalogue to a branch of the repository.

Standard library only. Run with ``python3 -I``.
"""

import argparse
import datetime
import hashlib
import json
import os
import plistlib
import re
import subprocess
import sys
import zipfile

TAG_PREFIX = "termios-v"
# Release versions are calendar versions, YEAR.MONTH.N. A major version of at
# least this value keeps them apart from the upstream 2.x line.
MIN_MAJOR = 2026
VERSION_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
BUILD_RE = re.compile(r"^[0-9]+(\.[0-9]+){0,2}$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
TINT_RE = re.compile(r"^#?[0-9A-Fa-f]{6}$")
# Info.plist keys treated as privacy permissions by AltStore and SideStore
# (Regex.privacyPermission: optional "NS", a name, "UsageDescription", any suffix).
PRIVACY_KEY_RE = re.compile(r"^(?:NS)?.+UsageDescription.*$")
# Entitlements the installers ignore when comparing permissions.
IGNORED_ENTITLEMENTS = {
    "application-identifier",
    "com.apple.developer.team-identifier",
}
DEFAULT_PRIVACY_TEXT = "Used by Termios."
MAX_VERSIONS = 10
MAX_NOTE_LINES = 100
MAX_SOURCE_NOTE_LINES = 20


class ReleaseError(Exception):
    pass


# Versions


def parse_version(text):
    match = VERSION_RE.match(text or "")
    if not match:
        raise ReleaseError(f"version {text!r} is not MAJOR.MINOR.PATCH")
    return tuple(int(part) for part in match.groups())


def format_version(parts):
    return ".".join(str(part) for part in parts)


def tag_for(version):
    return TAG_PREFIX + version


def versions_from_tags(tags):
    """Release versions named by tags of the form termios-vX.Y.Z."""
    versions = []
    for tag in tags:
        tag = tag.strip()
        if not tag.startswith(TAG_PREFIX):
            continue
        try:
            versions.append(parse_version(tag[len(TAG_PREFIX):]))
        except ReleaseError:
            continue
    return sorted(versions)


def next_version(requested, existing_tags, today):
    """Return the version for a new release.

    An empty request gives YEAR.MONTH.N, with N one above the highest
    release of that month. A requested version must have a major version of
    at least MIN_MAJOR and be higher than every existing release.
    """
    existing = versions_from_tags(existing_tags)
    latest = existing[-1] if existing else None
    if requested:
        version = parse_version(requested)
        if version[0] < MIN_MAJOR:
            raise ReleaseError(
                f"version {requested} has a major version below {MIN_MAJOR}; "
                "release versions use YEAR.MONTH.N")
    else:
        same_month = [v for v in existing if v[:2] == (today.year, today.month)]
        patch = same_month[-1][2] + 1 if same_month else 0
        version = (today.year, today.month, patch)
    if latest is not None and version <= latest:
        raise ReleaseError(
            f"version {format_version(version)} is not higher than the "
            f"latest release {format_version(latest)}")
    return format_version(version)


def build_number(upstream_build, run_number):
    """CFBundleVersion for a release: <upstream build>.<workflow run number>."""
    upstream_build = str(upstream_build).strip()
    run_number = str(run_number).strip()
    if not re.fullmatch(r"[1-9][0-9]*", upstream_build):
        raise ReleaseError(f"upstream build {upstream_build!r} is not a positive integer")
    if not re.fullmatch(r"[1-9][0-9]*", run_number):
        raise ReleaseError(f"run number {run_number!r} is not a positive integer")
    return f"{upstream_build}.{run_number}"


def upstream_build_number(pbxproj_text):
    values = set(re.findall(r"CURRENT_PROJECT_VERSION = ([^;]+);", pbxproj_text))
    if len(values) != 1:
        raise ReleaseError(f"expected one CURRENT_PROJECT_VERSION value, found {sorted(values)}")
    return values.pop().strip()


def upstream_marketing_version(xcconfig_text):
    match = re.search(r"^MARKETING_VERSION\s*=\s*(\S+)", xcconfig_text, re.M)
    if not match:
        raise ReleaseError("MARKETING_VERSION not found")
    return match.group(1)


# Package facts


def _plist_from_bytes(data):
    """Load a plist, skipping a code-signature blob header if present."""
    for marker in (b"bplist00", b"<?xml", b"<plist"):
        index = data.find(marker)
        if index >= 0:
            return plistlib.loads(data[index:])
    raise ReleaseError("no property list found")


def read_entitlements(paths):
    keys = set()
    for path in paths:
        with open(path, "rb") as f:
            data = f.read()
        if not data.strip():
            continue
        entitlements = _plist_from_bytes(data)
        if not isinstance(entitlements, dict):
            raise ReleaseError(f"{path}: entitlements are not a dictionary")
        for key, value in entitlements.items():
            if key == "get-task-allow" and value is False:
                continue
            keys.add(key)
    return sorted(keys - IGNORED_ENTITLEMENTS)


def privacy_permissions(info_plists):
    permissions = {}
    for info in info_plists:
        for key, value in info.items():
            if not PRIVACY_KEY_RE.match(key):
                continue
            text = value if isinstance(value, str) and value.strip() else DEFAULT_PRIVACY_TEXT
            permissions.setdefault(key, text)
    return dict(sorted(permissions.items()))


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def ipa_facts(ipa_path, entitlement_paths):
    with zipfile.ZipFile(ipa_path) as ipa:
        names = ipa.namelist()
        apps = sorted({n.split("/")[1] for n in names
                       if n.startswith("Payload/") and n.count("/") >= 2
                       and n.split("/")[1].endswith(".app")})
        if len(apps) != 1:
            raise ReleaseError(f"expected one app in Payload/, found {apps}")
        app = apps[0]
        info = plistlib.loads(ipa.read(f"Payload/{app}/Info.plist"))
        extension_re = re.compile(
            rf"^Payload/{re.escape(app)}/(?:PlugIns|Extensions)/[^/]+\.appex/Info\.plist$")
        extensions = [plistlib.loads(ipa.read(n)) for n in names if extension_re.match(n)]
    for key in ("CFBundleIdentifier", "CFBundleShortVersionString", "CFBundleVersion"):
        if not isinstance(info.get(key), str) or not info[key]:
            raise ReleaseError(f"Info.plist has no {key}")
    return {
        "app": app,
        "bundleIdentifier": info["CFBundleIdentifier"],
        "version": info["CFBundleShortVersionString"],
        "buildVersion": info["CFBundleVersion"],
        "minOSVersion": info.get("MinimumOSVersion", ""),
        "size": os.path.getsize(ipa_path),
        "sha256": sha256_file(ipa_path),
        "entitlements": read_entitlements(entitlement_paths),
        "privacy": privacy_permissions([info] + extensions),
        "extensions": len(extensions),
    }


# URLs


def github_url(repo):
    return f"https://github.com/{repo}"


def download_url(repo, tag, asset):
    return f"{github_url(repo)}/releases/download/{tag}/{asset}"


def raw_url(repo, ref, path):
    return f"https://raw.githubusercontent.com/{repo}/{ref}/{path}"


def asset_name(version):
    return f"Termios-{version}.ipa"


# Source catalogue


def iso_date(moment):
    """ISO 8601 date and time in UTC without fractions, as the installers parse it."""
    moment = moment.astimezone(datetime.timezone.utc).replace(microsecond=0)
    return moment.strftime("%Y-%m-%dT%H:%M:%SZ")


def fill_placeholders(value, values):
    """Copy a template, replacing {name} in strings with values[name]."""
    if isinstance(value, dict):
        return {key: fill_placeholders(item, values) for key, item in value.items()}
    if isinstance(value, list):
        return [fill_placeholders(item, values) for item in value]
    if isinstance(value, str):
        for name, replacement in values.items():
            value = value.replace("{" + name + "}", replacement)
    return value


def _version_key(entry):
    return parse_version(entry["version"])


def generate_source(template, facts, previous, *, repo, tag, commit, date,
                    description, max_versions=MAX_VERSIONS):
    """Build the catalogue for a new release.

    template: the static catalogue with one app and no versions.
    facts: the output of ipa_facts for the release package.
    previous: the catalogue currently published, or None.
    """
    source = fill_placeholders(template, {"repo": repo, "commit": commit})
    apps = source.get("apps") or []
    if len(apps) != 1:
        raise ReleaseError("the template must list exactly one app")
    app = apps[0]
    if app.get("bundleIdentifier") != facts["bundleIdentifier"]:
        raise ReleaseError(
            f"package bundle identifier {facts['bundleIdentifier']} does not match "
            f"the template {app.get('bundleIdentifier')}")
    parse_version(facts["version"])

    older = []
    if previous:
        for previous_app in previous.get("apps", []):
            if previous_app.get("bundleIdentifier") == facts["bundleIdentifier"]:
                older = list(previous_app.get("versions", []))
    for entry in older:
        if entry.get("version") == facts["version"]:
            raise ReleaseError(f"version {facts['version']} is already published")
        if _version_key(entry) >= parse_version(facts["version"]):
            raise ReleaseError(
                f"version {facts['version']} is not higher than published {entry['version']}")

    entry = {
        "version": facts["version"],
        "buildVersion": facts["buildVersion"],
        "date": date,
        "localizedDescription": description,
        "downloadURL": download_url(repo, tag, asset_name(facts["version"])),
        "size": facts["size"],
        "sha256": facts["sha256"],
    }
    if facts.get("minOSVersion"):
        entry["minOSVersion"] = facts["minOSVersion"]
    versions = sorted([entry] + older, key=_version_key, reverse=True)[:max_versions]

    app["versions"] = versions
    app["appPermissions"] = {
        "entitlements": facts["entitlements"],
        "privacy": facts["privacy"],
    }
    # Fields read by clients that predate the versions list.
    latest = versions[0]
    app["version"] = latest["version"]
    app["versionDate"] = latest["date"]
    app["versionDescription"] = latest["localizedDescription"]
    app["downloadURL"] = latest["downloadURL"]
    app["size"] = latest["size"]
    return source


def dump_source(source):
    return json.dumps(source, indent=2, ensure_ascii=False) + "\n"


def _is_https_url(value):
    return isinstance(value, str) and re.match(r"^https://[^/\s]+/\S*$", value) is not None


def _is_date(value):
    if not isinstance(value, str):
        return False
    for pattern in ("%Y-%m-%dT%H:%M:%SZ", "%Y-%m-%d"):
        try:
            datetime.datetime.strptime(value, pattern)
            return True
        except ValueError:
            pass
    try:
        parsed = datetime.datetime.fromisoformat(value)
    except ValueError:
        return False
    return parsed.tzinfo is not None and parsed.microsecond == 0 and "." not in value


def validate_source(source, facts=None):
    """Return a list of problems with a catalogue.

    The checks follow SideStore's decoders (Source, StoreApp, AppVersion,
    AppPermissions), FetchSourceOperation.verify and VerifyAppOperation, and
    AltStore's equivalents. An empty list means no problem was found.
    """
    problems = []
    if not isinstance(source, dict):
        return ["the catalogue is not a JSON object"]
    if not isinstance(source.get("name"), str) or not source["name"]:
        problems.append("source: name must be a non-empty string")
    for key in ("iconURL", "headerURL", "website"):
        if key in source and not _is_https_url(source[key]):
            problems.append(f"source: {key} must be an https URL")
    if "tintColor" in source and not TINT_RE.match(str(source["tintColor"])):
        problems.append("source: tintColor must be a hex colour")
    apps = source.get("apps")
    if not isinstance(apps, list) or not apps:
        problems.append("source: apps must be a non-empty list")
        apps = []
    seen = set()
    for index, app in enumerate(apps):
        where = f"apps[{index}]"
        for key in ("name", "bundleIdentifier", "developerName", "localizedDescription"):
            if not isinstance(app.get(key), str) or not app[key]:
                problems.append(f"{where}: {key} must be a non-empty string")
        if app.get("bundleIdentifier") in seen:
            problems.append(f"{where}: duplicate bundleIdentifier")
        seen.add(app.get("bundleIdentifier"))
        if not _is_https_url(app.get("iconURL")):
            problems.append(f"{where}: iconURL must be an https URL")
        if "tintColor" in app and not TINT_RE.match(str(app["tintColor"])):
            problems.append(f"{where}: tintColor must be a hex colour")
        if "marketplaceID" in app:
            problems.append(f"{where}: marketplaceID is rejected by SideStore")
        permissions = app.get("appPermissions")
        if not isinstance(permissions, dict):
            problems.append(f"{where}: appPermissions must be an object")
            permissions = {}
        entitlements = permissions.get("entitlements", [])
        if not isinstance(entitlements, list) or not all(isinstance(e, str) for e in entitlements):
            problems.append(f"{where}: appPermissions.entitlements must be a list of strings")
        privacy = permissions.get("privacy", {})
        if not isinstance(privacy, dict):
            problems.append(f"{where}: appPermissions.privacy must be an object")
            privacy = {}
        for key, value in privacy.items():
            if not isinstance(value, str) or not value:
                problems.append(f"{where}: privacy permission {key} needs a usage description")
        versions = app.get("versions")
        if not isinstance(versions, list) or not versions:
            problems.append(f"{where}: versions must be a non-empty list")
            versions = []
        ids = set()
        parsed = []
        for vindex, version in enumerate(versions):
            vwhere = f"{where}.versions[{vindex}]"
            text = version.get("version")
            try:
                parsed.append(parse_version(text))
            except ReleaseError as error:
                problems.append(f"{vwhere}: {error}")
            build = version.get("buildVersion")
            if not isinstance(build, str) or not BUILD_RE.match(build):
                problems.append(f"{vwhere}: buildVersion must be a string of 1 to 3 integers")
            if (text, build) in ids:
                problems.append(f"{vwhere}: duplicate version and build")
            ids.add((text, build))
            if not _is_date(version.get("date")):
                problems.append(f"{vwhere}: date must be ISO 8601 without fractional seconds")
            if not _is_https_url(version.get("downloadURL")):
                problems.append(f"{vwhere}: downloadURL must be an https URL")
            size = version.get("size")
            if not isinstance(size, int) or isinstance(size, bool) or size <= 0:
                problems.append(f"{vwhere}: size must be a positive integer")
            if "sha256" in version and not SHA256_RE.match(str(version["sha256"])):
                problems.append(f"{vwhere}: sha256 must be 64 lowercase hex digits")
            if "minOSVersion" in version and not re.match(r"^[0-9]+(\.[0-9]+){0,2}$", str(version["minOSVersion"])):
                problems.append(f"{vwhere}: minOSVersion must be a dotted version")
            if "localizedDescription" in version and not isinstance(version["localizedDescription"], str):
                problems.append(f"{vwhere}: localizedDescription must be a string")
        if parsed and parsed != sorted(parsed, reverse=True):
            problems.append(f"{where}: versions must be ordered newest first")
        if facts and app.get("bundleIdentifier") == facts.get("bundleIdentifier") and versions:
            latest = versions[0]
            for key in ("version", "buildVersion", "size", "sha256"):
                if latest.get(key) != facts.get(key):
                    problems.append(f"{where}: latest {key} {latest.get(key)!r} does not match the package {facts.get(key)!r}")
            missing_entitlements = set(facts.get("entitlements", [])) - set(entitlements)
            if missing_entitlements:
                problems.append(f"{where}: undeclared entitlements {sorted(missing_entitlements)}")
            missing_privacy = set(facts.get("privacy", {})) - set(privacy)
            if missing_privacy:
                problems.append(f"{where}: undeclared privacy permissions {sorted(missing_privacy)}")
    return problems


# Release notes


def release_notes(*, version, build, upstream_version, base_label, subjects,
                  sha256, size, source_url, install_doc_url, asset):
    lines = [
        f"Termios {version} (build {build}), based on ios-linuxkit {upstream_version}.",
        "",
        f"## Changes since {base_label}",
        "",
    ]
    shown = subjects[:MAX_NOTE_LINES]
    lines += [f"- {subject}" for subject in shown] or ["- No source changes."]
    if len(subjects) > len(shown):
        lines.append(f"- {len(subjects) - len(shown)} earlier changes are not listed.")
    lines += [
        "",
        "## Install",
        "",
        f"Install `{asset}` with SideStore or AltStore, or add the source "
        f"`{source_url}` to receive updates. "
        f"[Installing]({install_doc_url}) describes both.",
        "",
        "The package is signed ad hoc. The installer signs it again with the "
        "Apple ID that installs it.",
        "",
        f"- SHA-256: `{sha256}`",
        f"- Size: {size} bytes",
        "",
    ]
    return "\n".join(lines)


def source_description(base_label, subjects):
    shown = subjects[:MAX_SOURCE_NOTE_LINES]
    lines = [f"Changes since {base_label}:"] + [f"• {s}" for s in shown]
    if len(subjects) > len(shown):
        lines.append(f"• {len(subjects) - len(shown)} earlier changes are listed in the release notes.")
    if not subjects:
        lines.append("• No source changes.")
    return "\n".join(lines)


# Git and GitHub


def _run(args, *, input_text=None, check=True):
    result = subprocess.run(args, input=input_text, capture_output=True, text=True)
    if check and result.returncode != 0:
        raise ReleaseError(f"{' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout


def git_subjects(base, head="HEAD"):
    revision = f"{base}..{head}" if base else head
    output = _run(["git", "log", "--no-merges", "--format=%s", revision])
    return [line.strip() for line in output.splitlines() if line.strip()]


def gh_api(path, method="GET", body=None):
    args = ["gh", "api", "--method", method, path]
    if body is not None:
        args += ["--input", "-"]
    output = _run(args, input_text=json.dumps(body) if body is not None else None)
    return json.loads(output) if output.strip() else None


def branch_head(repo, branch):
    refs = gh_api(f"repos/{repo}/git/matching-refs/heads/{branch}") or []
    for ref in refs:
        if ref.get("ref") == f"refs/heads/{branch}":
            return ref["object"]["sha"]
    return None


def publish_commit_requests(*, files, parent, parent_tree, message):
    """The tree and commit bodies for publishing files on a branch."""
    tree = {"tree": [{"path": path, "mode": "100644", "type": "blob", "sha": sha}
                     for path, sha in sorted(files.items())]}
    if parent_tree:
        tree["base_tree"] = parent_tree
    commit = {"message": message, "parents": [parent] if parent else []}
    return tree, commit


def publish_files(repo, branch, files, message, expected_parent):
    """Commit files to a branch through the Git data API.

    files maps a path to its text. The branch is created without history when
    it does not exist. expected_parent is the head seen when the catalogue was
    generated; publishing stops if the branch has moved since.
    """
    parent = branch_head(repo, branch)
    if (parent or "") != (expected_parent or ""):
        raise ReleaseError(f"branch {branch} moved from {expected_parent or 'nothing'} to {parent or 'nothing'}")
    parent_tree = None
    if parent:
        parent_tree = gh_api(f"repos/{repo}/git/commits/{parent}")["tree"]["sha"]
    blobs = {}
    for path, text in files.items():
        blob = gh_api(f"repos/{repo}/git/blobs", "POST", {"content": text, "encoding": "utf-8"})
        blobs[path] = blob["sha"]
    tree_body, commit_body = publish_commit_requests(
        files=blobs, parent=parent, parent_tree=parent_tree, message=message)
    tree = gh_api(f"repos/{repo}/git/trees", "POST", tree_body)
    commit_body["tree"] = tree["sha"]
    commit = gh_api(f"repos/{repo}/git/commits", "POST", commit_body)
    if parent:
        gh_api(f"repos/{repo}/git/refs/heads/{branch}", "PATCH", {"sha": commit["sha"], "force": False})
    else:
        gh_api(f"repos/{repo}/git/refs", "POST", {"ref": f"refs/heads/{branch}", "sha": commit["sha"]})
    return commit["sha"]


# Command line


def _write_outputs(values):
    text = "".join(f"{key}={value}\n" for key, value in values.items())
    path = os.environ.get("GITHUB_OUTPUT")
    if path:
        with open(path, "a", encoding="utf-8") as f:
            f.write(text)
    sys.stdout.write(text)


def _read_json(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def _write_text(path, text):
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def cmd_plan(args):
    tags = _run(["git", "tag", "--list", TAG_PREFIX + "*"]).split()
    today = datetime.datetime.now(datetime.timezone.utc).date()
    version = next_version(args.version.strip(), tags, today)
    tag = tag_for(version)
    remote = _run(["git", "ls-remote", "--tags", "origin", f"refs/tags/{tag}"])
    if remote.strip():
        raise ReleaseError(f"tag {tag} already exists")
    with open(args.pbxproj, encoding="utf-8") as f:
        upstream_build = upstream_build_number(f.read())
    with open(args.xcconfig, encoding="utf-8") as f:
        upstream_version = upstream_marketing_version(f.read())
    existing = versions_from_tags(tags)
    previous_tag = tag_for(format_version(existing[-1])) if existing else ""
    if previous_tag:
        base, label = previous_tag, previous_tag
    else:
        # Before the first release, list the changes since the commit that
        # set the upstream version.
        base = _run(["git", "log", "-1", "--format=%H", "-G", "^MARKETING_VERSION",
                     "--", args.xcconfig]).strip()
        label = f"ios-linuxkit {upstream_version}"
    _write_outputs({
        "version": version,
        "build": build_number(upstream_build, args.run_number),
        "tag": tag,
        "asset": asset_name(version),
        "previous_tag": previous_tag,
        "notes_base": base,
        "notes_label": label,
        "upstream_version": upstream_version,
    })


def cmd_facts(args):
    facts = ipa_facts(args.ipa, args.entitlements)
    if args.expect_version and facts["version"] != args.expect_version:
        raise ReleaseError(f"package version {facts['version']} is not {args.expect_version}")
    if args.expect_build and facts["buildVersion"] != args.expect_build:
        raise ReleaseError(f"package build {facts['buildVersion']} is not {args.expect_build}")
    if args.expect_bundle_id and facts["bundleIdentifier"] != args.expect_bundle_id:
        raise ReleaseError(f"package bundle identifier {facts['bundleIdentifier']} is not {args.expect_bundle_id}")
    _write_text(args.output, json.dumps(facts, indent=2) + "\n")
    sys.stdout.write(json.dumps(facts, indent=2) + "\n")


def cmd_check_ipa(args):
    facts = _read_json(args.facts)
    size = os.path.getsize(args.ipa)
    digest = sha256_file(args.ipa)
    if size != facts["size"] or digest != facts["sha256"]:
        raise ReleaseError(f"{args.ipa}: {size} bytes {digest} does not match the recorded package")
    print(f"{args.ipa}: {size} bytes, sha256 {digest}")


def cmd_fetch_previous(args):
    head = branch_head(args.repo, args.branch)
    if head:
        text = _run(["gh", "api", "-H", "Accept: application/vnd.github.raw",
                     f"repos/{args.repo}/contents/{args.path}?ref={head}"])
        json.loads(text)
        _write_text(args.output, text)
    _write_outputs({"source_parent": head or ""})


def cmd_source(args):
    template = _read_json(args.template)
    facts = _read_json(args.facts)
    previous = _read_json(args.previous) if args.previous and os.path.exists(args.previous) else None
    subjects = git_subjects(args.notes_base)
    base_label = args.notes_label or args.notes_base or "the start of the history"
    source = generate_source(
        template, facts, previous, repo=args.repo, tag=args.tag, commit=args.commit,
        date=iso_date(datetime.datetime.now(datetime.timezone.utc)),
        description=source_description(base_label, subjects))
    problems = validate_source(source, facts)
    if problems:
        raise ReleaseError("generated catalogue is invalid:\n" + "\n".join(problems))
    _write_text(args.output, dump_source(source))
    notes = release_notes(
        version=facts["version"], build=facts["buildVersion"],
        upstream_version=args.upstream_version, base_label=base_label,
        subjects=subjects, sha256=facts["sha256"], size=facts["size"],
        source_url=raw_url(args.repo, args.branch, "apps.json"),
        install_doc_url=f"{github_url(args.repo)}/blob/{args.tag}/docs/INSTALLING.md",
        asset=asset_name(facts["version"]))
    _write_text(args.notes_output, notes)


def cmd_validate(args):
    source = _read_json(args.source)
    facts = _read_json(args.facts) if args.facts else None
    problems = validate_source(source, facts)
    if problems:
        raise ReleaseError("\n".join(problems))
    print(f"{args.source}: no problems found")


def cmd_publish_source(args):
    with open(args.source, encoding="utf-8") as f:
        text = f.read()
    problems = validate_source(json.loads(text))
    if problems:
        raise ReleaseError("\n".join(problems))
    sha = publish_files(args.repo, args.branch, {"apps.json": text}, args.message, args.expected_parent)
    print(f"published apps.json on {args.branch} at {sha}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("plan", help="choose the version, build number and tag")
    p.add_argument("--version", default="")
    p.add_argument("--run-number", required=True)
    p.add_argument("--pbxproj", default="iSH.xcodeproj/project.pbxproj")
    p.add_argument("--xcconfig", default="app/AppARM64.xcconfig")
    p.set_defaults(func=cmd_plan)

    p = sub.add_parser("facts", help="read version, size, hash and permissions of an .ipa")
    p.add_argument("--ipa", required=True)
    p.add_argument("--entitlements", action="append", default=[])
    p.add_argument("--expect-version")
    p.add_argument("--expect-build")
    p.add_argument("--expect-bundle-id")
    p.add_argument("--output", required=True)
    p.set_defaults(func=cmd_facts)

    p = sub.add_parser("check-ipa", help="compare an .ipa with recorded facts")
    p.add_argument("--ipa", required=True)
    p.add_argument("--facts", required=True)
    p.set_defaults(func=cmd_check_ipa)

    p = sub.add_parser("fetch-previous", help="download the published catalogue, if any")
    p.add_argument("--repo", required=True)
    p.add_argument("--branch", default="source")
    p.add_argument("--path", default="apps.json")
    p.add_argument("--output", required=True)
    p.set_defaults(func=cmd_fetch_previous)

    p = sub.add_parser("source", help="write the catalogue and release notes")
    p.add_argument("--template", required=True)
    p.add_argument("--facts", required=True)
    p.add_argument("--previous")
    p.add_argument("--repo", required=True)
    p.add_argument("--branch", default="source")
    p.add_argument("--tag", required=True)
    p.add_argument("--commit", required=True)
    p.add_argument("--notes-base", default="")
    p.add_argument("--notes-label", default="")
    p.add_argument("--upstream-version", required=True)
    p.add_argument("--output", required=True)
    p.add_argument("--notes-output", required=True)
    p.set_defaults(func=cmd_source)

    p = sub.add_parser("validate", help="check a catalogue")
    p.add_argument("--source", required=True)
    p.add_argument("--facts")
    p.set_defaults(func=cmd_validate)

    p = sub.add_parser("publish-source", help="commit the catalogue to the source branch")
    p.add_argument("--repo", required=True)
    p.add_argument("--branch", default="source")
    p.add_argument("--source", required=True)
    p.add_argument("--message", required=True)
    p.add_argument("--expected-parent", default="")
    p.set_defaults(func=cmd_publish_source)

    args = parser.parse_args(argv)
    try:
        args.func(args)
    except ReleaseError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
