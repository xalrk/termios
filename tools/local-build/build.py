#!/usr/bin/env python3
"""Builds the Termios app for iOS devices (arm64) without Xcode.

Uses the LLVM and Swift tools of a Swift toolchain, an iPhoneOS SDK with the
Xcode toolchain's runtime libraries (a Swift SDK bundle for Darwin, as made by
xtool), meson and ninja. Source lists, resources and the main build settings
are read from iSH.xcodeproj, so the Xcode project stays the one description
of the app.

Outputs in the build directory: Termios.ipa (the app), Termios-widgets.ipa
(the app with its widget extension), both unsigned, and app.entitlements and
widgets.entitlements for the signing step.

Interface Builder, the asset catalog compiler, the App Intents metadata
processor and MiG exist only on macOS, and ripgrep needs Rust. What they
produce (compiled storyboards, Assets.car, the app icon files,
Metadata.appintents, mach_excServer.c, Rg.framework) comes from the
apple-outputs artifact of the IPA build workflow (see apple_outputs.py). It is
used only when the storyboards, asset catalog, Swift sources and ripgrep pins
in the tree are the ones it was made from, and is kept in a cache keyed by
their hashes.

Environment:
  TERMIOS_SWIFT_TOOLCHAIN  Swift toolchain root (contains usr/bin/swiftc)
  TERMIOS_DARWIN_SDK       Darwin Swift SDK bundle (darwin.artifactbundle)
  TERMIOS_DEPS             directory with libarchive/ and libapps/ checked out at
                           the submodule commits (default: deps/ when the
                           submodules are initialised, else a cached checkout)
  TERMIOS_CACHE            cache directory (default: $XDG_CACHE_HOME/termios-local-build)
  TERMIOS_REPO             GitHub repository of the IPA workflow (default: xalrk/termios)
  MESON                    meson command (default: meson)
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apple_outputs  # noqa: E402
import pbxproj  # noqa: E402

SRCROOT = os.path.dirname(os.path.dirname(HERE))
APP_TARGET = 'iSH-ARM64'
WIDGET_TARGET = 'TermiosWidgets'
CONFIGURATION = 'Release'
MIN_IOS = '15.0'
ARCH = 'arm64'
TRIPLE = f'{ARCH}-apple-ios{MIN_IOS}'
WORKFLOW = 'unsigned-ipa.yml'


def env_path(name, default=None):
    value = os.environ.get(name, default)
    if not value:
        sys.exit(f'{name} is not set')
    return os.path.abspath(os.path.expanduser(value))


def cache_dir():
    default = os.path.join(os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'),
                           'termios-local-build')
    return env_path('TERMIOS_CACHE', default)


# --- xcconfig -------------------------------------------------------------

_VAR = re.compile(r'\$[({]([A-Za-z0-9_]+)[)}]')


def read_xcconfig(path, settings):
    with open(path, encoding='utf-8') as f:
        for line in f:
            line = line.split('//', 1)[0].strip()
            if not line:
                continue
            m = re.match(r'#include\??\s+"(.+)"', line)
            if m:
                read_xcconfig(os.path.join(os.path.dirname(path), m.group(1)), settings)
                continue
            m = re.match(r'([A-Za-z0-9_]+)(\[[^]]*\])?\s*=\s*(.*?);?$', line)
            if not m or m.group(2):
                continue
            name, value = m.group(1), m.group(3)
            # $(inherited) and a reference to the setting itself both mean the value so far
            for ref in ('$(inherited)', '$(%s)' % name, '${%s}' % name):
                value = value.replace(ref, settings.get(name, ''))
            settings[name] = value.strip()


def expand(value, settings, depth=0):
    if depth > 10:
        return value
    out = _VAR.sub(lambda m: settings.get(m.group(1), ''), value)
    return out if out == value else expand(out, settings, depth + 1)


def target_settings(project, target_name, overrides):
    settings = {'SRCROOT': SRCROOT, 'CONFIGURATION': CONFIGURATION, 'PLATFORM_NAME': 'iphoneos',
                'TARGET_NAME': target_name, 'DEVELOPMENT_LANGUAGE': 'en'}
    t = project.target(target_name)
    for cfg in (project.project_config(CONFIGURATION), project.config(t, CONFIGURATION)):
        base = cfg.get('baseConfigurationReference')
        if base:
            read_xcconfig(os.path.join(SRCROOT, project.path_of(base)), settings)
        for k, v in cfg.get('buildSettings', {}).items():
            if k != 'DEVELOPMENT_TEAM':
                settings[k] = ' '.join(v) if isinstance(v, list) else v
    settings.update(overrides)  # command-line settings win, as with xcodebuild
    settings.setdefault('EXECUTABLE_NAME', settings['PRODUCT_NAME'])
    return settings


def target_files(project, target_name, isa):
    for phase in project.phases(project.target(target_name)):
        if phase['isa'] == isa:
            yield from project.phase_files(phase)


# --- helpers --------------------------------------------------------------

def run(cmd, **kw):
    print('+', ' '.join(shlex.quote(str(c)) for c in cmd), flush=True)
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def ninja_escape(s):
    return s.replace('$', '$$').replace(' ', '$ ').replace(':', '$:')


def q(args):
    return ' '.join(shlex.quote(str(a)) for a in args)


def obj_name(path):
    return re.sub(r'[^A-Za-z0-9_.]', '_', path) + '.o'


def write_if_changed(path, data):
    mode = 'wb' if isinstance(data, bytes) else 'w'
    if os.path.exists(path):
        with open(path, 'rb' if mode == 'wb' else 'r') as f:
            if f.read() == data:
                return
    with open(path, mode) as f:
        f.write(data)


class Tools:
    def __init__(self):
        tc = env_path('TERMIOS_SWIFT_TOOLCHAIN')
        bundle = env_path('TERMIOS_DARWIN_SDK')
        self.bin = os.path.join(tc, 'usr', 'bin')
        self.compat_lib = os.path.join(tc, 'compat-lib')
        with open(os.path.join(bundle, 'swift-sdk.json')) as f:
            triple = json.load(f)['targetTriples'][f'{ARCH}-apple-ios']
        self.sdk = os.path.join(bundle, triple['sdkRootPath'])
        self.swift_resources = os.path.join(bundle, triple['swiftResourcesPath'])
        self.toolset_bin = os.path.join(bundle, 'toolset', 'bin')
        # compiler-rt builtins (__isPlatformVersionAtLeast for @available) from the Xcode toolchain
        clang_lib = os.path.join(os.path.dirname(self.swift_resources), 'clang')
        self.builtins = [os.path.join(clang_lib, v, 'lib', 'darwin', 'libclang_rt.ios.a')
                         for v in sorted(os.listdir(clang_lib))
                         if os.path.exists(os.path.join(clang_lib, v, 'lib', 'darwin', 'libclang_rt.ios.a'))][-1:]
        # The LLD of the SDK bundle: a Swift toolchain's own ld64.lld cannot read current .tbd files.
        self.linker = os.path.join(self.toolset_bin, 'orig', 'ld64.lld')
        if not os.path.exists(self.linker):
            self.linker = os.path.join(self.toolset_bin, 'ld64.lld')
        self.clang = os.path.join(self.bin, 'clang')
        self.swiftc = os.path.join(self.bin, 'swiftc')
        self.ar = os.path.join(self.bin, 'llvm-ar')
        with open(os.path.join(self.sdk, 'SDKSettings.json')) as f:
            sdk_settings = json.load(f)
        self.sdk_version = sdk_settings['Version']
        self.sdk_name = sdk_settings.get('CanonicalName', 'iphoneos' + self.sdk_version)
        with open(os.path.join(self.sdk, 'System', 'Library', 'CoreServices', 'SystemVersion.plist'), 'rb') as f:
            self.sdk_build = plistlib.load(f).get('ProductBuildVersion', '')
        self.env = dict(os.environ)
        if os.path.isdir(self.compat_lib):
            self.env['LD_LIBRARY_PATH'] = self.compat_lib + (
                ':' + self.env['LD_LIBRARY_PATH'] if self.env.get('LD_LIBRARY_PATH') else '')
        self.env['PATH'] = self.bin + ':' + self.env['PATH']


# --- submodule sources ----------------------------------------------------

def submodules():
    """(path, url, commit) of the submodules the app build needs."""
    out = []
    with open(os.path.join(SRCROOT, '.gitmodules')) as f:
        text = f.read()
    for block in re.split(r'\n(?=\[submodule )', text):
        path = re.search(r'path = (\S+)', block)
        url = re.search(r'url = (\S+)', block)
        if path and url and path.group(1) in ('deps/libarchive', 'deps/libapps'):
            tree = run(['git', '-C', SRCROOT, 'ls-tree', 'HEAD', path.group(1)],
                       capture_output=True, text=True).stdout.split()
            out.append((path.group(1), url.group(1), tree[2]))
    return out


def ensure_deps():
    if os.environ.get('TERMIOS_DEPS'):
        return env_path('TERMIOS_DEPS')
    if os.path.exists(os.path.join(SRCROOT, 'deps', 'libarchive', 'libarchive', 'archive.h')) and \
            os.path.exists(os.path.join(SRCROOT, 'deps', 'libapps', 'hterm')):
        return os.path.join(SRCROOT, 'deps')
    deps = os.path.join(cache_dir(), 'deps')
    for path, url, commit in submodules():
        d = os.path.join(deps, os.path.basename(path))
        if not os.path.isdir(os.path.join(d, '.git')):
            run(['git', 'init', '-q', d])
            run(['git', '-C', d, 'remote', 'add', 'origin', url])
        head = subprocess.run(['git', '-C', d, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
        if head != commit:
            run(['git', '-C', d, 'fetch', '-q', '--depth', '1', 'origin', commit])
            run(['git', '-C', d, 'checkout', '-q', '--detach', commit])
            shutil.rmtree(os.path.join(d, 'hterm', 'dist'), ignore_errors=True)
    return deps


# --- outputs of Xcode's own tools -----------------------------------------

def gh(args, **kw):
    repo = os.environ.get('TERMIOS_REPO', 'xalrk/termios')
    return run(['gh'] + args + ['-R', repo], **kw)


def fetch_apple_outputs(run_id, tar_path):
    """Path of a directory holding the checked outputs for the tree as it is now."""
    tree = apple_outputs.inputs()
    key = apple_outputs.inputs_key(tree)
    dest = os.path.join(cache_dir(), 'apple-outputs', key)
    if os.path.exists(os.path.join(dest, 'manifest.json')) and not tar_path and not run_id:
        return dest
    with tempfile.TemporaryDirectory() as tmp:
        if not tar_path:
            if not run_id:
                out = gh(['run', 'list', '--workflow', WORKFLOW, '--branch', 'master', '--status', 'success',
                          '--limit', '1', '--json', 'databaseId'], capture_output=True, text=True).stdout
                runs = json.loads(out)
                if not runs:
                    sys.exit('no successful IPA build on master; give --run')
                run_id = str(runs[0]['databaseId'])
            gh(['run', 'download', run_id, '-n', 'apple-outputs', '-D', os.path.join(tmp, 'dl')])
            tar_path = os.path.join(tmp, 'dl', 'apple-outputs.tar')
        unpacked = os.path.join(tmp, 'outputs')
        apple_outputs.unpack(tar_path, unpacked)
        with open(os.path.join(unpacked, 'manifest.json')) as f:
            manifest = json.load(f)
        if manifest.get('format') != apple_outputs.FORMAT:
            sys.exit('apple-outputs: unknown format')
        stale = apple_outputs.mismatches(manifest['inputs'], tree)
        if stale:
            sys.exit('apple-outputs were made from other versions of:\n  ' + '\n  '.join(stale) +
                     '\nRun the IPA build workflow on this commit and give its run id with --run.')
        shutil.rmtree(dest, ignore_errors=True)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.move(unpacked, dest)
    return dest


# --- the runtime (meson) --------------------------------------------------

def prefix_maps(build, deps, meson_dir=None):
    """Compiler flags that keep the paths of this machine out of __FILE__ and debug information."""
    pairs = [(deps, 'deps'), (build, 'build'), (SRCROOT, '.')]
    if meson_dir:
        pairs.insert(0, (os.path.relpath(SRCROOT, meson_dir), '.'))
    return ['-ffile-prefix-map=%s=%s' % pair for pair in pairs]


def build_runtime(tools, settings, build, deps):
    meson_dir = os.path.join(build, 'meson')
    paths = os.path.join(build, 'paths.ini')
    text = ('[constants]\n'
            f"toolchain = '{tools.bin}'\n"
            f"linker = '{tools.linker}'\n"
            f"sdk = '{tools.sdk}'\n"
            f"min_ios = '{MIN_IOS}'\n"
            f"extra_c_args = {prefix_maps(build, deps, meson_dir)!r}\n")
    changed = not os.path.exists(paths) or open(paths).read() != text
    write_if_changed(paths, text)
    meson = shlex.split(os.environ.get('MESON', 'meson'))
    # Same options as app/xcode-meson.sh for the Release configuration.
    options = ['-Dguest_arch=' + settings.get('GUEST_ARCH', 'arm64'), '-Djit=false', '-Djit_emit=false',
               '-Dcli_aot=', '-Dbuildtype=debugoptimized', '-Db_ndebug=false', '-Db_sanitize=none',
               '-Dlog=' + settings.get('ISH_LOG', ''), '-Dlog_handler=nslog', '-Dkernel=ish', '-Dkconfig=']
    if changed or not os.path.exists(os.path.join(meson_dir, 'build.ninja')):
        wipe = ['--wipe'] if os.path.exists(os.path.join(meson_dir, 'meson-private')) else []
        run(meson + ['setup'] + wipe + [meson_dir, '--cross-file', paths,
                     '--cross-file', os.path.join(HERE, 'ios-arm64.ini')] + options,
            cwd=SRCROOT, env=tools.env)
    else:
        run(meson + ['configure', meson_dir] + options, cwd=SRCROOT, env=tools.env,
            stdout=subprocess.DEVNULL)
    run(['ninja', '-C', meson_dir] + settings['NINJA_TARGETS'].split(), env=tools.env)
    return [os.path.join(meson_dir, lib) for lib in settings['NINJA_TARGETS'].split()]


# --- ninja file for libarchive, the app and the widget extension ----------

def header_dirs(project):
    """Directories of every header in the project: what Xcode's header map gives quoted includes."""
    dirs = []
    for key, obj in project.objects.items():
        if obj.get('isa') == 'PBXFileReference' and obj.get('path', '').endswith('.h'):
            path = project.path_of(key)
            if path.startswith('$('):
                continue
            d = os.path.dirname(os.path.join(SRCROOT, path))
            if os.path.isdir(d) and d not in dirs:
                dirs.append(d)
    return dirs


