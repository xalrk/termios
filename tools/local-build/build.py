#!/usr/bin/env python3
"""Builds the Termios app for iOS devices (arm64) without Xcode.

Uses the LLVM and Swift tools of a Swift toolchain, an iPhoneOS SDK with the
Xcode toolchain's runtime libraries (a Swift SDK bundle for Darwin, as made by
xtool), meson and ninja. Source lists, resources and the main build settings
are read from iSH.xcodeproj, so the Xcode project stays the one description
of the app.

Outputs in the build directory: Termios.app, Termios.ipa (unsigned) and
app.entitlements (for the signing step).

Xcode's Interface Builder, asset catalog, App Intents and MiG tools do not
exist outside macOS. Their outputs (compiled storyboards, Assets.car, the app
icon files, Metadata.appintents) are taken from an IPA built by Xcode, given
with --apple-outputs. Without MiG, app/hook.c is replaced by hook-stub.c, and
the VoiceOver workaround of app/AccessibilityFixes.m is not applied.

Environment:
  TERMIOS_SWIFT_TOOLCHAIN  Swift toolchain root (contains usr/bin/swiftc)
  TERMIOS_DARWIN_SDK       Darwin Swift SDK bundle (darwin.artifactbundle)
  TERMIOS_DEPS             directory with libarchive/ and libapps/ checked out
                           at the submodule commits (default: deps/ in the tree)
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
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import pbxproj  # noqa: E402

SRCROOT = os.path.dirname(os.path.dirname(HERE))
TARGET = 'iSH-ARM64'
CONFIGURATION = 'Release'
MIN_IOS = '15.0'
ARCH = 'arm64'
TRIPLE = f'{ARCH}-apple-ios{MIN_IOS}'


def env_path(name, default=None):
    value = os.environ.get(name, default)
    if not value:
        sys.exit(f'{name} is not set')
    return os.path.abspath(os.path.expanduser(value))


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
            value = value.strip()
            settings[name] = value


def expand(value, settings, depth=0):
    if depth > 10:
        return value
    out = _VAR.sub(lambda m: settings.get(m.group(1), ''), value)
    return out if out == value else expand(out, settings, depth + 1)


def target_settings(project):
    settings = {'SRCROOT': SRCROOT, 'CONFIGURATION': CONFIGURATION, 'PLATFORM_NAME': 'iphoneos',
                'TARGET_NAME': TARGET, 'DEVELOPMENT_LANGUAGE': 'en'}
    t = project.target(TARGET)
    for cfg in (project.project_config(CONFIGURATION), project.config(t, CONFIGURATION)):
        base = cfg.get('baseConfigurationReference')
        if base:
            read_xcconfig(os.path.join(SRCROOT, project.path_of(base)), settings)
        for k, v in cfg.get('buildSettings', {}).items():
            if k == 'DEVELOPMENT_TEAM':
                continue
            settings[k] = ' '.join(v) if isinstance(v, list) else v
    settings.setdefault('EXECUTABLE_NAME', settings['PRODUCT_NAME'])
    return settings


# --- helpers --------------------------------------------------------------

def run(cmd, **kw):
    print('+', ' '.join(shlex.quote(str(c)) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def ninja_escape(s):
    return s.replace('$', '$$').replace(' ', '$ ').replace(':', '$:')


def q(args):
    return ' '.join(shlex.quote(str(a)) for a in args)


def obj_name(path):
    return re.sub(r'[^A-Za-z0-9_.]', '_', path) + '.o'


class Tools:
    def __init__(self):
        tc = env_path('TERMIOS_SWIFT_TOOLCHAIN')
        bundle = env_path('TERMIOS_DARWIN_SDK')
        self.bin = os.path.join(tc, 'usr', 'bin')
        self.compat_lib = os.path.join(tc, 'compat-lib')
        info = json.load(open(os.path.join(bundle, 'swift-sdk.json')))
        triple = info['targetTriples'][f'{ARCH}-apple-ios']
        self.sdk = os.path.join(bundle, triple['sdkRootPath'])
        self.swift_resources = os.path.join(bundle, triple['swiftResourcesPath'])
        self.toolset_bin = os.path.join(bundle, 'toolset', 'bin')
        # compiler-rt builtins (__isPlatformVersionAtLeast for @available) from the Xcode toolchain
        clang_lib = os.path.join(os.path.dirname(self.swift_resources), 'clang')
        self.builtins = [os.path.join(clang_lib, v, 'lib', 'darwin', 'libclang_rt.ios.a')
                         for v in sorted(os.listdir(clang_lib))
                         if os.path.exists(os.path.join(clang_lib, v, 'lib', 'darwin', 'libclang_rt.ios.a'))][-1:]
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


# --- the runtime (meson) --------------------------------------------------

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
    if changed:
        with open(paths, 'w') as f:
            f.write(text)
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


# --- ninja file for libarchive and the app --------------------------------

def prefix_maps(build, deps, meson_dir=None):
    """Compiler flags that keep the paths of this machine out of __FILE__ and debug information."""
    pairs = [(deps, 'deps'), (build, 'build'), (SRCROOT, '.')]
    if meson_dir:
        pairs.insert(0, (os.path.relpath(SRCROOT, meson_dir), '.'))
    return ['-ffile-prefix-map=%s=%s' % pair for pair in pairs]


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


def write_ninja(tools, settings, project, build, deps, runtime_libs, use_stub_hook):
    t = project.target(TARGET)
    sources = []
    for phase in project.phases(t):
        if phase['isa'] == 'PBXSourcesBuildPhase':
            sources = [p for p, _, _ in project.phase_files(phase)]
    common = ['-target', TRIPLE, '-isysroot', tools.sdk, '-g', '-Os', '-fno-common'] + prefix_maps(build, deps) + [
              '-fmodules', '-fmodules-cache-path=' + os.path.join(build, 'ModuleCache')]
    defines = expand(settings.get('GCC_PREPROCESSOR_DEFINITIONS', ''), settings).split()
    defines += ['NS_BLOCK_ASSERTIONS=1', 'OBJC_OLD_DISPATCH_PROTOTYPES=0']
    includes = []
    for d in expand(settings.get('HEADER_SEARCH_PATHS', ''), settings).split():
        d = d.replace(os.path.join(SRCROOT, 'deps'), deps)
        includes += ['-I', d]
    for d in header_dirs(project):
        includes += ['-iquote', d]
    includes += ['-I', os.path.join(build, 'gen')]
    cflags = common + ['-std=' + settings.get('GCC_C_LANGUAGE_STANDARD', 'gnu11')] + \
        ['-D' + d for d in defines] + includes
    objc = ['-fobjc-arc', '-fobjc-weak']

    lines = [
        'ninja_required_version = 1.10',
        f'rule cc\n  command = {q([tools.clang])} $flags -MMD -MF $out.d -c $in -o $out\n'
        '  deps = gcc\n  depfile = $out.d\n  description = CC $in',
        f'rule ar\n  command = rm -f $out && {q([tools.ar])} crs $out $in\n  description = AR $out',
        'rule swiftc\n  command = $cmd\n  description = SWIFT $out',
        'rule link\n  command = $cmd\n  description = LINK $out',
    ]

    # libarchive, as deps/libarchive.xcodeproj builds it.
    la = pbxproj.Project(os.path.join(SRCROOT, 'deps', 'libarchive.xcodeproj', 'project.pbxproj'))
    la_t = la.target('libarchive')
    la_objs = []
    la_flags = common + ['-std=gnu11', '-w', '-DHAVE_CONFIG_H', '-DNS_BLOCK_ASSERTIONS=1',
                         '-I', os.path.join(deps, 'libarchive', 'libarchive'),
                         '-iquote', os.path.join(SRCROOT, 'deps')]
    for phase in la.phases(la_t):
        if phase['isa'] != 'PBXSourcesBuildPhase':
            continue
        for path, _, _ in la.phase_files(phase):
            src = os.path.join(deps, path)
            o = os.path.join(build, 'obj', 'libarchive', obj_name(path))
            la_objs.append(o)
            lines.append(f'build {ninja_escape(o)}: cc {ninja_escape(src)}\n  flags = {q(la_flags)}')
    libarchive = os.path.join(build, 'libarchive.a')
    lines.append(f'build {ninja_escape(libarchive)}: ar ' + ' '.join(map(ninja_escape, la_objs)))

    objs, swift_srcs = [], []
    warn = ['-Wall', '-Wno-unused-parameter']
    for path in sources:
        if path.endswith('.swift'):
            swift_srcs.append(os.path.join(SRCROOT, path))
            continue
        if path.endswith('.defs'):
            continue  # MiG: see the module docstring
        src = os.path.join(SRCROOT, path)
        if path == 'app/hook.c' and use_stub_hook:
            src = os.path.join(HERE, 'hook-stub.c')
        flags = cflags + warn + (objc if path.endswith('.m') else [])
        o = os.path.join(build, 'obj', 'app', obj_name(path))
        objs.append(o)
        lines.append(f'build {ninja_escape(o)}: cc {ninja_escape(src)}\n  flags = {q(flags)}')

    if swift_srcs:
        swift_o = os.path.join(build, 'obj', 'app', 'Termios-swift.o')
        swift_cmd = [tools.swiftc, '-target', TRIPLE, '-sdk', tools.sdk,
                     '-resource-dir', tools.swift_resources,
                     '-module-name', settings['PRODUCT_NAME'], '-swift-version',
                     settings.get('SWIFT_VERSION', '5.0').split('.')[0],
                     '-O', '-wmo', '-g', '-parse-as-library', '-c',
                     '-file-prefix-map', SRCROOT + '=.', '-file-prefix-map', build + '=build',
                     '-import-objc-header', os.path.join(SRCROOT, settings['SWIFT_OBJC_BRIDGING_HEADER']),
                     '-module-cache-path', os.path.join(build, 'ModuleCache'),
                     '-Xcc', '-fmodules-cache-path=' + os.path.join(build, 'ModuleCache')]
        for d in defines:
            swift_cmd += ['-Xcc', '-D' + d]
        for i in range(0, len(includes), 2):
            swift_cmd += ['-Xcc', includes[i], '-Xcc', includes[i + 1]]
        swift_cmd += swift_srcs + ['-o', swift_o]
        objs.append(swift_o)
        lines.append(f'build {ninja_escape(swift_o)}: swiftc ' + ' '.join(map(ninja_escape, swift_srcs)) +
                     f'\n  cmd = {q(swift_cmd)}')

    exe = os.path.join(build, 'link', settings['EXECUTABLE_NAME'])
    ldflags = expand(settings.get('OTHER_LDFLAGS', ''), settings).split()
    link = [tools.swiftc, '-target', TRIPLE, '-sdk', tools.sdk, '-resource-dir', tools.swift_resources,
            '-use-ld=lld', '-ld-path=' + tools.linker, '-emit-executable', '-o', exe,
            # with -isysroot clang reads the SDK version for LC_BUILD_VERSION (else it is the deployment target)
            '-Xclang-linker', '-isysroot', '-Xclang-linker', tools.sdk,
            '-Xlinker', '-oso_prefix', '-Xlinker', build + '/']
    link += objs + runtime_libs + [libarchive]
    for flag in ldflags:
        link += ['-Xlinker', flag]
    link += ['-Xlinker', '-dead_strip', '-Xlinker', '-rpath', '-Xlinker', '@executable_path/Frameworks',
             '-framework', 'CoreLocation', '-framework', 'SystemConfiguration',
             '-lbz2', '-liconv', '-lresolv', '-lsqlite3', '-lz', '-lxml2'] + tools.builtins
    lines.append(f'build {ninja_escape(exe)}: link ' + ' '.join(map(ninja_escape, objs + runtime_libs + [libarchive])) +
                 f'\n  cmd = {q(link)}')
    lines.append(f'default {ninja_escape(exe)}')
    path = os.path.join(build, 'build.ninja')
    text = '\n'.join(lines) + '\n'
    if not os.path.exists(path) or open(path).read() != text:
        with open(path, 'w') as f:
            f.write(text)
    return exe


# --- bundle ---------------------------------------------------------------

APPLE_OUTPUT_FILES = ('Assets.car', 'Metadata.appintents')


def apple_outputs(ipa_or_app, build):
    """Path of the .app inside an Xcode-built IPA (unpacked into the build directory) or the .app given."""
    if ipa_or_app.endswith('.app'):
        return ipa_or_app
    if os.path.isfile(ipa_or_app):
        dest = os.path.join(build, 'apple-outputs')
        shutil.rmtree(dest, ignore_errors=True)
        with zipfile.ZipFile(ipa_or_app) as z:
            for info in z.infolist():
                if os.path.isabs(info.filename) or '..' in info.filename.split('/'):
                    sys.exit(f'unsafe path in {ipa_or_app}: {info.filename}')
            z.extractall(dest)
        ipa_or_app = dest
    if os.path.isdir(ipa_or_app):
        for name in os.listdir(os.path.join(ipa_or_app, 'Payload')):
            if name.endswith('.app'):
                return os.path.join(ipa_or_app, 'Payload', name)
    sys.exit(f'no app found in {ipa_or_app}')


def copy_resource(src, dst):
    if os.path.isdir(src):
        shutil.copytree(src, dst, symlinks=True, dirs_exist_ok=True)
    else:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)


def info_plist(tools, settings, xcode_app):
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
        'UIRequiredDeviceCapabilities': ['arm64'],
        'DTPlatformName': 'iphoneos',
        'DTPlatformVersion': tools.sdk_version,
        'DTSDKName': tools.sdk_name,
        'DTSDKBuild': tools.sdk_build,
        'DTPlatformBuild': tools.sdk_build,
    })
    if xcode_app:
        # Keys actool adds for the app icon.
        with open(os.path.join(xcode_app, 'Info.plist'), 'rb') as f:
            xinfo = plistlib.load(f)
        for key in ('CFBundleIcons', 'CFBundleIcons~ipad'):
            if key in xinfo:
                info[key] = xinfo[key]
    return info


def assemble(tools, settings, project, build, deps, exe, xcode_app):
    name = settings['PRODUCT_NAME'] + '.app'
    app = os.path.join(build, name)
    contents = app
    os.makedirs(app, exist_ok=True)
    shutil.copy2(exe, os.path.join(app, settings['EXECUTABLE_NAME']))
    # The "Compile JavaScript" phase: hterm_all.js, a resource below.
    hterm = os.path.join(deps, 'libapps', 'hterm', 'dist', 'js', 'hterm_all.js')
    if not os.path.exists(hterm):
        run([sys.executable, os.path.join(deps, 'libapps', 'hterm', 'bin', 'mkdist')],
            cwd=os.path.join(deps, 'libapps'))
    t = project.target(TARGET)
    skipped = []
    for phase in project.phases(t):
        if phase['isa'] != 'PBXResourcesBuildPhase':
            continue
        for path, ref, _ in project.phase_files(phase):
            src = os.path.normpath(os.path.join(SRCROOT, path))
            src = src.replace(os.path.join(SRCROOT, 'deps'), deps)
            base = os.path.basename(path)
            if path.endswith('.storyboard'):
                parent = os.path.basename(os.path.dirname(path))
                rel = (parent + '/' if parent.endswith('.lproj') else '') + base + 'c'
                if xcode_app and os.path.isdir(os.path.join(xcode_app, rel)):
                    copy_resource(os.path.join(xcode_app, rel), os.path.join(contents, rel))
                else:
                    skipped.append(path)
                continue
            if path.endswith('.xcassets'):
                if xcode_app:
                    for f in os.listdir(xcode_app):
                        if f == 'Assets.car' or (f.startswith(settings['ASSETCATALOG_COMPILER_APPICON_NAME'])
                                                 and f.endswith('.png')):
                            copy_resource(os.path.join(xcode_app, f), os.path.join(contents, f))
                else:
                    skipped.append(path)
                continue
            if not os.path.exists(src):
                skipped.append(path)
                continue
            copy_resource(src, os.path.join(contents, base))
    if xcode_app and os.path.isdir(os.path.join(xcode_app, 'Metadata.appintents')):
        copy_resource(os.path.join(xcode_app, 'Metadata.appintents'), os.path.join(contents, 'Metadata.appintents'))

    # The project's other script phases: rootfs and APK repositories.
    env = dict(os.environ, BUILT_PRODUCTS_DIR=build, CONTENTS_FOLDER_PATH=name,
               ROOTFS_URL=settings['ROOTFS_URL'], ROOTFS_SHA256=settings['ROOTFS_SHA256'],
               ROOTFS_ARCH=settings.get('ROOTFS_ARCH', 'aarch64'), GUEST_ARCH=settings.get('GUEST_ARCH', 'arm64'))
    rootfs_cache = os.path.join(build, 'cache', settings['ROOTFS_SHA256'] + '.tar.gz')
    if not os.path.exists(rootfs_cache):
        os.makedirs(os.path.dirname(rootfs_cache), exist_ok=True)
        run(['sh', os.path.join(SRCROOT, 'app', 'download-root.sh')], env=env)
        shutil.copy2(os.path.join(app, 'root.tar.gz'), rootfs_cache)
    with open(rootfs_cache, 'rb') as f:
        if hashlib.sha256(f.read()).hexdigest() != settings['ROOTFS_SHA256']:
            sys.exit('cached rootfs does not match ROOTFS_SHA256')
    shutil.copy2(rootfs_cache, os.path.join(app, 'root.tar.gz'))
    run([sys.executable, os.path.join(SRCROOT, 'app', 'gen_apk_repositories.py')], env=env)

    with open(os.path.join(app, 'Info.plist'), 'wb') as f:
        plistlib.dump(info_plist(tools, settings, xcode_app), f, fmt=plistlib.FMT_BINARY)
    with open(os.path.join(app, 'PkgInfo'), 'w') as f:
        f.write('APPL????')

    with open(os.path.join(SRCROOT, settings['CODE_SIGN_ENTITLEMENTS']), 'rb') as f:
        ents = plistlib.load(f)
    ents = {k: ([expand(x, settings) for x in v] if isinstance(v, list) else v) for k, v in ents.items()}
    # As the CI IPA build: the kernel entitlements raise the memory limit and address space.
    ents['com.apple.developer.kernel.increased-memory-limit'] = True
    ents['com.apple.developer.kernel.extended-virtual-addressing'] = True
    with open(os.path.join(build, 'app.entitlements'), 'wb') as f:
        plistlib.dump(ents, f)
    return app, skipped


def package(app, ipa):
    tmp = ipa + '.tmp'
    with zipfile.ZipFile(tmp, 'w', zipfile.ZIP_DEFLATED) as z:
        root = os.path.dirname(app)
        for dirpath, dirnames, filenames in os.walk(app):
            dirnames.sort()
            for fn in sorted(filenames):
                full = os.path.join(dirpath, fn)
                arc = os.path.join('Payload', os.path.relpath(full, root))
                info = zipfile.ZipInfo.from_file(full, arc)
                info.compress_type = zipfile.ZIP_DEFLATED
                with open(full, 'rb') as f:
                    z.writestr(info, f.read())
    os.replace(tmp, ipa)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('build_dir')
    ap.add_argument('--apple-outputs', help='an Xcode-built Termios IPA, unpacked or not, or its .app')
    args = ap.parse_args()
    started = time.time()
    build = os.path.abspath(args.build_dir)
    os.makedirs(os.path.join(build, 'gen'), exist_ok=True)
    tools = Tools()
    deps = env_path('TERMIOS_DEPS', os.path.join(SRCROOT, 'deps'))
    project = pbxproj.Project(os.path.join(SRCROOT, 'iSH.xcodeproj', 'project.pbxproj'))
    settings = target_settings(project)
    xcode_app = apple_outputs(os.path.abspath(args.apple_outputs), build) if args.apple_outputs else None

    runtime = build_runtime(tools, settings, build, deps)
    t1 = time.time()
    exe = write_ninja(tools, settings, project, build, deps, runtime, use_stub_hook=True)
    run(['ninja', '-C', build], env=tools.env)
    t2 = time.time()
    app = os.path.join(build, settings['PRODUCT_NAME'] + '.app')
    shutil.rmtree(app, ignore_errors=True)
    app, skipped = assemble(tools, settings, project, build, deps, exe, xcode_app)
    ipa = os.path.join(build, settings['PRODUCT_NAME'] + '.ipa')
    package(app, ipa)
    t3 = time.time()
    for path in skipped:
        print(f'not in the bundle: {path}')
    print(f'runtime {t1 - started:.1f} s, app {t2 - t1:.1f} s, bundle {t3 - t2:.1f} s')
    print(f'wrote {ipa}')


if __name__ == '__main__':
    main()
