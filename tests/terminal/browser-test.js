// Loads the real app/terminal/xterm-term.html in headless Chromium, with a
// stand-in for the native WKWebView message handlers, and checks what the
// bridge sends back to the app. Uses only node built-ins (fetch, WebSocket)
// and the Chrome DevTools protocol.
//
// Usage: node tests/terminal/browser-test.js [path-to-chrome]
// Without a browser path it looks for chromium or google-chrome on PATH and
// skips (exit 0) when none is found.

'use strict';

const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {findBrowser, sleep, waitFor, nativeStub, launch} = require('./cdp');

const ESC = '\x1b';
const page = path.join(__dirname, '../../app/terminal/xterm-term.html');

async function main() {
    const browser = findBrowser(process.argv[2]);
    if (!browser) {
        console.log('browser-test: no Chromium or Chrome found, skipped');
        return;
    }
    const {devtools, close} = await launch(browser, ['--disable-gpu']);

    let failures = 0;
    try {
        await devtools.send('Page.addScriptToEvaluateOnNewDocument', {source: nativeStub});
        await devtools.send('Page.navigate', {url: pathToFileURL(page).href});

        const messages = () => devtools.evaluate('window.__messages');
        const named = async (name) => (await messages()).filter(([n]) => n === name).map(([, body]) => body);
        await waitFor('the bridge to load', async () => (await named('load')).length > 0, 15000);
        const errors = (await named('log')).filter((line) => /error|failed|rejection/i.test(line));
        if (errors.length)
            throw new Error(`bridge logged errors: ${errors.join('; ')}`);

        const clear = () => devtools.evaluate('window.__messages.length = 0');
        const write = (data) => devtools.evaluate(`exports.write(${JSON.stringify(data)})`);
        const inputs = async () => (await messages()).filter(([n]) => n === 'sendInput' || n === 'sendBinary').map(([, body]) => body).join('');
        const props = async (name) => (await named('propUpdate')).filter(([n]) => n === name).map(([, v]) => v);

        async function check(name, body) {
            await clear();
            try {
                await body();
                console.log(`ok - ${name}`);
            } catch (error) {
                failures++;
                console.log(`not ok - ${name}: ${error.message}`);
            }
        }
        const expectEqual = (actual, expected, what) => {
            if (JSON.stringify(actual) !== JSON.stringify(expected))
                throw new Error(`${what}: got ${JSON.stringify(actual)}, want ${JSON.stringify(expected)}`);
        };
        const settle = () => sleep(150);

        // Cell centre in page coordinates, for the touch-driven exports.
        const cellPoint = (col, row) => devtools.evaluate(`(() => {
            const [w, h] = exports.getCharacterSize();
            const rect = document.querySelector('.xterm-screen').getBoundingClientRect();
            return [rect.left + (${col} + 0.5) * w, rect.top + (${row} + 0.5) * h, h];
        })()`);

        await check('grid size matches the formula in app/TerminalGeometry.h', async () => {
            const [expected, actual] = await devtools.evaluate(`(() => {
                const canvas = document.createElement('canvas').getContext('2d');
                canvas.font = '12px ' + ${JSON.stringify('"JetBrainsMono Nerd Font Mono", "FiraCode Nerd Font Mono", ui-monospace, "SFMono-Regular", Menlo, Monaco, monospace')};
                const m = canvas.measureText('W');
                const scale = window.devicePixelRatio || 1;
                const cellWidth = Math.floor(m.width * scale) / scale;
                const cellHeight = Math.ceil((m.fontBoundingBoxAscent + m.fontBoundingBoxDescent) * scale) / scale;
                const view = document.getElementById('terminal');
                const cols = Math.max(2, Math.floor(Math.floor(view.clientWidth) / cellWidth));
                const rows = Math.max(1, Math.floor(Math.floor(view.clientHeight) / cellHeight));
                return [[cols, rows], exports.getSize()];
            })()`);
            expectEqual(actual, expected, 'cols and rows');
        });

        await check('hidden textarea cannot take typing', async () => {
            expectEqual(await devtools.evaluate('document.querySelector(".xterm-helper-textarea").readOnly'), true, 'readOnly');
        });

        await check('answers cursor position and device attribute queries', async () => {
            await write(`${ESC}[2J${ESC}[H${ESC}[3;5H${ESC}[6n`);
            await waitFor('cursor position report', async () => (await inputs()).includes(`${ESC}[3;5R`));
            await write(`${ESC}[c`);
            await waitFor('device attributes', async () => /\x1b\[\?[0-9;]*c/.test(await inputs()));
        });

        await check('paste is plain until bracketed paste is on', async () => {
            expectEqual(await devtools.evaluate('exports.paste("a\\nb")'), true, 'paste result');
            expectEqual(await inputs(), 'a\rb', 'plain paste');
            await clear();
            await write(`${ESC}[?2004h`);
            await settle();
            await devtools.evaluate(`exports.paste("echo hi\\n${'\\x1b'}[201~x")`);
            expectEqual(await inputs(), `${ESC}[200~echo hi\r[201~x${ESC}[201~`, 'bracketed paste');
            await write(`${ESC}[?2004l`);
            await settle();
        });

        await check('alternate screen takes swipes as arrow keys', async () => {
            await write(`${ESC}[?1049h`);
            await waitFor('applicationScroll on', async () => (await props('applicationScroll')).includes(true));
            const [x, y, h] = await cellPoint(10, 5);
            await devtools.evaluate(`exports.applicationScroll(${h * 3}, ${x}, ${y})`);
            expectEqual(await inputs(), `${ESC}[B${ESC}[B${ESC}[B`, 'scroll down');
            await clear();
            await devtools.evaluate(`exports.applicationScroll(${-h * 0.6}, ${x}, ${y})`);
            await devtools.evaluate(`exports.applicationScroll(${-h * 0.6}, ${x}, ${y})`);
            expectEqual(await inputs(), `${ESC}[A`, 'partial lines add up');
            await write(`${ESC}[?1049l`);
            await waitFor('applicationScroll off', async () => (await props('applicationScroll')).includes(false));
        });

        await check('mouse reporting gets SGR wheel reports at the touch', async () => {
            await write(`${ESC}[?1000h${ESC}[?1006h`);
            await waitFor('applicationScroll on', async () => (await props('applicationScroll')).includes(true));
            const [x, y, h] = await cellPoint(9, 4);
            await devtools.evaluate(`exports.applicationScroll(${-h}, ${x}, ${y})`);
            await devtools.evaluate(`exports.applicationScroll(${h}, ${x}, ${y})`);
            expectEqual(await inputs(), `${ESC}[<64;10;5M${ESC}[<65;10;5M`, 'wheel reports');
            await clear();
            await write(`${ESC}[?1006l`);
            await settle();
            await devtools.evaluate(`exports.applicationScroll(${-h}, ${x}, ${y})`);
            expectEqual(await inputs(), `${ESC}[M${String.fromCharCode(32 + 64, 32 + 10, 32 + 5)}`, 'default encoding wheel report');
            await write(`${ESC}[?1006l${ESC}[?1000l`);
            await waitFor('applicationScroll off', async () => (await props('applicationScroll')).includes(false));
        });

        await check('OSC 52 writes reach the clipboard and reads go to the app', async () => {
            await write(`${ESC}]52;c;aGVsbG8gd29ybGQ=\x07`);
            await waitFor('clipboard write', async () => (await named('clipboardWrite')).length > 0);
            expectEqual(await named('clipboardWrite'), ['hello world'], 'clipboard');
            await clear();
            await write(`${ESC}]52;c;?\x07`);
            await waitFor('read request', async () => (await named('clipboardRead')).length === 1);
            expectEqual(await inputs(), '', 'the page itself never answers a read');
        });

        await check('focus reports follow the app when asked for', async () => {
            await devtools.evaluate('exports.setFocused(false)');
            expectEqual(await inputs(), '', 'no report before DECSET 1004');
            await devtools.evaluate('exports.setFocused(true)');
            // xterm.js reports the current state when the mode is turned on.
            await write(`${ESC}[?1004h`);
            await waitFor('initial report', async () => (await inputs()) === `${ESC}[I`);
            await clear();
            await devtools.evaluate('exports.setFocused(false)');
            await devtools.evaluate('exports.setFocused(false)');
            await devtools.evaluate('exports.setFocused(true)');
            expectEqual(await inputs(), `${ESC}[O${ESC}[I`, 'focus reports');
            await write(`${ESC}[?1004l`);
            await settle();
        });

        await check('replayed output does not answer queries again', async () => {
            await devtools.evaluate(`exports.replay(${JSON.stringify(`${ESC}[6n${ESC}[c${ESC}]52;c;aGk=\x07`)})`);
            await settle();
            await write(`${ESC}[6n`);
            await waitFor('live query answered', async () => /R$/.test(await inputs()));
            expectEqual((await inputs()).match(/\x1b\[[0-9;]*R/g).length, 1, 'one report');
            expectEqual(await named('clipboardWrite'), [], 'no clipboard write');
        });

        await check('links under a touch are found, plain and OSC 8', async () => {
            await write(`${ESC}[2J${ESC}[Hsee https://example.com/a?b=1 here\r\n` +
                `${ESC}]8;;https://osc.example/x\x07label${ESC}]8;;\x07 after\r\n`);
            await settle();
            const [x1, y1] = await cellPoint(10, 0);
            expectEqual(await devtools.evaluate(`exports.linkAt(${x1}, ${y1})`), 'https://example.com/a?b=1', 'plain URL');
            const [x2, y2] = await cellPoint(2, 0);
            expectEqual(await devtools.evaluate(`exports.linkAt(${x2}, ${y2})`), null, 'no link');
            const [x3, y3] = await cellPoint(2, 1);
            expectEqual(await devtools.evaluate(`exports.linkAt(${x3}, ${y3})`), 'https://osc.example/x', 'OSC 8');
        });

        await check('Unicode widths follow grapheme clusters', async () => {
            const widths = [
                ['a', 1],
                ['\u6f22\u5b57', 4],                     // CJK
                ['\u2500\u2502\u250c', 3],               // box drawing
                ['e\u0301', 1],                           // combining acute
                ['\u{1F642}', 2],                         // emoji
                ['\u{1F468}\u200d\u{1F469}\u200d\u{1F467}', 2], // ZWJ family
                ['\u{1F1EF}\u{1F1F5}', 2],                // flag
                ['\u2764\ufe0f', 2],                      // emoji presentation selector
                ['\u2714', 1],                            // text presentation
                ['\u{1F44D}\u{1F3FD}', 2],                // skin tone modifier
            ];
            for (const [text, width] of widths) {
                const utf8 = Buffer.from(text, 'utf8').toString('latin1');
                await write(`${ESC}[2J${ESC}[H${utf8}`);
                await settle();
                const [x] = await devtools.evaluate('exports.cursorPosition()');
                expectEqual(x, width, `width of ${JSON.stringify(text)}`);
            }
        });

        await check('keyboard protocols are negotiated on request', async () => {
            await write(`${ESC}[?u`);
            await waitFor('kitty query reply', async () => (await inputs()) === `${ESC}[?0u`);
            await clear();
            await write(`${ESC}[>1u${ESC}[?u`);
            await waitFor('kitty flags', async () => (await props('kittyKeyboardFlags')).includes(1));
            await waitFor('kitty reply', async () => (await inputs()) === `${ESC}[?1u`);
            await write(`${ESC}[?1049h`);
            await waitFor('alternate screen flags', async () => (await props('kittyKeyboardFlags')).includes(0));
            await write(`${ESC}[>5u`);
            await waitFor('alternate flags', async () => (await props('kittyKeyboardFlags')).includes(5));
            await clear();
            await write(`${ESC}[?1049l`);
            await waitFor('main flags back', async () => (await props('kittyKeyboardFlags')).includes(1));
            await write(`${ESC}[>4;2m`);
            await waitFor('modifyOtherKeys', async () => (await props('modifyOtherKeys')).includes(2));
            await write(`${ESC}[?4m`);
            await waitFor('modifyOtherKeys reply', async () => (await inputs()).includes(`${ESC}[>4;2m`));
            await clear();
            await write(`${ESC}c`);
            await waitFor('reset', async () => (await props('kittyKeyboardFlags')).includes(0) &&
                (await props('modifyOtherKeys')).includes(0));
            // SGR and cursor restore are untouched.
            await write(`${ESC}[1mbold${ESC}[0m${ESC}[u`);
            await settle();
            expectEqual(await inputs(), '', 'no reply');
        });

        await check('output flow control keeps the parser backlog bounded', async () => {
            await write(`${ESC}c`);
            await settle();
            const result = await devtools.evaluate(`(async () => {
                const chunk = 'y'.repeat(65536);
                let most = 0;
                const started = performance.now();
                for (let i = 0; i < 128; i++) {
                    await exports.write(chunk);
                    most = Math.max(most, exports.pendingOutput());
                }
                await new Promise((resolve) => { const wait = () => exports.pendingOutput() === 0 ? resolve() : setTimeout(wait, 5); wait(); });
                return {most, megabytesPerSecond: 8 / ((performance.now() - started) / 1000)};
            })()`);
            if (result.most > 512 * 1024 + 65536)
                throw new Error(`backlog reached ${result.most} bytes`);
            if (result.megabytesPerSecond < 5)
                throw new Error(`only ${result.megabytesPerSecond.toFixed(1)} MB/s`);
            await write(`${ESC}c`);
            await settle();
        });

        await check('a tap clicks when mouse reporting is on, and only then', async () => {
            await devtools.send('Emulation.setTouchEmulationEnabled', {enabled: true, maxTouchPoints: 1});
            const tap = async (x, y) => {
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchStart', touchPoints: [{x, y}]});
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchEnd', touchPoints: []});
                await settle();
            };
            const [x, y] = await cellPoint(4, 2);
            await tap(x, y);
            expectEqual(await inputs(), '', 'no click without mouse reporting');
            expectEqual((await named('focus')).length, 1, 'tap still focuses');
            await write(`${ESC}[?1000h${ESC}[?1006h`);
            await settle();
            await clear();
            await tap(x, y);
            expectEqual(await inputs(), `${ESC}[<0;5;3M${ESC}[<0;5;3m`, 'SGR click');
            await clear();
            await write(`${ESC}[?1006l`);
            await settle();
            await tap(x, y);
            expectEqual(await inputs(), `${ESC}[M ${String.fromCharCode(32 + 5)}${String.fromCharCode(32 + 3)}${ESC}[M#${String.fromCharCode(32 + 5)}${String.fromCharCode(32 + 3)}`, 'X10 encoding click');
            await write(`${ESC}[?1000l`);
            await settle();
        });

        await check('only a tap brings up the keyboard, not the end of a swipe', async () => {
            await devtools.send('Emulation.setTouchEmulationEnabled', {enabled: true, maxTouchPoints: 1});
            const [x, y] = await cellPoint(4, 2);
            for (const dy of [120, -120]) {
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchStart', touchPoints: [{x, y: y + 150}]});
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchMove', touchPoints: [{x, y: y + 150 + dy / 2}]});
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchMove', touchPoints: [{x, y: y + 150 + dy}]});
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchEnd', touchPoints: []});
                await settle();
            }
            expectEqual((await named('focus')).length, 0, 'no keyboard after a swipe');
            await devtools.send('Input.dispatchTouchEvent', {type: 'touchStart', touchPoints: [{x, y}]});
            await devtools.send('Input.dispatchTouchEvent', {type: 'touchEnd', touchPoints: []});
            await settle();
            expectEqual((await named('focus')).length, 1, 'keyboard after a tap');
        });

        await check('a touch leaves scrolling and other gestures to the app', async () => {
            // WebKit fails the app's own gestures (the scroll view's pan,
            // selection, pinch) on a touch whose touchstart is prevented.
            await devtools.evaluate(`window.__prevented = [];
                if (!window.__preventWrapped) {
                    window.__preventWrapped = true;
                    const preventDefault = Event.prototype.preventDefault;
                    Event.prototype.preventDefault = function () {
                        window.__prevented.push(this.type);
                        return preventDefault.call(this);
                    };
                }`);
            await write(Array.from({length: 120}, (_, i) => `line ${i}`).join('\r\n'));
            await settle();
            await clear();
            const [x, y] = await cellPoint(4, 2);
            await devtools.send('Input.dispatchTouchEvent', {type: 'touchStart', touchPoints: [{x, y}]});
            for (let dy = 20; dy <= 200; dy += 20)
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchMove', touchPoints: [{x, y: y + dy}]});
            await devtools.send('Input.dispatchTouchEvent', {type: 'touchEnd', touchPoints: []});
            await sleep(600);
            const prevented = await devtools.evaluate('window.__prevented');
            expectEqual(prevented.filter((type) => type !== 'touchend'), [], 'events prevented before the touch ended');
            expectEqual((await named('newScrollTop')).length, 0, 'scroll positions the page moved to itself');
        });

        await check('a selection made by touch outlives the touch, and copies', async () => {
            const touch = (type, ...points) => devtools.send('Input.dispatchTouchEvent',
                {type, touchPoints: points.map(([x, y]) => ({x, y}))});
            const copied = () => devtools.evaluate('exports.copy()');
            const ends = async () => (await named('selectionEnds')).pop();
            await write(`${ESC}c${ESC}[?25hfirst line here\r\nsecond /usr/bin/env line\r\nthird line`);
            await settle();
            await clear();
            const [x, y] = await cellPoint(10, 1);
            const [x2, y2] = await cellPoint(4, 2);
            const [cellWidth, cellHeight] = await devtools.evaluate('exports.getCharacterSize()');
            // The app's long press selects while the page still has the touch.
            await touch('touchStart', [x, y]);
            await devtools.evaluate(`exports.beginSelection(${x}, ${y})`);
            await touch('touchEnd');
            await settle();
            expectEqual(await copied(), '/usr/bin/env', 'the word under the finger, after it lifts');
            expectEqual((await named('focus')).length, 0, 'keyboard requests');
            const [startX, startY, endX, endY, w, h] = await ends();
            expectEqual([Math.round((endX - startX) / cellWidth), Math.round(endY - startY), w, h],
                [12, 0, cellWidth, cellHeight], 'the ends on screen');
            // Drag on to the next row, then move the start back.
            await devtools.evaluate(`exports.extendSelection(${x2}, ${y2})`);
            expectEqual(await copied(), '/usr/bin/env line\nthird', 'extended');
            await settle();
            expectEqual(Math.round(((await ends())[3] - startY) / cellHeight), 1, 'rows between the ends');
            const [x3, y3] = await cellPoint(6, 0);
            await devtools.evaluate(`exports.grabSelection(true), exports.extendSelection(${x3}, ${y3})`);
            expectEqual(await copied(), 'line here\nsecond /usr/bin/env line\nthird', 'start moved');
            await devtools.evaluate(`exports.grabSelection(false), exports.extendSelection(${x}, ${y})`);
            expectEqual(await copied(), 'line here\nsecond /usr', 'end moved');
            // Output, a resize and a swipe leave it alone.
            const before = await copied();
            await write('\r\nmore output');
            await settle();
            expectEqual(await copied(), before, 'after output');
            await touch('touchStart', [x, y]);
            await touch('touchMove', [x, y + 60]);
            await touch('touchEnd');
            await settle();
            expectEqual(await copied(), before, 'after a swipe');
            await devtools.send('Emulation.setDeviceMetricsOverride', {width: 800, height: 400, deviceScaleFactor: 1, mobile: false});
            await sleep(400);
            expectEqual(await copied(), before, 'after the keyboard took half the height');
            await devtools.send('Emulation.clearDeviceMetricsOverride');
            await sleep(400);
            // A tap clears it, without the keyboard; the next one brings it.
            await clear();
            await touch('touchStart', [x, y]);
            await touch('touchEnd');
            await settle();
            expectEqual([await copied(), (await named('focus')).length, await ends()], ['', 0, null], 'after a tap');
            await touch('touchStart', [x, y]);
            await touch('touchEnd');
            await settle();
            expectEqual((await named('focus')).length, 1, 'keyboard after the next tap');
        });

        await check('a program cannot change what a selection copies', async () => {
            const copied = () => devtools.evaluate('exports.copy()');
            await write(`${ESC}c${ESC}[2J${ESC}[Hrun safe-command now`);
            await settle();
            const [x, y] = await cellPoint(6, 0);
            await devtools.evaluate(`exports.beginSelection(${x}, ${y})`);
            await write(`${ESC}[Hrun evil-payload now`);
            await settle();
            expectEqual(await copied(), 'safe-command', 'copied after the row was drawn over');
            // The other screen ends it, and a finger still down starts nothing.
            await write(`${ESC}[?1049h${ESC}[2J${ESC}[Hother screen`);
            await settle();
            await devtools.evaluate(`exports.extendSelection(${x}, ${y})`);
            expectEqual(await copied(), '', 'copied after a switch to the other screen');
            await write(`${ESC}[?1049l`);
            await settle();
        });

        await check('a held selection follows its text when the scrollback is full', async () => {
            await write(`${ESC}c` + Array.from({length: 10200}, (_, i) => `L${i}`).join('\r\n'));
            await sleep(600);
            const [x, y] = await cellPoint(1, 5);
            await devtools.evaluate(`exports.beginSelection(${x}, ${y})`);
            const word = await devtools.evaluate('exports.copy()');
            await write('\r\nmore\r\nmore\r\nmore');
            await settle();
            const [x2, y2] = await cellPoint(1, 6);
            await devtools.evaluate(`exports.extendSelection(${x2}, ${y2})`);
            const text = await devtools.evaluate('exports.copy()');
            if (!text.startsWith(word + '\n'))
                throw new Error(`began with ${word}, extended to ${JSON.stringify(text)}`);
            await devtools.evaluate('exports.clearSelection()');
        });

        await check('rows under a dragged keyboard appear without moving the text', async () => {
            const setHeight = async (height) => {
                await devtools.send('Emulation.setDeviceMetricsOverride', {width: 800, height, deviceScaleFactor: 1, mobile: false});
                await sleep(300);
            };
            const topRow = async () => {
                const [x, y] = await cellPoint(0, 0);
                return devtools.evaluate(`exports.beginSelection(${x}, ${y}), exports.copy()`);
            };
            await setHeight(300);
            await write(`${ESC}c` + Array.from({length: 200}, (_, i) => `row${i}`).join('\r\n'));
            await settle();
            const [, height] = await devtools.evaluate('exports.getCharacterSize()');
            const [, rows] = await devtools.evaluate('exports.getSize()');
            const base = 200 - rows;
            const extra = Math.floor(600 / height) - rows; // at least the rows the larger page adds
            // Scrolled up by more than the keyboard's height: nothing moves.
            const far = base - extra - 5;
            await devtools.evaluate(`exports.newScrollTop(${far * height}), exports.holdTop(${far * height})`);
            await settle();
            expectEqual(await topRow(), `row${far}`, 'top row before');
            await setHeight(600);
            expectEqual(await topRow(), `row${far}`, 'top row with the rows below');
            await setHeight(300);
            expectEqual(await topRow(), `row${far}`, 'top row with the keyboard back');
            // Near the end: as far as there are rows, and exactly back again.
            const near = base - 2;
            await devtools.evaluate(`exports.newScrollTop(${near * height})`);
            await settle();
            await clear();
            await setHeight(600);
            const [, tall] = await devtools.evaluate('exports.getSize()');
            expectEqual(await topRow(), `row${200 - tall}`, 'top row at the end of the text');
            expectEqual(Math.round((await named('newScrollTop')).pop() / height), 200 - tall, 'the position the app is told');
            await setHeight(300);
            expectEqual(await topRow(), `row${near}`, 'top row after dragging back');
            // At the end it stays at the end, whatever is printed meanwhile,
            // and the app is told.
            await devtools.evaluate('exports.clearSelection()');
            await devtools.evaluate(`exports.newScrollTop(${base * height}), exports.holdTop(${base * height})`);
            await setHeight(600);
            await write('\r\n' + Array.from({length: 40}, (_, i) => `row${200 + i}`).join('\r\n'));
            await settle();
            await setHeight(300);
            expectEqual(await topRow(), `row${240 - rows}`, 'top row at the end after output');
            await clear();
            await devtools.evaluate('exports.releaseTop()');
            await sleep(600);
            expectEqual(Math.round((await named('newScrollTop')).pop() / height), 240 - rows, 'the position the app is told at the end');
            await devtools.evaluate('exports.holdTop(null), exports.clearSelection()');
            await devtools.send('Emulation.clearDeviceMetricsOverride');
            await sleep(300);
        });

        await check('selecting works in a full-screen program with mouse reporting', async () => {
            await write(`${ESC}[?1049h${ESC}[?1003h${ESC}[?1006h${ESC}[2J${ESC}[Hhello brave world`);
            await settle();
            const [x, y] = await cellPoint(8, 0);
            await devtools.evaluate(`exports.beginSelection(${x}, ${y})`);
            await write(`${ESC}[5;1Hspinner`);
            await settle();
            expectEqual(await devtools.evaluate('exports.copy()'), 'brave', 'the selected word');
            expectEqual(((await named('selectionEnds')).pop() || []).length, 6, 'ends reported');
            await devtools.evaluate('exports.clearSelection()');
            await write(`${ESC}[?1003l${ESC}[?1006l${ESC}[?1049l`);
            await settle();
        });

        await check('a long selection is copied whole', async () => {
            await write(`${ESC}c` + Array.from({length: 500}, (_, i) => `row number ${i}`).join('\r\n'));
            await settle();
            await devtools.evaluate('exports.selectAll()');
            const text = await devtools.evaluate('exports.copy()');
            expectEqual([text.length > 4096, text.includes('row number 0\n'), text.includes('row number 499')], [true, true, true], 'copied text');
            await devtools.evaluate('exports.clearSelection()');
        });

        await check('the screen serializes and restores with a marker line', async () => {
            await write(`${ESC}[2J${ESC}[H${ESC}[31mred line${ESC}[0m\r\nplain line\r\n`);
            await settle();
            const snapshot = await devtools.evaluate('exports.serialize(100)');
            if (!snapshot.includes('red line') || !snapshot.includes('plain line') || !snapshot.includes(`${ESC}[31m`))
                throw new Error(`snapshot lacks the screen: ${JSON.stringify(snapshot)}`);
            await write(`${ESC}c`);
            await settle();
            await clear();
            await devtools.evaluate(`exports.restore(${JSON.stringify(snapshot + `${ESC}[6n`)}, 'Session ended\u0007 at 10:00')`);
            await settle();
            const text = await devtools.evaluate('exports.serialize(100)');
            if (!text.includes('red line') || !text.includes('-- Session ended  at 10:00 --'))
                throw new Error(`restored screen is wrong: ${JSON.stringify(text)}`);
            expectEqual(await inputs(), '', 'no answers to restored queries');
            // The alternate screen and modes are not part of a snapshot.
            await write(`${ESC}[?2004h${ESC}[?1049hALT`);
            await settle();
            const withAlt = await devtools.evaluate('exports.serialize(100)');
            if (withAlt.includes('ALT') || withAlt.includes('2004'))
                throw new Error('snapshot includes the alternate screen or modes');
            await write(`${ESC}[?1049l${ESC}[?2004l`);
            await settle();
        });

        await check('the preview is the last line with text', async () => {
            await write(`${ESC}[2J${ESC}[Hfirst\r\n  building 42%  \r\n\r\n`);
            await settle();
            expectEqual(await devtools.evaluate('exports.lastLine()'), 'building 42%', 'preview');
            await write(`${ESC}[2J${ESC}[H`);
            await settle();
        });

        await check('OSC title, directory, progress and notifications reach the app', async () => {
            await write(`${ESC}]2;vim  README ${ESC}\\${ESC}]7;file://phone/root/my%20dir\x07`);
            await waitFor('title', async () => (await props('title')).includes('vim README'));
            await waitFor('directory', async () => (await props('workingDirectory')).includes('/root/my dir'));
            await write(`${ESC}]9;4;1;40\x07`);
            await waitFor('progress', async () => (await props('progressValue')).includes(40) && (await props('progressState')).includes(1));
            await write(`${ESC}]9;4;0\x07`);
            await waitFor('progress cleared', async () => (await props('progressState')).includes(0));
            await write(`${ESC}]777;notify;Agent;Waiting for input\x07${ESC}]9;Build done\x07`);
            await waitFor('notifications', async () => (await named('notify')).length === 2);
            expectEqual(await named('notify'), [['Agent', 'Waiting for input'], ['', 'Build done']], 'notifications');
            // Rate limited: a flood gives one more at most.
            await clear();
            for (let i = 0; i < 10; i++)
                await write(`${ESC}]9;spam ${i}\x07`);
            await settle();
            if ((await named('notify')).length > 1)
                throw new Error('notifications were not rate limited');
        });

        await check('shell marks jump between prompts and copy the last output', async () => {
            const prompt = (n) => `${ESC}]133;A\x07$ ${ESC}]133;B\x07cmd${n}\r\n${ESC}]133;C\x07`;
            let text = `${ESC}c`;
            for (let n = 1; n <= 3; n++) {
                text += prompt(n);
                for (let i = 0; i < 30; i++)
                    text += `out${n}-${i}\r\n`;
                text += `${ESC}]133;D;0\x07`;
            }
            text += `${ESC}]133;A\x07$ `;
            await write(text);
            await waitFor('marks', async () => (await props('hasPromptMarks')).includes(true));
            const output = await devtools.evaluate('exports.lastCommandOutput()');
            expectEqual(output.split('\n'), Array.from({length: 30}, (_, i) => `out3-${i}`), 'last output');
            await clear();
            expectEqual(await devtools.evaluate('exports.jumpToPrompt(-1)'), true, 'previous prompt');
            await settle();
            const scrolled = (await named('newScrollTop')).pop();
            if (!(scrolled >= 0))
                throw new Error('jumping did not scroll');
            expectEqual(await devtools.evaluate('exports.jumpToPrompt(1)'), true, 'next prompt');
            await settle();
            if (!((await named('newScrollTop')).pop() > scrolled))
                throw new Error('next prompt is not further down');
            const selected = await devtools.evaluate('exports.selectLastCommandOutput()');
            expectEqual(selected, output, 'selection text');
            expectEqual((await named('selectionChanged')).pop(), output, 'selection reported');
            await write(`${ESC}c`);
            await settle();
        });

        await check('search finds matches in the scrollback with a count', async () => {
            let text = `${ESC}c`;
            for (let i = 0; i < 200; i++)
                text += i % 50 === 7 ? `line ${i} Needle here\r\n` : `line ${i}\r\n`;
            await write(text);
            await settle();
            expectEqual(await devtools.evaluate('exports.search("needle", false, 1)'), true, 'found');
            await waitFor('count', async () => (await named('searchResults')).some(([, count]) => count === 4));
            expectEqual(await devtools.evaluate('exports.search("needle", true, 1)'), false, 'case sensitive');
            expectEqual(await devtools.evaluate('exports.search("Needle", true, -1)'), true, 'backwards');
            await devtools.evaluate('exports.clearSearch()');
            await write(`${ESC}c`);
            await settle();
        });

        await check('the WebGL renderer starts or falls back to Canvas', async () => {
            expectEqual(await devtools.evaluate('exports.rendererName()'), 'canvas', 'default');
            await devtools.evaluate('exports.updateStyle({renderer: "webgl"})');
            const name = await devtools.evaluate('exports.rendererName()');
            if (name !== 'webgl' && name !== 'canvas')
                throw new Error(`renderer is ${name}`);
            await write(`${ESC}[2J${ESC}[Hstill drawing`);
            await settle();
            await devtools.evaluate('exports.updateStyle({renderer: "canvas"})');
            expectEqual(await devtools.evaluate('exports.rendererName()'), 'canvas', 'back to Canvas');
            expectEqual((await named('log')).filter((line) => /failed/.test(line) && !/WebGL/.test(line)), [], 'no other failures');
        });

        await check('ligatures load after the terminal is ready', async () => {
            await waitFor('ligatures', () => devtools.evaluate('!!window.xtermModules?.LigaturesAddon'));
            expectEqual((await named('log')).filter((line) => /ligatures/.test(line)), [], 'no ligature errors');
        });

        await check('inline images decode only when turned on', async () => {
            // A 12x12 red sixel image and a 1x1 PNG through the iTerm2 protocol.
            const sixel = `${ESC}Pq#0;2;100;0;0#0!12~-#0!12~${ESC}\\`;
            const png = 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==';
            const iip = `${ESC}]1337;File=inline=1;size=70:${png}\x07`;
            expectEqual(await devtools.evaluate('exports.inlineImageStorage()'), -1, 'off by default');
            await write(`${ESC}c${sixel}after sixel\r\n`);
            await settle();
            await devtools.evaluate('exports.updateStyle({inlineImages: true})');
            await waitFor('image addon', async () => (await devtools.evaluate('exports.inlineImageStorage()')) >= 0);
            await write(`${sixel}\r\n${iip}\r\n`);
            await waitFor('decoded images', async () => (await devtools.evaluate('exports.inlineImageStorage()')) > 0, 5000);
            expectEqual((await named('log')).filter((line) => /images failed/.test(line)), [], 'no image errors');
            await devtools.evaluate('exports.updateStyle({inlineImages: false})');
            expectEqual(await devtools.evaluate('exports.inlineImageStorage()'), -1, 'off again');
            await write(`${ESC}c`);
            await settle();
        });

        await check('the bell and the shell state reach the app', async () => {
            await write('\x07');
            await waitFor('bell', async () => (await named('bell')).length === 1);
            await write(`${ESC}]133;A\x07$ ${ESC}]133;B\x07`);
            await waitFor('prompt state', async () => (await props('shellState')).pop() === 'B');
            await write(`ls\r\n${ESC}]133;C\x07`);
            await waitFor('running state', async () => (await props('shellState')).pop() === 'C');
            // A flood of bells gives a bounded number of messages.
            await clear();
            await devtools.evaluate(`exports.write('\x07'.repeat(20000))`);
            await settle();
            if ((await named('bell')).length > 2)
                throw new Error(`${(await named('bell')).length} bell messages for a flood`);
            await sleep(300);
            await clear();
            await devtools.evaluate(`exports.replay('\x07')`);
            await settle();
            expectEqual((await named('bell')).length, 0, 'replayed bells are quiet');
            await write(`${ESC}c`);
            await settle();
        });

        await check('no grid size is reported from the 10000-point placeholder layout', async () => {
            await devtools.send('Emulation.setDeviceMetricsOverride', {width: 10000, height: 10000, deviceScaleFactor: 1, mobile: false});
            await settle();
            await settle();
            expectEqual(await devtools.evaluate('exports.getSize()'), [0, 0], 'placeholder size');
            await clear();
            await devtools.send('Emulation.clearDeviceMetricsOverride');
            await waitFor('resize after the real size', async () => (await named('resize')).length > 0);
            const [cols, rows] = await devtools.evaluate('exports.getSize()');
            if (!(cols > 10 && cols < 300 && rows > 5 && rows < 200))
                throw new Error(`size after layout: ${cols}x${rows}`);
            expectEqual((await named('log')).filter((line) => /error|failed/i.test(line)), [], 'no errors');
        });

        await check('the system scroll indicator is the only scrollbar', async () => {
            await write(Array.from({length: 200}, (_, i) => `scroll ${i}\r\n`).join(''));
            await settle();
            const shown = await devtools.evaluate(`[...document.querySelectorAll('.xterm-scrollable-element > .scrollbar')]
                .filter((bar) => getComputedStyle(bar).display !== 'none').length`);
            expectEqual(shown, 0, 'xterm.js scrollbars displayed');
        });

        await check('the space under the last row has the terminal background', async () => {
            const color = await devtools.evaluate(`getComputedStyle(document.querySelector('.xterm-viewport')).backgroundColor`);
            expectEqual(color, 'rgba(0, 0, 0, 0)', 'viewport background');
        });

        // A resize clears the canvas; the bridge paints again before the
        // frame ends, so the keyboard coming or going never shows an empty
        // terminal for a frame.
        await check('a resize repaints the terminal in the same frame', async () => {
            await write(`${ESC}[2J${ESC}[H` + 'painted '.repeat(8) + '\r\n');
            await settle();
            await devtools.evaluate(`(() => {
                const painted = () => [...document.querySelectorAll('#terminal canvas')].some((canvas) => {
                    const context = canvas.getContext('2d');
                    if (!context || !canvas.width || !canvas.height)
                        return false;
                    const pixels = context.getImageData(0, 0, canvas.width, Math.min(canvas.height, 200)).data;
                    for (let i = 3; i < pixels.length; i += 4)
                        if (pixels[i] !== 0)
                            return true;
                    return false;
                });
                window.__paintedAtResize = [];
                window.webkit.messageHandlers = new Proxy({}, {
                    get: (_, name) => ({postMessage: (body) => {
                        // Looked at once the current task (the frame's
                        // fit) has run to its end, before the frame shows.
                        if (name === 'resize')
                            queueMicrotask(() => window.__paintedAtResize.push(painted()));
                        window.__messages.push([name, body]);
                    }}),
                });
            })()`);
            await devtools.send('Emulation.setDeviceMetricsOverride', {width: 800, height: 380, deviceScaleFactor: 1, mobile: false});
            await waitFor('resize to the smaller size', async () => (await named('resize')).length > 0);
            await devtools.send('Emulation.clearDeviceMetricsOverride');
            await waitFor('resize back', async () => (await named('resize')).length > 1);
            const painted = await devtools.evaluate('window.__paintedAtResize');
            await devtools.evaluate(`window.webkit.messageHandlers = new Proxy({}, {
                get: (_, name) => ({postMessage: (body) => window.__messages.push([name, body])}),
            })`);
            if (!painted.length || painted.includes(false))
                throw new Error(`canvas painted when each resize was reported: ${JSON.stringify(painted)}`);
        });

        await check('a tap on a link asks the app to open it instead of focusing', async () => {
            await devtools.send('Emulation.setTouchEmulationEnabled', {enabled: true, maxTouchPoints: 1});
            const tap = async (x, y) => {
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchStart', touchPoints: [{x, y}]});
                await devtools.send('Input.dispatchTouchEvent', {type: 'touchEnd', touchPoints: []});
                await settle();
            };
            await write(`${ESC}c${ESC}[2J${ESC}[Hsee ${ESC}]8;;https://real.example/x\x07https://shown.example${ESC}]8;;\x07 now\r\n`);
            await settle();
            await clear();
            const [x, y] = await cellPoint(8, 0);
            await tap(x, y);
            expectEqual(await named('openLink'), ['https://real.example/x'], 'the real target, not the text');
            expectEqual((await named('focus')).length, 0, 'no keyboard for a link tap');
            await clear();
            const [x2, y2] = await cellPoint(1, 3);
            await tap(x2, y2);
            expectEqual(await named('openLink'), [], 'no link');
            expectEqual((await named('focus')).length, 1, 'keyboard for another tap');
            await write(`${ESC}c`);
            await settle();
        });

        await check('modes come back after a page reload from the reported prefix', async () => {
            await write(`${ESC}c${ESC}[?1049h${ESC}[?1h${ESC}[?2004h${ESC}[?1002h${ESC}[?1006h${ESC}[>1u`);
            await settle();
            const prefix = (await props('modePrefix')).pop();
            // A fresh page: reset, then the replay with the prefix.
            await write(`${ESC}c`);
            await settle();
            await clear();
            await devtools.evaluate(`exports.replay(${JSON.stringify('some old output\r\n')}, ${JSON.stringify(prefix)})`);
            await settle();
            const modes = await devtools.evaluate('[exports.rendererName() && document.querySelector(".xterm") ? 1 : 0]');
            expectEqual(modes, [1], 'page alive');
            expectEqual((await props('applicationScroll')).pop(), true, 'alternate screen or mouse');
            expectEqual((await props('applicationCursor')).pop(), true, 'cursor keys');
            expectEqual((await props('bracketedPaste')).pop(), true, 'bracketed paste');
            expectEqual((await props('kittyKeyboardFlags')).pop(), 1, 'kitty flags on the main screen stack');
            expectEqual(await inputs(), '', 'restoring modes sends nothing');
            await write(`${ESC}c`);
            await settle();
        });

        await check('a hidden page parses output inside the write call', async () => {
            await write(`${ESC}c`);
            await settle();
            const result = await devtools.evaluate(`(() => {
                Object.defineProperty(document, 'hidden', {configurable: true, get: () => true});
                exports.write('${ESC}[2J${ESC}[4;9Hx${ESC}]2;hidden title\x07');
                const position = exports.cursorPosition();
                delete document.hidden;
                return position;
            })()`);
            expectEqual(result, [9, 3], 'parsed before the call returned');
            await waitFor('title from the hidden page', async () => (await props('title')).includes('hidden title'));
            await write(`${ESC}c`);
            await settle();
        });

        await check('new output is announced only while VoiceOver is on', async () => {
            await write(`${ESC}c`);
            await settle();
            await clear();
            await write('quiet line\r\n');
            await sleep(1200);
            expectEqual(await named('announce'), [], 'off by default');
            await devtools.evaluate('exports.setAccessibilityEnabled(true)');
            await write('first result\r\nsecond result\r\n');
            await waitFor('announcement', async () => (await named('announce')).length === 1, 3000);
            expectEqual(await named('announce'), ['first result. second result'], 'announcement');
            await devtools.evaluate('exports.setAccessibilityEnabled(false)');
            await write(`${ESC}c`);
            await settle();
        });

        await check('announcements go on with a full scrollback, and skip a full-screen program', async () => {
            await write(`${ESC}c`);
            await write(Array.from({length: 10200}, (_, i) => `old ${i}`).join('\r\n') + '\r\n');
            await waitFor('the scrollback to fill', async () => await devtools.evaluate('exports.pendingOutput()') === 0, 10000);
            await settle();
            await devtools.evaluate('exports.setAccessibilityEnabled(true)');
            await clear();
            for (const text of ['new one', 'new two']) {
                await write(`${text}\r\n`);
                await waitFor(text, async () => (await named('announce')).length > 0, 3000);
                expectEqual(await named('announce'), [text], 'announcement');
                await clear();
            }
            await write(`${ESC}[?1049h${ESC}[Htop\r\nmiddle\r\n`);
            await sleep(1200);
            await write(`${ESC}[?1049l`);
            await sleep(1200);
            expectEqual(await named('announce'), [], 'after the full-screen program');
            await write('back\r\n');
            await waitFor('back', async () => (await named('announce')).length > 0, 3000);
            expectEqual(await named('announce'), ['back'], 'announcement');
            await devtools.evaluate('exports.setAccessibilityEnabled(false)');
            await write(`${ESC}c`);
            await settle();
        });

        await check('the rows on screen can be read while VoiceOver is on', async () => {
            const rows = () => devtools.evaluate(`[...document.querySelectorAll('.xterm-accessibility-tree > div')]
                .map((row) => row.textContent).filter((text) => text.trim())`);
            await write(`${ESC}c`);
            await write('first row\r\n\u6f22 row');
            await settle();
            expectEqual(await rows(), [], 'off by default');
            await devtools.evaluate('exports.setAccessibilityEnabled(true)');
            await write('\r\nthird row\r\n');
            await sleep(1300);
            expectEqual((await rows()).filter((text) => /^(first|third) row$/.test(text)), ['first row', 'third row'], 'rows');
            expectEqual(await devtools.evaluate(`(() => { const live = document.querySelector('.live-region');
                return [live.getAttribute('aria-live'), live.textContent]; })()`), ['off', ''], 'the live region');
            await devtools.evaluate('exports.setAccessibilityEnabled(false)');
            expectEqual(await rows(), [], 'off again');
            await write(`${ESC}c`);
            await settle();
        });

        await check('a selection takes wide characters whole', async () => {
            const utf8 = (text) => Buffer.from(text, 'utf8').toString('latin1');
            await write(`${ESC}c${utf8('ab \u6f22\u5b57 cd \u{1F642} ef')}`);
            await settle();
            const at = async (method, col) => {
                const [x, y] = await cellPoint(col, 0);
                await devtools.evaluate(`exports.${method}(${x}, ${y})`);
            };
            const copied = () => devtools.evaluate('exports.copy()');
            // Cells: a0 b1 _2 \u6f223-4 \u5b575-6 _7 c8 d9 _10 emoji 11-12 _13 e14 f15.
            await at('beginSelection', 8);
            expectEqual(await copied(), 'cd', 'the word');
            await at('extendSelection', 6);
            expectEqual(await copied(), '\u5b57 cd', 'back to the second half');
            await at('extendSelection', 3);
            expectEqual(await copied(), '\u6f22\u5b57 cd', 'back to the first half');
            await at('extendSelection', 11);
            expectEqual(await copied(), 'cd \u{1F642}', 'on to the first half');
            const [startX, , endX, , w] = (await named('selectionEnds')).pop();
            expectEqual(Math.round((endX - startX) / w), 5, 'cells highlighted');
            await devtools.evaluate('exports.clearSelection()');
            await write(`${ESC}c`);
            await settle();
        });

        await check('a paste goes only into the mode it was asked for', async () => {
            const paste = async (expected) => {
                await clear();
                const result = await devtools.evaluate(`exports.paste('a\\nb', ${expected})`);
                await sleep(100);
                return JSON.stringify([result, await named('sendInput')]);
            };
            await write(`${ESC}[?2004l`);
            expectEqual(await paste(false), JSON.stringify([true, ['a\rb']]), 'plain as expected');
            expectEqual(await paste(true), JSON.stringify(['mode', []]), 'plain, not as expected');
            await write(`${ESC}[?2004h`);
            expectEqual(await paste(true), JSON.stringify([true, [`${ESC}[200~a\rb${ESC}[201~`]]), 'bracketed as expected');
            expectEqual(await paste(false), JSON.stringify(['mode', []]), 'bracketed, not as expected');
            await write(`${ESC}[?2004l`);
        });

        await check('a flood of titles reaches the app as a few, with the last', async () => {
            await sleep(150);
            await clear();
            await write(Array.from({length: 5000}, (_, i) => `${ESC}]2;title ${i}\x07${ESC}]9;4;1;${i % 100}\x07`).join(''));
            await sleep(300);
            const sent = await named('propUpdate');
            const titles = sent.filter(([name]) => name === 'title').map(([, value]) => value);
            expectEqual(titles[titles.length - 1], 'title 4999', 'the last title');
            expectEqual(sent.filter(([name]) => name === 'progressValue').pop()[1], 99, 'the last progress');
            expectEqual(titles.length < 30, true, `few messages, not ${titles.length}`);
            await write(`${ESC}]2;\x07${ESC}]9;4;0\x07`);
            await sleep(150);
        });

        await check('prompt marks that are not kept are released', async () => {
            const mark = (type) => `${ESC}]133;${type}\x07`;
            const counts = async () => JSON.stringify(await devtools.evaluate('exports.markCounts()'));
            await write(`${ESC}c${ESC}[3J${mark('A')}$ ${mark('B')}`);
            const before = await devtools.evaluate('exports.markCounts()');
            await write(`\r${mark('A')}$ ${mark('B')}`.repeat(3000));
            expectEqual(await counts(), JSON.stringify([2, before[1] - before[0] + 2]), 'one of a type for a line');
            // The other screen's lines have the same numbers.
            await write(`${ESC}[?1049h${ESC}[H${mark('A')}`.repeat(3) + `${ESC}[?1049l`);
            expectEqual((await devtools.evaluate('exports.markCounts()'))[0] >= 2, true, 'the prompt keeps its marks');
            await write(`${mark('A')}$ \r\n`.repeat(2500));
            const kept = await devtools.evaluate('exports.markCounts()');
            expectEqual(kept[0], 2000, 'the newest 2000');
            expectEqual(kept[1] - kept[0], before[1] - before[0], 'the others released');
            await write(`${ESC}c${ESC}[3J`);
        });

        await check('modes end with the program that set them', async () => {
            const writer = (group, token = 'secret') => `${ESC}]6975;${token};${group};100\x07`;
            const last = {};
            const props = async (name) => {
                for (const [key, value] of await named('propUpdate'))
                    last[key] = value;
                return last[name];
            };
            const modes = async () => {
                const prefix = await props('modePrefix');
                return JSON.stringify([prefix.includes('[?2004h'), prefix.includes('[?1003h') ? 'any' : 'none', prefix.includes('[?1004h')]);
            };
            const all = `${ESC}[?2004h${ESC}[?1003;1006h${ESC}[?1004h${ESC}[>1u${ESC}[>4;2m`;
            const on = JSON.stringify([true, 'any', true]), off = JSON.stringify([false, 'none', false]);
            await devtools.evaluate(`exports.setWriterToken('secret')`);
            // A program sets them all and is gone: the shell starts without.
            await write(`${writer(100)}${ESC}c$ ${writer(200)}${all}`);
            expectEqual(await modes(), on, 'set by the program');
            await write(`${writer(200)}more`);
            expectEqual(await modes(), on, 'the same program goes on');
            await write(`${writer(100, 'guess')}`);
            expectEqual(await modes(), on, 'a word that is not the app\'s');
            await write(`${writer(100)}$ `);
            expectEqual(await modes(), off, 'the shell writes again');
            expectEqual(await props('bracketedPaste'), false, 'the app is told');
            expectEqual(await props('kittyKeyboardFlags'), 0, 'kitty flags');
            expectEqual(await props('modifyOtherKeys'), 0, 'modifyOtherKeys');
            // One that sets a mode at its prompt keeps it, also in one write
            // with the change, and also while other programs run.
            await write(`${writer(200)}${all}${writer(100)}${ESC}[?2004h$ `);
            expectEqual(await modes(), JSON.stringify([true, 'none', false]), 'set at the prompt');
            await write(`${writer(200)}out${writer(100)}`);
            expectEqual(await modes(), JSON.stringify([true, 'none', false]), 'after another program ran');
            // After a reload the restored modes belong to who wrote last.
            const reload = async () => {
                const prefix = await props('modePrefix');
                await devtools.evaluate('window.__oldPage = true');
                await devtools.send('Page.reload');
                await waitFor('the page again', async () => await devtools.evaluate('window.__oldPage !== true && !!window.__messages').catch(() => false) &&
                    (await named('load')).length > 0, 15000);
                for (const key of Object.keys(last))
                    delete last[key];
                await devtools.evaluate(`exports.setWriterToken('secret')`);
                await devtools.evaluate(`exports.replay('old output\\r\\n', ${JSON.stringify(prefix)})`);
                await settle();
            };
            // The session's own process, as with exec tmux in ~/.profile.
            await write(`${ESC}c${writer(100)}${all}`);
            await reload();
            expectEqual(await modes(), on, 'restored');
            await write(`${writer(100)}more`);
            expectEqual(await modes(), on, 'the session\'s own program keeps them');
            // A program the shell started, and one that program started.
            await write(`${ESC}c${writer(100)}$ ${writer(300)}${all}`);
            await reload();
            await write(`${writer(400)}y${writer(300)}z`);
            expectEqual(await modes(), on, 'a running program keeps them');
            await reload();
            await write(`${writer(100)}$ `);
            expectEqual(await modes(), off, 'the shell does not take over those of one that ended');
            await write(`${ESC}c`);
        });

        await check('a layout query is answered while the program still waits', async () => {
            const seconds = () => Math.floor(Date.now() / 1000);
            const ask = async (query) => {
                await clear();
                await write(`${ESC}]6973;${query}\x07`);
                await sleep(400);
                return (await named('terminalReport')).length;
            };
            expectEqual(await ask('?'), 1, 'answers without a time');
            expectEqual(await ask(`?;${seconds()}`), 1, 'answers to a new query');
            expectEqual(await ask(`?;${seconds() - 20}`), 0, 'answers to a query 20 s old');
            expectEqual(await ask('?;x'), 0, 'answers to a malformed query');
        });

        await check('the settings preview keeps its selection across style updates', async () => {
            await write(`${ESC}[2J${ESC}[H# cat /proc/ish/colors\r\n`);
            await settle();
            await devtools.evaluate('exports.showPreviewMarks(6, 0, 16)');
            await settle();
            expectEqual(await devtools.evaluate('exports.copy()'), '/proc/ish/colors', 'selection');
            await devtools.evaluate(`exports.updateStyle({foregroundColor: '#ebeef0', backgroundColor: '#12141a',
                cursorColor: '#3e8f7f', selectionColor: '#3e8f7f59'})`);
            await settle();
            expectEqual(await devtools.evaluate('exports.copy()'), '/proc/ish/colors', 'selection after a style update');
            const errors = (await named('log')).filter((line) => /error|failed/i.test(line));
            expectEqual(errors, [], 'logged errors');
            await devtools.evaluate('exports.clearSelection()');
            await write(`${ESC}[2J${ESC}[H`);
            await settle();
        });

        await check('application cursor mode is reported', async () => {
            await write(`${ESC}[?1h`);
            await waitFor('applicationCursor on', async () => (await props('applicationCursor')).includes(true));
            await write(`${ESC}[?1l`);
            await waitFor('applicationCursor off', async () => (await props('applicationCursor')).includes(false));
        });

        devtools.socket.close();
    } finally {
        await close();
    }
    if (failures) {
        console.log(`browser-test: ${failures} failure(s)`);
        process.exitCode = 1;
    } else {
        console.log('browser-test: all passed');
    }
}

main().catch((error) => {
    console.error(`browser-test: ${error.stack || error}`);
    process.exitCode = 1;
});
