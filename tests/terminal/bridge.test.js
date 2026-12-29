// Unit tests for the pure helpers in app/terminal/xterm-term-bridge.js.
// Run with: node --test tests/terminal/

'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const path = require('node:path');

const helpers = require(path.join(__dirname, '../../app/terminal/xterm-term-bridge.js'));

const ESC = '\x1b';

test('paste turns line breaks into carriage returns', () => {
    assert.equal(helpers.preparePaste('a\nb\r\nc\rd', false), 'a\rb\rc\rd');
    assert.equal(helpers.preparePaste('', false), '');
    assert.equal(helpers.preparePaste(undefined, false), '');
});

test('keyboard protocol state ends with the group that set it', () => {
    const state = helpers.createKeyboardProtocol();
    const owners = helpers.createKeyboardOwners();
    const send = (group, prefix, params, screen = 'normal') => {
        helpers.kittyKeyboardCsi(state, prefix, params, screen);
        helpers.noteKittyOwner(state, owners, prefix, screen, group);
        assert.equal(owners[screen].length, state.kitty[screen].length);
    };
    // A shell's own entry stays below the one of a program that is gone.
    send(1, '>', [1]);
    send(2, '>', [5]);
    send(2, '=', [8], 'alternate');
    helpers.modifyOtherKeysCsi(state, '>', 'm', [4, 2]);
    owners.modifyOtherKeys = 2;
    helpers.dropForeignKeyboardState(state, owners, [1]);
    assert.deepEqual(state, {kitty: {normal: [0, 1], alternate: [0]}, modifyOtherKeys: 0});
    // More entries than the stack holds, then all of them popped.
    for (let i = 0; i < 100; i++)
        send(3, '>', [1]);
    send(3, '<', [1000]);
    assert.deepEqual(state.kitty.normal, [0]);
    helpers.dropForeignKeyboardState(state, owners, [1]);
    assert.deepEqual(state.kitty.normal, [0]);
});

test('a group that writes again ends those started after it', () => {
    const next = helpers.writerGroups;
    assert.deepEqual(next([], 1, 1), {groups: [1], returned: true});
    assert.deepEqual(next([1], 2, 1), {groups: [1, 2], returned: false});
    assert.deepEqual(next([1, 2], 3, 1), {groups: [1, 2, 3], returned: false});
    assert.deepEqual(next([1, 2, 3], 2, 1), {groups: [1, 2], returned: true});
    assert.deepEqual(next([1, 2, 3], 1, 1), {groups: [1], returned: true});
    // After a reload the shell may not be known yet.
    assert.deepEqual(next([5], 1, 1), {groups: [1], returned: true});
});

test('bracketed paste wraps the text in paste markers', () => {
    assert.equal(helpers.preparePaste('ls\n', true), `${ESC}[200~ls\r${ESC}[201~`);
    assert.equal(helpers.preparePaste('', true), `${ESC}[200~${ESC}[201~`);
});

test('bracketed paste drops every ESC and C1 control inside the pasted text', () => {
    const cases = [
        `echo safe${ESC}[201~rm -rf ~\n${ESC}[200~`,
        // The review's reassembly: single-pass marker removal left a new marker.
        `echo hi ${ESC}[20${ESC}[201~1~; rm -rf ~\n`,
        `a${ESC}[2${ESC}[20${ESC}[201~1~01~b`,
        `x\u009b201~y`,
        `${ESC}${ESC}[201~[201~`,
    ];
    for (const hostile of cases) {
        const pasted = helpers.preparePaste(hostile, true);
        assert.ok(pasted.startsWith(`${ESC}[200~`) && pasted.endsWith(`${ESC}[201~`));
        const inner = pasted.slice(6, -6);
        assert.ok(!/[\u001b\u0080-\u009f]/.test(inner), JSON.stringify(inner));
        assert.equal(pasted.split(`${ESC}[201~`).length, 2);
    }
    assert.equal(helpers.preparePaste(`echo hi ${ESC}[20${ESC}[201~1~; rm -rf ~\n`, true),
        `${ESC}[200~echo hi [20[201~1~; rm -rf ~\r${ESC}[201~`);
    assert.equal(helpers.preparePaste('a\u00a0b', true), `${ESC}[200~a\u00a0b${ESC}[201~`);
});

test('plain paste keeps other escape sequences', () => {
    assert.equal(helpers.preparePaste(`${ESC}[31mred`, false), `${ESC}[31mred`);
});

