// The diff parser and word highlights of app/GuestDiffView.js (termios diff),
// run with node --test. The page itself is checked in headless Chromium by
// tests/terminal/diff_view_browser.js.

'use strict';

const test = require('node:test');
const assert = require('node:assert');
const diff = require('../../app/GuestDiffView.js');

const sample = [
    'diff --git a/src/main.c b/src/main.c',
    'index 83db48f..bf269f4 100644',
    '--- a/src/main.c',
    '+++ b/src/main.c',
    '@@ -1,4 +1,5 @@ int main(void)',
    ' #include <stdio.h>',
    '-int x = 1;',
    '+int x = 2;',
    '+int y = 3;',
    ' ',
    ' int main(void) {',
    '\\ No newline at end of file',
    'diff --git a/old name.txt b/new name.txt',
    'similarity index 90%',
    'rename from old name.txt',
    'rename to new name.txt',
    'index 1111111..2222222 100644',
    '--- a/old name.txt',
    '+++ b/new name.txt',
    '@@ -1 +1 @@',
    '-a',
    '+b',
    'diff --git a/run.sh b/run.sh',
    'old mode 100644',
    'new mode 100755',
    'diff --git a/logo.png b/logo.png',
    'new file mode 100644',
    'index 0000000..3333333',
    'Binary files /dev/null and b/logo.png differ',
    'diff --git a/gone.txt b/gone.txt',
    'deleted file mode 100644',
    'index 4444444..0000000',
    '--- a/gone.txt',
    '+++ /dev/null',
    '@@ -1,2 +0,0 @@',
    '--- not a header',
    '-+++ nor this',
    '',
].join('\n');

test('files, statuses, paths and counts', () => {
    const {files} = diff.parse(sample);
    assert.strictEqual(files.length, 5);
    const [main, renamed, mode, binary, gone] = files;
    assert.deepStrictEqual([main.oldPath, main.newPath, main.status, main.additions, main.deletions],
        ['src/main.c', 'src/main.c', 'modified', 2, 1]);
    assert.strictEqual(main.hunks[0].section, 'int main(void)');
    assert.deepStrictEqual(main.hunks[0].lines.map((l) => [l.type, l.oldNo, l.newNo]),
        [['ctx', 1, 1], ['del', 2, null], ['add', null, 2], ['add', null, 3], ['ctx', 3, 4], ['ctx', 4, 5]]);
    assert.strictEqual(main.hunks[0].lines[5].noNewline, true);
    assert.deepStrictEqual([renamed.oldPath, renamed.newPath, renamed.status, renamed.similarity],
        ['old name.txt', 'new name.txt', 'renamed', 90]);
    assert.deepStrictEqual([mode.oldMode, mode.newMode, mode.hunks.length], ['100644', '100755', 0]);
    assert.deepStrictEqual([binary.status, binary.binary, binary.newPath], ['added', true, 'logo.png']);
    assert.deepStrictEqual([gone.status, gone.oldPath, gone.deletions], ['deleted', 'gone.txt', 2]);
    // Removed lines that look like headers belong to the hunk.
    assert.deepStrictEqual(gone.hunks[0].lines.map((l) => l.text), ['-- not a header', '+++ nor this']);
});

test('quoted paths with escapes and UTF-8', () => {
    const text = [
        'diff --git "a/tab\\there" "b/caf\\303\\251"',
        'similarity index 100%',
        'rename from "tab\\there"',
        'rename to "caf\\303\\251"',
    ].join('\n');
    const [file] = diff.parse(text).files;
    assert.deepStrictEqual([file.oldPath, file.newPath, file.status], ['tab\there', 'caf\u00e9', 'renamed']);
    assert.strictEqual(diff.unquote('"a\\"b\\\\c"'), 'a"b\\c');
    assert.strictEqual(diff.unquote('plain'), 'plain');
});

test('plain diff -u with dates and several files', () => {
    const text = [
        '--- one.txt\t2026-01-01 10:00:00.000000000 +0000',
        '+++ one.txt\t2026-01-02 10:00:00.000000000 +0000',
        '@@ -1,2 +1,2 @@',
        ' same',
        '-old',
        '+new',
        '--- two.txt\t2026-01-01',
        '+++ two.txt\t2026-01-02',
        '@@ -5 +5,2 @@',
        ' x',
        '+y',
    ].join('\r\n');
    const {files} = diff.parse(text);
    assert.deepStrictEqual(files.map((f) => [f.newPath, f.additions, f.deletions]), [['one.txt', 1, 1], ['two.txt', 1, 0]]);
    assert.deepStrictEqual(files[1].hunks[0].lines.map((l) => [l.oldNo, l.newNo]), [[5, 5], [null, 6]]);
});