class Ninja:
    def __init__(self, tools, project, build, deps):
        self.tools, self.project, self.build, self.deps = tools, project, build, deps
        self.common = ['-target', TRIPLE, '-isysroot', tools.sdk, '-g', '-Os', '-fno-common'] + \
            prefix_maps(build, deps) + ['-fmodules', '-fmodules-cache-path=' + os.path.join(build, 'ModuleCache')]
        self.headers = header_dirs(project)
        self.lines = [
            'ninja_required_version = 1.10',
            f'rule cc\n  command = {q([tools.clang])} $flags -MMD -MF $out.d -c $in -o $out\n'
            '  deps = gcc\n  depfile = $out.d\n  description = CC $in',
            f'rule ar\n  command = rm -f $out && {q([tools.ar])} crs $out $in\n  description = AR $out',
            'rule cmd\n  command = $cmd\n  description = $desc',
        ]

    def cc(self, src, obj, flags):
        self.lines.append(f'build {ninja_escape(obj)}: cc {ninja_escape(src)}\n  flags = {q(flags)}')

    def cmd(self, outputs, inputs, cmd, desc):
        self.lines.append(f'build {" ".join(map(ninja_escape, outputs))}: cmd ' +
                          ' '.join(map(ninja_escape, inputs)) + f'\n  cmd = {q(cmd)}\n  desc = {desc}')

    def libarchive(self):
        """libarchive.a, as deps/libarchive.xcodeproj builds it."""
        la = pbxproj.Project(os.path.join(SRCROOT, 'deps', 'libarchive.xcodeproj', 'project.pbxproj'))
        flags = self.common + ['-std=gnu11', '-w', '-DHAVE_CONFIG_H', '-DNS_BLOCK_ASSERTIONS=1',
                               '-I', os.path.join(self.deps, 'libarchive', 'libarchive'),
                               '-iquote', os.path.join(SRCROOT, 'deps')]
        objs = []
        for phase in la.phases(la.target('libarchive')):
            if phase['isa'] == 'PBXSourcesBuildPhase':
                for path, _, _ in la.phase_files(phase):
                    o = os.path.join(self.build, 'obj', 'libarchive', obj_name(path))
                    objs.append(o)
                    self.cc(os.path.join(self.deps, path), o, flags)
        lib = os.path.join(self.build, 'libarchive.a')
        self.lines.append(f'build {ninja_escape(lib)}: ar ' + ' '.join(map(ninja_escape, objs)))
        return lib

    def target(self, name, settings, extra_sources=(), extra_inputs=(), extension=False):
        """Compiles and links one target; returns the path of its executable."""
        tools, build = self.tools, self.build
        defines = expand(settings.get('GCC_PREPROCESSOR_DEFINITIONS', ''), settings).split()
        defines += ['NS_BLOCK_ASSERTIONS=1', 'OBJC_OLD_DISPATCH_PROTOTYPES=0']
        includes = []
        for d in expand(settings.get('HEADER_SEARCH_PATHS', ''), settings).split():
            includes += ['-I', d.replace(os.path.join(SRCROOT, 'deps'), self.deps)]
        for d in self.headers:
            includes += ['-iquote', d]
        includes += ['-I', os.path.join(build, 'gen')]
        ext = ['-fapplication-extension'] if extension else []
        cflags = self.common + ext + ['-std=' + settings.get('GCC_C_LANGUAGE_STANDARD', 'gnu11')] + \
            ['-D' + d for d in defines] + includes + ['-Wall', '-Wno-unused-parameter']
        objdir = os.path.join(build, 'obj', name)
        objs, swift = [], []
        sources = [p for p, _, _ in target_files(self.project, name, 'PBXSourcesBuildPhase')]
        for path in sources + list(extra_sources):
            if path.endswith('.swift'):
                swift.append(os.path.join(SRCROOT, path))
            elif path.endswith(('.m', '.c')):
                o = os.path.join(objdir, obj_name('gen/' + os.path.basename(path) if os.path.isabs(path) else path))
                objs.append(o)
                self.cc(os.path.join(SRCROOT, path), o,
                        cflags + (['-fobjc-arc', '-fobjc-weak'] if path.endswith('.m') else []))
            # .defs (MiG) is compiled from its output: see fetch_apple_outputs
        if swift:
            o = os.path.join(objdir, name + '-swift.o')
            cmd = [tools.swiftc, '-target', TRIPLE, '-sdk', tools.sdk, '-resource-dir', tools.swift_resources,
                   '-module-name', settings['PRODUCT_NAME'],
                   '-swift-version', settings.get('SWIFT_VERSION', '5.0').split('.')[0],
                   '-O', '-wmo', '-g', '-parse-as-library', '-c',
                   '-file-prefix-map', SRCROOT + '=.', '-file-prefix-map', build + '=build',
                   '-import-objc-header', os.path.join(SRCROOT, settings['SWIFT_OBJC_BRIDGING_HEADER']),
                   '-module-cache-path', os.path.join(build, 'ModuleCache'),
                   '-Xcc', '-fmodules-cache-path=' + os.path.join(build, 'ModuleCache')]
            cmd += ['-application-extension'] if extension else []
            for d in defines:
                cmd += ['-Xcc', '-D' + d]
            for i in range(0, len(includes), 2):
                cmd += ['-Xcc', includes[i], '-Xcc', includes[i + 1]]
            self.cmd([o], swift, cmd + swift + ['-o', o], 'SWIFT ' + name)
            objs.append(o)
        exe = os.path.join(build, 'link', name, settings['EXECUTABLE_NAME'])
        link = [tools.swiftc, '-target', TRIPLE, '-sdk', tools.sdk, '-resource-dir', tools.swift_resources,
                '-use-ld=lld', '-ld-path=' + tools.linker, '-emit-executable', '-o', exe,
                # with -isysroot clang reads the SDK version for LC_BUILD_VERSION (else it is the deployment target)
                '-Xclang-linker', '-isysroot', '-Xclang-linker', tools.sdk,
                '-Xlinker', '-oso_prefix', '-Xlinker', build + '/', '-Xlinker', '-dead_strip']
        link += ['-application-extension'] if extension else []
        link += objs + list(extra_inputs)
        for flag in expand(settings.get('OTHER_LDFLAGS', ''), settings).split():
            link += ['-Xlinker', flag]
        for path in expand(settings.get('LD_RUNPATH_SEARCH_PATHS', ''), settings).split():
            link += ['-Xlinker', '-rpath', '-Xlinker', path]
        for path, _, _ in target_files(self.project, name, 'PBXFrameworksBuildPhase'):
            base = os.path.basename(path)
            if base.endswith('.framework'):
                link += ['-framework', base[:-len('.framework')]]
            elif base.endswith('.tbd'):
                link += ['-l' + base[len('lib'):-len('.tbd')]]
        link += ['-lsqlite3', '-lz', '-lxml2'] if not extension else []
        link += tools.builtins
        self.cmd([exe], objs + list(extra_inputs), link, 'LINK ' + name)
        return exe

    def write(self, defaults):
        self.lines.append('default ' + ' '.join(map(ninja_escape, defaults)))
        write_if_changed(os.path.join(self.build, 'build.ninja'), '\n'.join(self.lines) + '\n')


