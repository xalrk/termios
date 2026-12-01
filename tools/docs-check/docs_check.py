#!/usr/bin/env python3
"""Documentation checks that run without bun.

Subcommands:

  links [PATH...]     Every relative Markdown link target exists. Same rules as
                      scripts/check-markdown-links.ts (default: README.md, docs).
  anchors [PATH...]   Every #fragment in a link to a Markdown file names a
                      heading or an explicit anchor in that file.
  style [PATH...]     Selected prose anti-patterns, as scripts/check-docs-style.ts
                      (default: README.md, SECURITY.md, docs/*.md).
  commands            Every `termios SUBCOMMAND` written in the maintained docs
                      is in the dispatcher table in app/GuestCommands.m, is
                      handled by the guest script in app/TermiosDispatch.h or
                      is a termios-NAME program this repository ships, and
                      every one of them is documented somewhere.
  all                 Run every check with its defaults.

Only the Python standard library is used. Exit status 1 means findings.
"""

import os
import re
import sys
import urllib.parse

ROOT = os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


def rel(path):
    return os.path.relpath(path, ROOT)


def read_lines(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read().split("\n")


# --- links: port of scripts/check-markdown-links.ts ---

def walk(path):
    full = os.path.normpath(os.path.join(ROOT, path))
    if not os.path.exists(full):
        return [full]
    if not os.path.isdir(full) or os.path.islink(full):
        return [full] if os.path.splitext(full)[1] == ".md" else []
    found = []
    for name in sorted(os.listdir(full)):
        if name.startswith("."):
            continue
        found.extend(walk(os.path.relpath(os.path.join(full, name), ROOT)))
    return found


def decode(target):
    """decodeURIComponent, keeping the text when it is not valid."""
    try:
        return urllib.parse.unquote(target, errors="strict")
    except UnicodeDecodeError:
        return target


LINK = re.compile(r"!?(?:\[[^\]]*\])\(([^)]+)\)")


def link_targets(path):
    """Yield (line number, raw target) for each Markdown link on each line."""
    for number, line in enumerate(read_lines(path), 1):
        for match in LINK.finditer(line):
            target = match.group(1).strip()
            if target.startswith("<") and target.endswith(">"):
                target = target[1:-1]
            yield number, target


def check_links(roots):
    failures = []
    files = [f for r in roots for f in walk(r)]
    for path in files:
        for number, target in link_targets(path):
            if re.match(r"^(?:[a-z][a-z0-9+.-]*:|#)", target, re.I):
                continue
            target = decode(target.split("#", 1)[0])
            if not target:
                continue
            destination = os.path.normpath(os.path.join(os.path.dirname(path), target))
            if not destination.startswith(ROOT + "/") and destination != ROOT:
                failures.append(f"{rel(path)}:{number}: target leaves repository: {target}")
            elif not os.path.exists(destination):
                failures.append(f"{rel(path)}:{number}: missing target: {target}")
    return files, failures


# --- anchors ---

FENCE = re.compile(r"^\s*(```|~~~)")


def slug(text):
    """The anchor GitHub gives a heading (github-slugger rules)."""
    text = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", text)
    text = re.sub(r"<[^>]+>", "", text)
    text = text.replace("`", "").replace("*", "")
    text = text.strip().lower()
    text = "".join(c for c in text if c.isalnum() or c in " -_")
    return text.replace(" ", "-")


def anchors_of(path):
    names = set()
    counts = {}
    fence = False
    for line in read_lines(path):
        if FENCE.match(line):
            fence = not fence
            continue
        if fence:
            continue
        for match in re.finditer(r"<a\s+(?:id|name)=\"([^\"]+)\"", line):
            names.add(match.group(1))
        heading = re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
        if heading:
            base = slug(heading.group(1))
            count = counts.get(base, 0)
            counts[base] = count + 1
            names.add(base if count == 0 else f"{base}-{count}")
    return names


def check_anchors(roots):
    failures = []
    cache = {}
    files = [f for r in roots for f in walk(r)]
    for path in files:
        for number, target in link_targets(path):
            if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I) or "#" not in target:
                continue
            file_part, fragment = target.split("#", 1)
            destination = path if not file_part else \
                os.path.normpath(os.path.join(os.path.dirname(path), urllib.parse.unquote(file_part)))
            if not destination.endswith(".md") or not os.path.isfile(destination):
                continue
            if destination not in cache:
                cache[destination] = anchors_of(destination)
            if urllib.parse.unquote(fragment).lower() not in cache[destination]:
                failures.append(f"{rel(path)}:{number}: missing anchor: {target}")
    return files, failures


