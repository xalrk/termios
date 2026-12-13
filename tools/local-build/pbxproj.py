"""Reads iSH.xcodeproj/project.pbxproj (an old-style ASCII property list).

Used by the local build to take source lists, resources, build phases and
build settings from the Xcode project instead of keeping copies of them.
"""
import re
import sys

_TOKEN = re.compile(r'''
    \s+ | //[^\n]* | /\*.*?\*/          # space and comments
  | (?P<str>"(?:[^"\\]|\\.)*")
  | (?P<word>[A-Za-z0-9_$+/:.\-]+)
  | (?P<punct>[{}()=;,])
''', re.S | re.X)

_ESC = {'n': '\n', 't': '\t', '"': '"', '\\': '\\', "'": "'"}


def _tokens(text):
    pos = 0
    while pos < len(text):
        m = _TOKEN.match(text, pos)
        if not m:
            raise ValueError(f'cannot parse at offset {pos}: {text[pos:pos + 40]!r}')
        pos = m.end()
        if m.group('str') is not None:
            yield re.sub(r'\\(.)', lambda e: _ESC.get(e.group(1), e.group(1)), m.group('str')[1:-1])
        elif m.group('word') is not None:
            yield m.group('word')
        elif m.group('punct') is not None:
            yield (m.group('punct'),)


def loads(text):
    if text.startswith('// !$*UTF8*$!'):
        text = text.split('\n', 1)[1]
    toks = list(_tokens(text))
    pos = 0

    def value():
        nonlocal pos
        t = toks[pos]
        pos += 1
        if t == ('{',):
            d = {}
            while toks[pos] != ('}',):
                k = value()
                assert toks[pos] == ('=',), toks[pos]
                pos += 1
                d[k] = value()
                assert toks[pos] == (';',), toks[pos]
                pos += 1
            pos += 1
            return d
        if t == ('(',):
            items = []
            while toks[pos] != (')',):
                items.append(value())
                if toks[pos] == (',',):
                    pos += 1
            pos += 1
            return items
        assert isinstance(t, str), t
        return t

    return value()


class Project:
    def __init__(self, path):
        with open(path, encoding='utf-8') as f:
            self.data = loads(f.read())
        self.objects = self.data['objects']
        self.root = self.objects[self.data['rootObject']]
        self._parents = {}
        for key, obj in self.objects.items():
            for child in obj.get('children', []):
                self._parents[child] = key

    def target(self, name):
        for key in self.root['targets']:
            t = self.objects[key]
            if t['name'] == name:
                return t
        raise KeyError(name)

    def path_of(self, key):
        """Path of a file reference relative to the project root (SOURCE_ROOT)."""
        parts = []
        while key in self.objects:
            obj = self.objects[key]
            tree = obj.get('sourceTree', '<group>')
            if obj.get('path'):
                parts.append(obj['path'])
            if tree != '<group>':
                if tree not in ('SOURCE_ROOT', 'SRCROOT'):
                    parts.append('$(' + tree + ')')
                break
            key = self._parents.get(key)
        return '/'.join(reversed(parts))

    def phases(self, target):
        for key in target['buildPhases']:
            yield self.objects[key]

    def phase_files(self, phase):
        """(path, file reference object, build file object) for each file of a phase."""
        for key in phase.get('files', []):
            bf = self.objects[key]
            ref_key = bf.get('fileRef') or bf.get('productRef')
            ref = self.objects.get(ref_key, {})
            if ref.get('isa') == 'PBXVariantGroup':
                for child in ref['children']:
                    yield self.path_of(child), self.objects[child], bf
            else:
                yield self.path_of(ref_key), ref, bf

    def config(self, target, name):
        lst = self.objects[target['buildConfigurationList']]
        for key in lst['buildConfigurations']:
            c = self.objects[key]
            if c['name'] == name:
                return c
        raise KeyError(name)

    def project_config(self, name):
        lst = self.objects[self.root['buildConfigurationList']]
        for key in lst['buildConfigurations']:
            c = self.objects[key]
            if c['name'] == name:
                return c
        raise KeyError(name)


if __name__ == '__main__':
    import json
    p = Project(sys.argv[1])
    t = p.target(sys.argv[2])
    out = {'productType': t.get('productType'), 'dependencies': [], 'phases': []}
    for dep in t.get('dependencies', []):
        d = p.objects[dep]
        out['dependencies'].append(p.objects.get(d.get('target'), {}).get('name'))
    for ph in p.phases(t):
        entry = {k: v for k, v in ph.items() if k not in ('files',)}
        entry['files'] = [path for path, _, _ in p.phase_files(ph)]
        out['phases'].append(entry)
    for cname in ('Release',):
        c = p.config(t, cname)
        out['config'] = c.get('buildSettings')
        base = c.get('baseConfigurationReference')
        out['baseConfiguration'] = p.path_of(base) if base else None
        pc = p.project_config(cname)
        out['projectConfig'] = pc.get('buildSettings')
        pbase = pc.get('baseConfigurationReference')
        out['projectBaseConfiguration'] = p.path_of(pbase) if pbase else None
    json.dump(out, sys.stdout, indent=1)