# --- bundles ----------------------------------------------------------------

def copy_resource(src, dst):
    if os.path.isdir(src):
        shutil.copytree(src, dst, symlinks=True, dirs_exist_ok=True)
    else:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)


def info_plist(tools, settings, extra=None):
    with open(os.path.join(SRCROOT, settings['INFOPLIST_FILE']), 'rb') as f:
        info = plistlib.load(f)

    def sub(v):
        if isinstance(v, str):
            return expand(v, settings)
        if isinstance(v, list):
            return [sub(x) for x in v]
        if isinstance(v, dict):
            return {k: sub(x) for k, x in v.items()}
        return v
    info = sub(info)
    family = [int(x) for x in settings.get('TARGETED_DEVICE_FAMILY', '1').replace(',', ' ').split()]
    # Keys Xcode adds when it processes the Info.plist for an iOS device build.
    info.update({
        'CFBundleSupportedPlatforms': ['iPhoneOS'],
        'MinimumOSVersion': MIN_IOS,
        'UIDeviceFamily': family,
        'UIRequiredDeviceCapabilities': [ARCH],
        'DTPlatformName': 'iphoneos',
        'DTPlatformVersion': tools.sdk_version,
        'DTSDKName': tools.sdk_name,
        'DTSDKBuild': tools.sdk_build,
        'DTPlatformBuild': tools.sdk_build,
    })
    info.update(extra or {})
    return info