# --- style: port of scripts/check-docs-style.ts ---

# JavaScript regular expressions without the u flag treat \b and \w as ASCII,
# hence re.ASCII.
STYLE_RULES = [
    ("internal jargon", r"\b(tranche|source ledger|(?:acceptance|handoff) gates?|four-lane gates?)\b"),
    ("filler", r"\b(it is worth noting|it bears mentioning|in order to|that said|for the avoidance of doubt|"
               r"here is the (?:thing|kicker))\b"),
    ("sincerity", r"\b(honestly|to be honest|truth be told|the honest truth|in all honesty)\b"),
    ("inflation", r"\b(seamless(?:ly)?|holistic|transformative|enterprise-grade|best-in-class|state-of-the-art|"
                  r"synergy|tapestry|delve|revolutionise)\b"),
    ("editorial claim", r"\b(the (?:key point|main takeaway|important distinction)|this document (?:shows|proves)|"
                        r"we do not claim|do not claim|does not imply|should not be read as)\b"),
    ("passive status", r"\b(remains? (?:deferred|blocked|pending)|is currently planned|has been deferred)\b"),
    ("stock framing", r"\b(let us (?:break|unpack|dive)|think of it as|imagine a world|in conclusion|to sum up|"
                      r"in summary)\b"),
    ("manufactured contrast", r"\b(?:it|this) is not .{1,70}(?:;\s*it is|,?\s+but)\b"),
    ("manufactured contrast", r"\b(?:it|this) is .{1,60}, not\b"),
    ("generic heading", r"^#{1,6}\s+(?:Overview|Introduction|Conclusion|Summary)\s*$"),
]
STYLE_PATTERNS = [(name, re.compile(pattern, re.I | re.ASCII)) for name, pattern in STYLE_RULES]


def inspect(text):
    hits = []
    fence = False
    for number, line in enumerate(text.split("\n"), 1):
        if re.match(r"^\s*(```|~~~)", line):
            fence = not fence
            continue
        if fence or re.match(r"^\s*(>|\|)", line):
            continue
        prose = re.sub(r"`[^`]*`", "", line)
        prose = re.sub(r"\]\([^)]*\)", "]", prose)
        for name, pattern in STYLE_PATTERNS:
            if pattern.search(prose):
                hits.append((number, name, line.strip()))
    return hits


def maintained_style():
    docs = sorted(n for n in os.listdir(os.path.join(ROOT, "docs")) if n.endswith(".md"))
    return ["README.md", "SECURITY.md"] + ["docs/" + n for n in docs]


def check_style(paths):
    failures = []
    for path in paths:
        full = os.path.join(ROOT, path)
        with open(full, encoding="utf-8") as handle:
            for number, name, text in inspect(handle.read()):
                failures.append(f"{rel(full)}:{number}: {name}: {text}")
    return paths, failures


# --- commands ---

def dispatcher_subcommands():
    """Subcommands of the termios command: the table in app/GuestCommands.m,
    plus those the guest script in app/TermiosDispatch.h handles itself
    (help, selftest, doctor)."""
    with open(os.path.join(ROOT, "app", "GuestCommands.m"), encoding="utf-8") as handle:
        source = handle.read()
    table = re.search(r"\}\s*subcommands\[\]\s*=\s*\{(.*?)\n\};", source, re.S)
    if table is None:
        raise SystemExit("docs_check: cannot find the subcommands table in app/GuestCommands.m")
    names = re.findall(r"\{\s*\"([a-z][a-z0-9-]*)\"\s*,", table.group(1))
    with open(os.path.join(ROOT, "app", "TermiosDispatch.h"), encoding="utf-8") as handle:
        script = handle.read()
    # The script's case patterns, such as "selftest|doctor) shift; exec ...".
    extra = set()
    for pattern in re.findall(r'"((?:[a-z-]+\|)*[a-z-]+)\) ', script):
        extra.update(word for word in pattern.split("|") if not word.startswith("-"))
    return names, extra