test('GIT binary patch data is skipped', () => {
    const text = [
        'diff --git a/x.bin b/x.bin',
        'index 1..2 100644',
        'GIT binary patch',
        'literal 12',
        'zcmZ?wbhEHbRA2xC7Z(5j',
        '',
        'literal 0',
        'HcmV?d00001',
        '',
        'diff --git a/y.txt b/y.txt',
        '--- a/y.txt',
        '+++ b/y.txt',
        '@@ -1 +1 @@',
        '-1',
        '+2',
    ].join('\n');
    const {files} = diff.parse(text);
    assert.deepStrictEqual(files.map((f) => [f.newPath, f.binary, f.hunks.length]), [['x.bin', true, 0], ['y.txt', false, 1]]);
});

test('malformed and hostile input does not throw', () => {
    for (const text of [undefined, null, '', '@@ -1 +1 @@\n-x', 'diff --git\n', '--- a\n+++ b\n@@ -a,b +c,d @@\n',
        '--- a\n+++ b\n@@ -1,1000000 +1,1000000 @@\n x\n', '\u0000\u0001\ud800<script>alert(1)</script>']) {
        assert.doesNotThrow(() => diff.parse(text));
    }
    const {files} = diff.parse('--- a/x\n+++ b/x\n@@ -1 +1 @@\n-<script>alert(1)</script>\n+<img src=x onerror=alert(1)>\n');
    assert.strictEqual(files[0].hunks[0].lines[1].text, '<img src=x onerror=alert(1)>');
});

test('a huge diff parses in reasonable time', () => {
    const lines = ['diff --git a/big b/big', '--- a/big', '+++ b/big', '@@ -1,100000 +1,100000 @@'];
    for (let i = 0; i < 100000; i++)
        lines.push(i % 10 === 0 ? `-line ${i}` : i % 10 === 1 ? `+line ${i} changed` : ` line ${i}`);
    const started = Date.now();
    const {files} = diff.parse(lines.join('\n'));
    assert.ok(Date.now() - started < 3000);
    assert.strictEqual(files[0].lineCount, 100000);
});

test('word differences', () => {
    const [a, b] = diff.wordDiff('int x = 1;', 'int x = 2;');
    assert.deepStrictEqual(a, [['int x = ', false], ['1', true], [';', false]]);
    assert.deepStrictEqual(b, [['int x = ', false], ['2', true], [';', false]]);
    assert.strictEqual(diff.wordDiff('completely', 'different'), null);
    assert.strictEqual(diff.wordDiff('x'.repeat(5000), 'x'.repeat(5000) + 'y'), null);
    assert.deepStrictEqual(diff.tokenize('caf\u00e9 = na\u00efve(2)'), ['caf\u00e9', ' ', '=', ' ', 'na\u00efve', '(', '2', ')']);
});

test('removed and added lines pair up; long unchanged runs collapse', () => {
    const lines = [{type: 'del', text: 'a'}, {type: 'del', text: 'b'}, {type: 'add', text: 'A'}, {type: 'ctx', text: 'c'}];
    const rows = diff.pairRows(lines);
    assert.deepStrictEqual(rows.map((r) => [r.left && r.left.text, r.right && r.right.text]), [['a', 'A'], ['b', null], ['c', 'c']]);
    const items = Array.from({length: 20}, (_, i) => ({type: i === 10 ? 'add' : 'ctx'}));
    const parts = diff.segments(items, (l) => l.type === 'ctx');
    assert.deepStrictEqual(parts.map((p) => (p.show ? `show ${p.show.length}` : `hidden ${p.hidden.length}`)),
        ['show 0', 'hidden 7', 'show 3', 'show 1', 'show 3', 'hidden 6', 'show 0']);
});

test('theme colours are checked before use', () => {
    const vars = diff.themeVariables({dark: true, background: '#000000', red: 'red; background: url(x)', green: '#0f0'});
    assert.strictEqual(vars['--bg'], '#000000');
    assert.strictEqual(vars['--red'], '#cc6352');
    assert.strictEqual(vars['--green'], '#0f0');
    assert.ok(/^rgba\(0, 255, 0, /.test(vars['--green-bg']));
    assert.strictEqual(diff.themeVariables(null)['--bg'], '#12141a');
});

test('the script can be inlined in a page', () => {
    const source = require('node:fs').readFileSync(require.resolve('../../app/GuestDiffView.js'), 'utf8');
    assert.ok(!/<\/script/i.test(source) && !/<!--/.test(source));
});