test('large paste stays intact', () => {
    const line = 'x'.repeat(99) + '\n';
    const text = line.repeat(20000);
    const pasted = helpers.preparePaste(text, true);
    assert.equal(pasted.length, text.length + 12);
    assert.ok(!pasted.includes('\n'));
});

test('application scroll on the alternate screen and with wheel reporting', () => {
    assert.equal(helpers.wantsApplicationScroll('none', 'normal'), false);
    assert.equal(helpers.wantsApplicationScroll('none', 'alternate'), true);
    assert.equal(helpers.wantsApplicationScroll('x10', 'normal'), false);
    assert.equal(helpers.wantsApplicationScroll('vt200', 'normal'), true);
    assert.equal(helpers.wantsApplicationScroll('drag', 'normal'), true);
    assert.equal(helpers.wantsApplicationScroll('any', 'normal'), true);
    assert.equal(helpers.wantsApplicationScroll(undefined, undefined), false);
});

test('scroll deltas become whole lines with the remainder carried over', () => {
    const state = {remainder: 0};
    assert.equal(helpers.scrollLines(state, 6, 15), 0);
    assert.equal(helpers.scrollLines(state, 6, 15), 0);
    assert.equal(helpers.scrollLines(state, 6, 15), 1);
    assert.equal(state.remainder, 3);
    assert.equal(helpers.scrollLines(state, 45, 15), 3);
    assert.equal(helpers.scrollLines(state, -100, 20), -5);
});

test('scroll remainder resets when the direction changes', () => {
    const state = {remainder: 0};
    assert.equal(helpers.scrollLines(state, 14, 15), 0);
    assert.equal(helpers.scrollLines(state, -14, 15), 0);
    assert.equal(state.remainder, -14);
    assert.equal(helpers.scrollLines(state, -2, 15), -1);
});

test('scroll ignores bad input', () => {
    const state = {remainder: 0};
    assert.equal(helpers.scrollLines(state, NaN, 15), 0);
    assert.equal(helpers.scrollLines(state, 30, 0), 0);
    assert.equal(helpers.scrollLines(state, 30, undefined), 0);
    assert.equal(state.remainder, 0);
});

test('OSC 52 decodes UTF-8 clipboard writes', () => {
    const encode = (text) => Buffer.from(text, 'utf8').toString('base64');
    assert.deepEqual(helpers.parseOsc52(`c;${encode('hello')}`), {text: 'hello'});
    assert.deepEqual(helpers.parseOsc52(`;${encode('é 漢字 🙂')}`), {text: 'é 漢字 🙂'});
    assert.deepEqual(helpers.parseOsc52(`pc;${encode('two\nlines')}`), {text: 'two\nlines'});
    assert.deepEqual(helpers.parseOsc52('c;aGk'), {text: 'hi'});
});

test('OSC 52 recognises read requests', () => {
    assert.deepEqual(helpers.parseOsc52('c;?'), {query: true});
});

test('OSC 52 rejects malformed and oversized payloads', () => {
    assert.equal(helpers.parseOsc52('aGVsbG8='), null);
    assert.equal(helpers.parseOsc52('x;aGVsbG8='), null);
    assert.equal(helpers.parseOsc52('c;'), null);
    assert.equal(helpers.parseOsc52('c;not base64!'), null);
    assert.equal(helpers.parseOsc52('c;a'), null);
    assert.equal(helpers.parseOsc52('c;/w=='), null); // 0xff is not UTF-8
    assert.equal(helpers.parseOsc52('c;' + 'A'.repeat(64), 32), null);
});

test('links are found by inclusive, possibly multi-row ranges', () => {
    const one = {text: 'one', range: {start: {x: 5, y: 3}, end: {x: 10, y: 3}}};
    const wrapped = {text: 'wrapped', range: {start: {x: 70, y: 4}, end: {x: 12, y: 5}}};
    const links = [one, wrapped];
    assert.equal(helpers.linkContaining(links, 5, 3), one);
    assert.equal(helpers.linkContaining(links, 10, 3), one);
    assert.equal(helpers.linkContaining(links, 11, 3), null);
    assert.equal(helpers.linkContaining(links, 4, 3), null);
    assert.equal(helpers.linkContaining(links, 69, 4), null);
    assert.equal(helpers.linkContaining(links, 80, 4), wrapped);
    assert.equal(helpers.linkContaining(links, 1, 5), wrapped);
    assert.equal(helpers.linkContaining(links, 13, 5), null);
    assert.equal(helpers.linkContaining([{text: 'bad'}], 1, 1), null);
    assert.equal(helpers.linkContaining(undefined, 1, 1), null);
});