def program_subcommands():
    """The programs termios-NAME this repository ships, which the guest script
    runs as "termios NAME": the scripts the app installs (install_script in
    app/*.m), the programs in the root file system patch and the guest tools
    under tools/."""
    found = set()
    for name in sorted(os.listdir(os.path.join(ROOT, "app"))):
        if name.endswith(".m"):
            with open(os.path.join(ROOT, "app", name), encoding="utf-8") as handle:
                found.update(re.findall(r'install_script\("termios-([a-z][a-z0-9-]*)"', handle.read()))
    patch = os.path.join(ROOT, "app", "RootfsPatch.bundle", "files", "usr", "local", "bin")
    if os.path.isdir(patch):
        for name in os.listdir(patch):
            match = re.fullmatch(r"termios-([a-z][a-z0-9-]*)", name)
            if match:
                found.add(match.group(1))
    for directory, _, files in os.walk(os.path.join(ROOT, "tools")):
        for name in files:
            match = re.fullmatch(r"termios-([a-z][a-z0-9-]*?)(\.c)?", name)
            if match and "tests" not in os.path.relpath(directory, ROOT).split(os.sep):
                found.add(match.group(1))
    return found


def command_docs():
    found = []
    for path in [os.path.join(ROOT, "README.md")] + walk("docs") + walk("tools"):
        relative = rel(path)
        if relative.startswith(("docs/reports/", "docs/legacy/")) or not os.path.isfile(path):
            continue
        if relative.startswith("tools/") and os.path.basename(path) != "README.md":
            continue
        found.append(path)
    return found


# `termios WORD` in code, where termios is the command itself: not part of
# termios.h, a path such as /usr/local/bin/termios, or a hyphenated name.
COMMAND = re.compile(r"(?<![\w./<>-])termios[ \t]+([a-z][a-z0-9-]*)\b")


def code_text(path):
    """Yield (line number, text) for fenced code, inline code and headings."""
    fence = False
    for number, line in enumerate(read_lines(path), 1):
        if FENCE.match(line):
            fence = not fence
            continue
        if fence:
            # Shell comments and program output are not commands.
            yield number, re.sub(r"(^|\s)#\s.*$", "", line)
            continue
        if re.match(r"^#{1,6}\s", line):
            yield number, line
        for span in re.findall(r"`([^`]+)`", line):
            yield number, span


def check_commands():
    names, extra = dispatcher_subcommands()
    extra |= program_subcommands()
    known = set(names) | extra
    failures = []
    used = set()
    files = command_docs()
    for path in files:
        for number, text in code_text(path):
            for match in COMMAND.finditer(text):
                word = match.group(1)
                used.add(word)
                if word not in known:
                    failures.append(f"{rel(path)}:{number}: termios {word}: not a subcommand Termios provides")
    for name in names + sorted(extra):
        if name not in used:
            failures.append(f"termios {name}: not documented in any maintained document")
    return files, failures


def report(label, checked, failures, unit):
    if failures:
        print("\n".join(failures), file=sys.stderr)
        print(f"{label}: {len(failures)} findings.", file=sys.stderr)
        return 1
    print(f"{label}: checked {len(checked)} {unit}; no findings.")
    return 0


def main(argv):
    if len(argv) < 2 or argv[1] in ("-h", "--help"):
        print(__doc__.strip())
        return 0 if len(argv) >= 2 else 2
    action, paths = argv[1], argv[2:]
    status = 0
    if action in ("links", "all"):
        files, failures = check_links(paths if action == "links" and paths else ["README.md", "docs"])
        status |= report("links", files, failures, "Markdown files")
    if action in ("anchors", "all"):
        files, failures = check_anchors(paths if action == "anchors" and paths else ["README.md", "docs", "tools"])
        status |= report("anchors", files, failures, "Markdown files")
    if action in ("style", "all"):
        files, failures = check_style(paths if action == "style" and paths else maintained_style())
        status |= report("style", files, failures, "maintained documents")
    if action in ("commands", "all"):
        files, failures = check_commands()
        status |= report("commands", files, failures, "documents")
    if action not in ("links", "anchors", "style", "commands", "all"):
        print(f"docs_check: unknown check '{action}'", file=sys.stderr)
        return 2
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv))