def entitlements(settings, path, extra=None):
    with open(os.path.join(SRCROOT, settings['CODE_SIGN_ENTITLEMENTS']), 'rb') as f:
        ents = plistlib.load(f)
    ents = {k: ([expand(x, settings) for x in v] if isinstance(v, list) else v) for k, v in ents.items()}
    ents.update(extra or {})
    with open(path, 'wb') as f:
        plistlib.dump(ents, f)


def assemble_app(tools, settings, project, build, deps, exe, outputs, manifest):
    name = settings['PRODUCT_NAME'] + '.app'
    app = os.path.join(build, name)
    shutil.rmtree(app, ignore_errors=True)
    os.makedirs(app)
    shutil.copy2(exe, os.path.join(app, settings['EXECUTABLE_NAME']))
    # The "Compile JavaScript" phase: hterm_all.js, a resource below.
    hterm = os.path.join(deps, 'libapps', 'hterm', 'dist', 'js', 'hterm_all.js')
    if not os.path.exists(hterm):
        run([sys.executable, os.path.join(deps, 'libapps', 'hterm', 'bin', 'mkdist')],
            cwd=os.path.join(deps, 'libapps'), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for path, _, _ in target_files(project, APP_TARGET, 'PBXResourcesBuildPhase'):
        if path.endswith(('.storyboard', '.xcassets')):
            continue  # from the Apple tool outputs below
        src = os.path.normpath(os.path.join(SRCROOT, path)).replace(os.path.join(SRCROOT, 'deps'), deps)
        copy_resource(src, os.path.join(app, os.path.basename(path)))
    copy_resource(os.path.join(outputs, 'app'), app)
    if os.path.isdir(os.path.join(outputs, 'Frameworks', 'Rg.framework')):
        copy_resource(os.path.join(outputs, 'Frameworks', 'Rg.framework'),
                      os.path.join(app, 'Frameworks', 'Rg.framework'))

    # The project's other script phases: rootfs and APK repositories.
    env = dict(os.environ, BUILT_PRODUCTS_DIR=build, CONTENTS_FOLDER_PATH=name,
               ROOTFS_URL=settings['ROOTFS_URL'], ROOTFS_SHA256=settings['ROOTFS_SHA256'],
               ROOTFS_ARCH=settings.get('ROOTFS_ARCH', 'aarch64'), GUEST_ARCH=settings.get('GUEST_ARCH', 'arm64'))
    rootfs_cache = os.path.join(cache_dir(), 'rootfs', settings['ROOTFS_SHA256'] + '.tar.gz')
    if not os.path.exists(rootfs_cache):
        os.makedirs(os.path.dirname(rootfs_cache), exist_ok=True)
        run(['sh', os.path.join(SRCROOT, 'app', 'download-root.sh')], env=env)
        shutil.copy2(os.path.join(app, 'root.tar.gz'), rootfs_cache)
    with open(rootfs_cache, 'rb') as f:
        if hashlib.sha256(f.read()).hexdigest() != settings['ROOTFS_SHA256']:
            sys.exit('cached rootfs does not match ROOTFS_SHA256')
    shutil.copy2(rootfs_cache, os.path.join(app, 'root.tar.gz'))
    run([sys.executable, os.path.join(SRCROOT, 'app', 'gen_apk_repositories.py')], env=env)

    extra = manifest.get('icon_keys', {})
    with open(os.path.join(app, 'Info.plist'), 'wb') as f:
        plistlib.dump(info_plist(tools, settings, extra), f, fmt=plistlib.FMT_BINARY)
    with open(os.path.join(app, 'PkgInfo'), 'w') as f:
        f.write('APPL????')
    # As the IPA workflow: the kernel entitlements raise the memory limit and address space.
    entitlements(settings, os.path.join(build, 'app.entitlements'), {
        'com.apple.developer.kernel.increased-memory-limit': True,
        'com.apple.developer.kernel.extended-virtual-addressing': True,
    })
    return app


def assemble_appex(tools, settings, build, exe, outputs, app):
    appex = os.path.join(app, 'PlugIns', settings['PRODUCT_NAME'] + '.appex')
    os.makedirs(appex)
    shutil.copy2(exe, os.path.join(appex, settings['EXECUTABLE_NAME']))
    if os.path.isdir(os.path.join(outputs, 'widgets')):
        copy_resource(os.path.join(outputs, 'widgets'), appex)
    with open(os.path.join(appex, 'Info.plist'), 'wb') as f:
        plistlib.dump(info_plist(tools, settings), f, fmt=plistlib.FMT_BINARY)
    entitlements(settings, os.path.join(build, 'widgets.entitlements'))


def package(app, ipa, skip=()):
    tmp = ipa + '.tmp'
    root = os.path.dirname(app)
    with zipfile.ZipFile(tmp, 'w', zipfile.ZIP_DEFLATED) as z:
        for dirpath, dirnames, filenames in os.walk(app):
            rel = os.path.relpath(dirpath, app)
            dirnames[:] = sorted(d for d in dirnames if os.path.normpath(os.path.join(rel, d)) not in skip)
            for fn in sorted(filenames):
                full = os.path.join(dirpath, fn)
                info = zipfile.ZipInfo.from_file(full, os.path.join('Payload', os.path.relpath(full, root)))
                info.compress_type = zipfile.ZIP_DEFLATED
                with open(full, 'rb') as f:
                    z.writestr(info, f.read())
    os.replace(tmp, ipa)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('build_dir')
    ap.add_argument('--run', help='IPA build workflow run to take the Apple tool outputs from '
                    '(default: the cached copy for this tree, else the newest successful run on master)')
    ap.add_argument('--apple-outputs', help='a downloaded apple-outputs.tar instead of a workflow run')
    ap.add_argument('--bundle-id', help='ROOT_BUNDLE_IDENTIFIER (default: the project setting)')
    args = ap.parse_args()
    started = time.time()
    build = os.path.abspath(args.build_dir)
    os.makedirs(os.path.join(build, 'gen'), exist_ok=True)
    tools = Tools()
    deps = ensure_deps()
    outputs = fetch_apple_outputs(args.run, os.path.abspath(args.apple_outputs) if args.apple_outputs else None)
    with open(os.path.join(outputs, 'manifest.json')) as f:
        manifest = json.load(f)
    for name in ('mach_excServer.c', 'mach_excServer.h'):
        with open(os.path.join(outputs, 'mig', name), 'rb') as f:
            write_if_changed(os.path.join(build, 'gen', name), f.read())
    project = pbxproj.Project(os.path.join(SRCROOT, 'iSH.xcodeproj', 'project.pbxproj'))
    overrides = {'ROOT_BUNDLE_IDENTIFIER': args.bundle_id} if args.bundle_id else {}
    app_settings = target_settings(project, APP_TARGET, overrides)
    widget_settings = target_settings(project, WIDGET_TARGET, overrides)
    t0 = time.time()

    runtime = build_runtime(tools, app_settings, build, deps)
    t1 = time.time()
    n = Ninja(tools, project, build, deps)
    libarchive = n.libarchive()
    app_exe = n.target(APP_TARGET, app_settings, extra_sources=[os.path.join(build, 'gen', 'mach_excServer.c')],
                       extra_inputs=runtime + [libarchive])
    widget_exe = n.target(WIDGET_TARGET, widget_settings, extension=True)
    n.write([app_exe, widget_exe])
    run(['ninja', '-C', build], env=tools.env)
    t2 = time.time()
    app = assemble_app(tools, app_settings, project, build, deps, app_exe, outputs, manifest)
    assemble_appex(tools, widget_settings, build, widget_exe, outputs, app)
    product = app_settings['PRODUCT_NAME']
    package(app, os.path.join(build, product + '.ipa'), skip=('PlugIns',))
    package(app, os.path.join(build, product + '-widgets.ipa'))
    t3 = time.time()
    if not manifest.get('rg'):
        print('the Apple tool outputs have no Rg.framework: the IPAs leave it out')
    print(f'setup {t0 - started:.1f} s, runtime {t1 - t0:.1f} s, app and widgets {t2 - t1:.1f} s, '
          f'bundles {t3 - t2:.1f} s')
    print(f'wrote {product}.ipa and {product}-widgets.ipa in {build}')


if __name__ == '__main__':
    main()
