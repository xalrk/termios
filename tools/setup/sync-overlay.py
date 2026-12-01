#!/usr/bin/env python3
"""Copy termios-setup into the app's guest overlay (app/RootfsPatch.bundle)
and list the copies in its manifest, so a new installation has the tool.

  sync-overlay.py          update the bundle files and manifest entries
  sync-overlay.py --check  exit 1 if the bundle differs from tools/setup

The manifest's version is left alone; raise it when releasing so installed
guests receive the new files.
"""
import filecmp
import os
import re
import shutil
import sys

SETUP = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(SETUP))
BUNDLE = os.path.join(ROOT, 'app', 'RootfsPatch.bundle')
MANIFEST = os.path.join(BUNDLE, 'manifest.plist')
SHARE = '/usr/local/share/termios/setup'


def wanted():
    """(source in tools/setup, guest destination, mode or None)"""
    files = [('termios-setup', '/usr/local/bin/termios-setup', 0o755),
             ('doctor.sh', f'{SHARE}/doctor.sh', None)]
    for name in sorted(os.listdir(os.path.join(SETUP, 'profiles'))):
        if name.endswith('.sh'):
            files.append((f'profiles/{name}', f'{SHARE}/profiles/{name}', None))
    files.append(('overlay/termios-setup.sh', '/etc/profile.d/termios-setup.sh', None))
    return files


def ours(dst):
    return dst == '/usr/local/bin/termios-setup' or dst.startswith(SHARE + '/') or dst == '/etc/profile.d/termios-setup.sh'


def entry(dst, mode):
    lines = ['\t\t<dict>', '\t\t\t<key>dst</key>', f'\t\t\t<string>{dst}</string>',
             '\t\t\t<key>src</key>', f'\t\t\t<string>files{dst}</string>']
    if mode is not None:
        lines += ['\t\t\t<key>mode</key>', f'\t\t\t<integer>{mode}</integer>']
    return '\n'.join(lines + ['\t\t</dict>'])


def manifest_text(text, files):
    # Drop earlier copies of our entries, wherever they are, then put the
    # current list first in the array (other branches append at the end).
    blocks = re.findall(r'\t\t<dict>\n.*?\n\t\t</dict>\n', text, re.S)
    for block in blocks:
        m = re.search(r'<key>dst</key>\s*<string>([^<]+)</string>', block)
        if m and ours(m.group(1)):
            text = text.replace(block, '', 1)
    new = '\n'.join(entry(dst, mode) for _, dst, mode in files) + '\n'
    return text.replace('\t<array>\n', '\t<array>\n' + new, 1)


def main():
    check = '--check' in sys.argv[1:]
    files = wanted()
    stale = []
    keep = set()
    for src, dst, _ in files:
        target = os.path.join(BUNDLE, 'files', dst.lstrip('/'))
        keep.add(target)
        if not os.path.exists(target) or not filecmp.cmp(os.path.join(SETUP, src), target, shallow=False):
            stale.append(dst)
            if not check:
                os.makedirs(os.path.dirname(target), exist_ok=True)
                shutil.copyfile(os.path.join(SETUP, src), target)
    share_dir = os.path.join(BUNDLE, 'files', SHARE.lstrip('/'))
    for d, _, names in os.walk(share_dir):
        for n in names:
            p = os.path.join(d, n)
            if p not in keep:
                stale.append(p)
                if not check:
                    os.remove(p)
    text = open(MANIFEST).read()
    new_text = manifest_text(text, files)
    if new_text != text:
        stale.append('manifest.plist')
        if not check:
            open(MANIFEST, 'w').write(new_text)
    if check and stale:
        print('app/RootfsPatch.bundle is out of date; run tools/setup/sync-overlay.py:')
        print('\n'.join(f'  {s}' for s in stale))
        sys.exit(1)
    print(f'{len(files)} overlay files ' + ('checked' if check else f'synced, {len(stale)} changed'))


if __name__ == '__main__':
    main()
