#!/usr/bin/env python3
"""Outputs of Xcode's own tools, for building the app without Xcode.

Interface Builder (storyboards), the asset catalog compiler, the App Intents
metadata processor and MiG run only on macOS, and Rust is not needed for the
rest of the build. The IPA workflow collects what these produce into one tar
file together with the SHA-256 of every input in the tree they depend on;
build.py uses that file only when those inputs are unchanged.

  apple_outputs.py collect APP DERIVED_DATA RG_DIR OUT.tar
"""
import hashlib
import json
import os
import plistlib
import shutil
import sys
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import pbxproj  # noqa: E402

SRCROOT = os.path.dirname(os.path.dirname(HERE))
APP_TARGET = 'iSH-ARM64'
WIDGET_TARGET = 'TermiosWidgets'
WIDGET_APPEX = 'PlugIns/TermiosWidgets.appex'
FORMAT = 1


def _sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def _files_under(rel):
    full = os.path.join(SRCROOT, rel)
    if os.path.isfile(full):
        return [rel]
    out = []
    for dirpath, dirnames, filenames in os.walk(full):
        dirnames.sort()
        for name in sorted(filenames):
            if name != '.DS_Store':
                out.append(os.path.relpath(os.path.join(dirpath, name), SRCROOT))
    return out


def inputs():
    """Files in the tree that the collected outputs are made from, with their SHA-256."""
    project = pbxproj.Project(os.path.join(SRCROOT, 'iSH.xcodeproj', 'project.pbxproj'))
    paths = []
    for name in (APP_TARGET, WIDGET_TARGET):
        for phase in project.phases(project.target(name)):
            for path, _, _ in project.phase_files(phase):
                if phase['isa'] == 'PBXResourcesBuildPhase' and path.endswith(('.storyboard', '.xcassets')):
                    paths += _files_under(path)
                elif phase['isa'] == 'PBXSourcesBuildPhase' and path.endswith('.swift'):
                    paths.append(path)  # App Intents metadata
    paths += _files_under('tools/native/rg')
    return {p: _sha256(os.path.join(SRCROOT, p)) for p in sorted(set(paths))}


def inputs_key(manifest_inputs):
    return hashlib.sha256(json.dumps(manifest_inputs, sort_keys=True).encode()).hexdigest()[:24]


def mismatches(manifest_inputs, tree_inputs):
    names = sorted(set(manifest_inputs) | set(tree_inputs))
    return [n for n in names if manifest_inputs.get(n) != tree_inputs.get(n)]


def _copy(src, dst):
    if os.path.isdir(src):
        shutil.copytree(src, dst, symlinks=True)
    else:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)


def collect(app, derived_data, rg_dir, out):
    """Layout: app/ (files as in Termios.app), widgets/ (as in the .appex), mig/, Frameworks/, manifest.json."""
    stage = tempfile.mkdtemp()
    try:
        names = []
        for name in sorted(os.listdir(app)):
            if name.endswith('.storyboardc') or name == 'Assets.car' or name == 'Metadata.appintents' or \
                    (name.startswith('AppIcon') and name.endswith('.png')):
                names.append(name)
            elif name.endswith('.lproj'):
                for sub in sorted(os.listdir(os.path.join(app, name))):
                    if sub.endswith('.storyboardc'):
                        names.append(name + '/' + sub)
        for name in names:
            _copy(os.path.join(app, name), os.path.join(stage, 'app', name))
        appex = os.path.join(app, WIDGET_APPEX)
        if os.path.isdir(os.path.join(appex, 'Metadata.appintents')):
            _copy(os.path.join(appex, 'Metadata.appintents'), os.path.join(stage, 'widgets', 'Metadata.appintents'))
        with open(os.path.join(app, 'Info.plist'), 'rb') as f:
            info = plistlib.load(f)
        icon_keys = {k: info[k] for k in ('CFBundleIcons', 'CFBundleIcons~ipad') if k in info}
        mig = []
        for dirpath, _, filenames in os.walk(derived_data):
            for name in filenames:
                if name in ('mach_excServer.c', 'mach_excServer.h') and 'iSH-ARM64.build' in dirpath:
                    mig.append(name)
                    _copy(os.path.join(dirpath, name), os.path.join(stage, 'mig', name))
        if sorted(set(mig)) != ['mach_excServer.c', 'mach_excServer.h']:
            sys.exit('mach_excServer.c and .h not found in ' + derived_data)
        rg = os.path.join(rg_dir, 'Rg.framework')
        if os.path.isdir(rg):
            _copy(rg, os.path.join(stage, 'Frameworks', 'Rg.framework'))
        tree = inputs()
        manifest = {
            'format': FORMAT,
            'inputs': tree,
            'key': inputs_key(tree),
            'icon_keys': icon_keys,
            'rg': os.path.isdir(rg),
            'sdk': info.get('DTSDKName'),
            'xcode': info.get('DTXcodeBuild'),
        }
        with open(os.path.join(stage, 'manifest.json'), 'w') as f:
            json.dump(manifest, f, indent=1, sort_keys=True)
        with tarfile.open(out, 'w') as tar:
            for entry in sorted(os.listdir(stage)):
                tar.add(os.path.join(stage, entry), arcname=entry)
        print(f'{out}: key {manifest["key"]}, {len(tree)} inputs, {len(names)} app files, Rg {manifest["rg"]}')
    finally:
        shutil.rmtree(stage)


def unpack(tar_path, dest):
    """Unpacks a collected tar file, refusing absolute paths, '..' and links that leave dest."""
    with tarfile.open(tar_path) as tar:
        for m in tar.getmembers():
            parts = m.name.split('/')
            if m.name.startswith('/') or '..' in parts or not (m.isfile() or m.isdir() or m.issym()):
                sys.exit(f'unsafe entry in {tar_path}: {m.name}')
            if m.issym():
                target = os.path.normpath(os.path.join(os.path.dirname(m.name), m.linkname))
                if m.linkname.startswith('/') or target.startswith('..'):
                    sys.exit(f'unsafe link in {tar_path}: {m.name}')
        tar.extractall(dest)


def main():
    if len(sys.argv) == 6 and sys.argv[1] == 'collect':
        collect(*sys.argv[2:])
    elif len(sys.argv) == 2 and sys.argv[1] == 'key':
        print(inputs_key(inputs()))
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