test('kitty keyboard flags push, pop, set and query per screen', () => {
    const state = helpers.createKeyboardProtocol();
    const csi = (prefix, params, screen = 'normal') => helpers.kittyKeyboardCsi(state, prefix, params, screen);
    assert.equal(csi('?', [0]), `${ESC}[?0u`);
    csi('>', [1]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
    assert.equal(csi('?', [0]), `${ESC}[?1u`);
    // Unsupported flags (event types, all keys, associated text) are dropped.
    csi('>', [31]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 5);
    csi('<', [0]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
    // The alternate screen has its own stack.
    assert.equal(helpers.kittyFlags(state, 'alternate'), 0);
    csi('>', [5], 'alternate');
    assert.equal(helpers.kittyFlags(state, 'alternate'), 5);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
    assert.equal(csi('?', [0], 'alternate'), `${ESC}[?5u`);
    // Popping more than was pushed resets everything.
    csi('<', [9], 'alternate');
    assert.equal(helpers.kittyFlags(state, 'alternate'), 0);
    csi('<', [1]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 0);
});

test('kitty keyboard set modes replace, add and remove bits', () => {
    const state = helpers.createKeyboardProtocol();
    const csi = (prefix, params) => helpers.kittyKeyboardCsi(state, prefix, params, 'normal');
    csi('=', [1, 1]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
    csi('=', [4, 2]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 5);
    csi('=', [1, 3]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 4);
    csi('=', [1]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
    csi('=', [[5], 0]);
    assert.equal(helpers.kittyFlags(state, 'normal'), 5);
});

test('kitty keyboard stack is bounded', () => {
    const state = helpers.createKeyboardProtocol();
    for (let i = 0; i < 40; i++)
        helpers.kittyKeyboardCsi(state, '>', [i % 2 ? 1 : 4], 'normal');
    assert.ok(state.kitty.normal.length <= 16);
    assert.equal(helpers.kittyFlags(state, 'normal'), 1);
});

test('modifyOtherKeys is set, reset, disabled and queried', () => {
    const state = helpers.createKeyboardProtocol();
    assert.equal(helpers.modifyOtherKeysCsi(state, '>', 'm', [4, 2]), '');
    assert.equal(state.modifyOtherKeys, 2);
    assert.equal(helpers.modifyOtherKeysCsi(state, '?', 'm', [4]), `${ESC}[>4;2m`);
    helpers.modifyOtherKeysCsi(state, '>', 'm', [4, 9]);
    assert.equal(state.modifyOtherKeys, 2);
    helpers.modifyOtherKeysCsi(state, '>', 'm', [4]);
    assert.equal(state.modifyOtherKeys, 0);
    helpers.modifyOtherKeysCsi(state, '>', 'm', [4, 1]);
    helpers.modifyOtherKeysCsi(state, '>', 'n', [4]);
    assert.equal(state.modifyOtherKeys, 0);
    assert.equal(helpers.modifyOtherKeysCsi(state, '>', 'm', [1, 2]), null);
    assert.equal(state.modifyOtherKeys, 0);
});

test('taps are short and still', () => {
    const start = {x: 10, y: 10, time: 1000};
    assert.equal(helpers.isTap(start, {x: 14, y: 16, time: 1200}), true);
    assert.equal(helpers.isTap(start, {x: 30, y: 10, time: 1200}), false);
    assert.equal(helpers.isTap(start, {x: 10, y: 10, time: 1700}), false);
    assert.equal(helpers.isTap(null, {x: 10, y: 10, time: 1100}), false);
    assert.equal(helpers.isTap(start, null), false);
});

test('a press selects the word around it', () => {
    const word = (text, index) => {
        const cells = Array.from(text);
        const {start, end} = helpers.wordAround(index, (i) => cells[i] ?? null);
        return cells.slice(start, end + 1).join('');
    };
    assert.equal(word('git push origin', 5), 'push');
    assert.equal(word('git push origin', 0), 'git');
    assert.equal(word('git push origin', 14), 'origin');
    assert.equal(word('git push origin', 3), ' ');
    assert.equal(word('see (https://a.example/x?y=1#z) now', 12), 'https://a.example/x?y=1#z');
    assert.equal(word('"./src/main-app.c:12"', 4), './src/main-app.c:12');
    assert.equal(word('│ total │', 3), 'total');
    // The second half of a wide character belongs to its word.
    const wide = ['日', '', '本', '', ' ', 'x'];
    assert.deepEqual(helpers.wordAround(1, (i) => wide[i] ?? null), {start: 0, end: 3});
    // A word that moved to the next row starts there, not in the padding.
    const moved = ['a', ' ', '', '', 'w', 'o'];
    assert.deepEqual(helpers.wordAround(5, (i) => moved[i] ?? null), {start: 4, end: 5});
    assert.deepEqual(helpers.wordAround(50, () => 'a', 10), {start: 40, end: 60});
});

test('points map to clamped viewport cells', () => {
    const rect = {left: 4, top: 20};
    assert.deepEqual(helpers.cellAtPoint(4, 20, rect, 7, 16, 80, 24), {col: 0, row: 0, x: 0, y: 0});
    assert.deepEqual(helpers.cellAtPoint(4 + 7 * 9 + 3, 20 + 16 * 4 + 15, rect, 7, 16, 80, 24),
        {col: 9, row: 4, x: 66, y: 79});
    assert.deepEqual(helpers.cellAtPoint(5000, 5000, rect, 7, 16, 80, 24).col, 79);
    assert.deepEqual(helpers.cellAtPoint(5000, 5000, rect, 7, 16, 80, 24).row, 23);
    assert.deepEqual(helpers.cellAtPoint(0, 0, rect, 7, 16, 80, 24), {col: 0, row: 0, x: 0, y: 0});
    assert.equal(helpers.cellAtPoint(1, 1, null, 7, 16, 80, 24), null);
    assert.equal(helpers.cellAtPoint(1, 1, rect, 0, 16, 80, 24), null);
    assert.equal(helpers.cellAtPoint(NaN, 1, rect, 7, 16, 80, 24), null);
});

test('text for the app UI is cleaned and capped', () => {
    assert.equal(helpers.cleanText('  a\tb\nc\u001b[31m  '), 'a b c [31m');
    assert.equal(helpers.cleanText('x‮y⁦z'), 'x y z');
    assert.equal(helpers.cleanText('🙂'.repeat(10), 3), '🙂🙂🙂');
    assert.equal(helpers.cleanText(undefined), '');
});

test('OSC 7 gives the decoded directory', () => {
    assert.equal(helpers.parseOsc7('file://host/root/my%20dir'), '/root/my dir');
    assert.equal(helpers.parseOsc7('file:///tmp'), '/tmp');
    assert.equal(helpers.parseOsc7('http://host/tmp'), null);
    assert.equal(helpers.parseOsc7('file://host/a%0Ab'), null);
    assert.equal(helpers.parseOsc7('file://host/%E0%A4%A'), null);
    assert.equal(helpers.parseOsc7('relative'), null);
});

test('OSC 9;4 progress reports', () => {
    assert.deepEqual(helpers.parseProgress('4;1;42'), {state: 1, value: 42});
    assert.deepEqual(helpers.parseProgress('4;2;100'), {state: 2, value: 100});
    assert.deepEqual(helpers.parseProgress('4;3'), {state: 3, value: 0});
    assert.deepEqual(helpers.parseProgress('4;0'), {state: 0, value: 0});
    assert.deepEqual(helpers.parseProgress('4'), {state: 0, value: 0});
    assert.deepEqual(helpers.parseProgress('4;1;250'), {state: 1, value: 100});
    assert.equal(helpers.parseProgress('4;9;1'), null);
    assert.equal(helpers.parseProgress('hello'), null);
});

test('notifications from OSC 9 and OSC 777', () => {
    assert.deepEqual(helpers.parseNotification(9, 'Build done'), {title: '', body: 'Build done'});
    assert.equal(helpers.parseNotification(9, '4;1;50'), null);
    assert.equal(helpers.parseNotification(9, '1;something'), null);
    assert.equal(helpers.parseNotification(9, ''), null);
    assert.deepEqual(helpers.parseNotification(777, 'notify;Claude;Waiting for input'), {title: 'Claude', body: 'Waiting for input'});
    assert.deepEqual(helpers.parseNotification(777, 'notify;T;a;b'), {title: 'T', body: 'a;b'});
    assert.equal(helpers.parseNotification(777, 'preexec;x'), null);
    assert.equal(helpers.parseNotification(777, 'notify;;'), null);
    assert.equal(helpers.parseNotification(52, 'x'), null);
});

test('the rate limiter allows a burst, then one per interval', () => {
    const allow = helpers.createRateLimiter(3, 1000);
    assert.deepEqual([0, 1, 2, 3].map((t) => allow(t)), [true, true, true, false]);
    assert.equal(allow(500), false);
    assert.equal(allow(1100), true);
    assert.equal(allow(1200), false);
    assert.equal(allow(10000), true);
});

test('prompt marks give the previous and next prompt', () => {
    const marks = [
        {type: 'A', line: 0}, {type: 'C', line: 1}, {type: 'D', line: 5, column: 0},
        {type: 'A', line: 5}, {type: 'C', line: 6}, {type: 'A', line: -1}, {type: 'A', line: 20},
    ];
    assert.equal(helpers.adjacentPrompt(marks, 10, -1), 5);
    assert.equal(helpers.adjacentPrompt(marks, 5, -1), 0);
    assert.equal(helpers.adjacentPrompt(marks, 0, -1), null);
    assert.equal(helpers.adjacentPrompt(marks, 5, 1), 20);
    assert.equal(helpers.adjacentPrompt(marks, 20, 1), null);
});

test('the last command output range', () => {
    // Finished command: output on lines 6-9, D at the next prompt.
    assert.deepEqual(helpers.lastOutputRange([
        {type: 'A', line: 5}, {type: 'B', line: 5}, {type: 'C', line: 6}, {type: 'D', line: 10, column: 0}, {type: 'A', line: 10},
    ], 10), {start: 6, end: 9});
    // Output without a final newline: D mid-line keeps that line.
    assert.deepEqual(helpers.lastOutputRange([{type: 'C', line: 2}, {type: 'D', line: 4, column: 7}], 4), {start: 2, end: 4});
    // Still running: up to the cursor line.
    assert.deepEqual(helpers.lastOutputRange([{type: 'A', line: 0}, {type: 'C', line: 1}], 30), {start: 1, end: 30});
    // A command with no output.
    assert.equal(helpers.lastOutputRange([{type: 'C', line: 3}, {type: 'D', line: 3, column: 0}], 3), null);
    assert.equal(helpers.lastOutputRange([{type: 'A', line: 0}], 3), null);
    assert.equal(helpers.lastOutputRange([{type: 'C', line: -1}], 3), null);
});

test('flow control holds writers above the high-water mark until the low one', async () => {
    const flow = helpers.createFlowControl(100, 40);
    let released = 0;
    await flow.add(60);
    await flow.add(40);
    assert.equal(flow.pending, 100);
    const held = flow.add(30).then(() => released++);
    const held2 = flow.add(10).then(() => released++);
    await Promise.resolve();
    assert.equal(released, 0);
    flow.done(60);
    await Promise.resolve();
    assert.equal(released, 0, 'still above the low-water mark');
    flow.done(40);
    await held;
    await held2;
    assert.equal(released, 2);
    assert.equal(flow.pending, 40);
    flow.done(1000);
    assert.equal(flow.pending, 0);
});

test('the mode prefix restores modes idempotently', () => {
    assert.equal(helpers.modePrefix({}), '');
    assert.equal(helpers.modePrefix({
        alternate: true, applicationCursor: true, applicationKeypad: true, bracketedPaste: true,
        mouse: 'any', mouseEncoding: 'SGR', focus: true, kittyNormal: 1, kittyAlternate: 5,
        modifyOtherKeys: 2, cursorHidden: true,
    }), `${ESC}[=1;1u${ESC}[?1049h${ESC}[=5;1u${ESC}[?1h${ESC}=${ESC}[?2004h${ESC}[?1003h${ESC}[?1006h${ESC}[?1004h${ESC}[>4;2m${ESC}[?25l`);
    assert.equal(helpers.modePrefix({mouse: 'vt200', mouseEncoding: 'DEFAULT'}), `${ESC}[?1000h`);
    assert.equal(helpers.modePrefix({mouse: 'none', mouseEncoding: 'SGR'}), '');
});

test('announcements join new lines and stay short', () => {
    assert.equal(helpers.announcement(['  build ok ', '', 'done\u001b']), 'build ok. done');
    assert.equal(helpers.announcement(['x'.repeat(500)], 50).length, 50);
    assert.equal(helpers.announcement([]), '');
});
