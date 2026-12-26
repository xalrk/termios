// Wrap at Words in headless Chromium, on the real terminal page: plain output
// is wrapped at words, and everything a program lays out itself comes out
// exactly as with the setting off.
// Run with: node tests/terminal/word-wrap-test.js [browser] (tests/terminal/run.sh runs it)

'use strict';

const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {findBrowser, sleep, waitFor, nativeStub, launch} = require('./cdp');

const ESC = '\x1b';
// Whether the program reads whole lines with echo, as the app says it.
const LINES = `${ESC}]6974;1\x07`;
const RAW = `${ESC}]6974;0\x07`;
const page = path.join(__dirname, '../../app/terminal/xterm-term.html');
const PARAGRAPH = 'The quick brown fox jumps over the lazy dog while seventeen ' +
    'extraordinarily careful zebras examine an unremarkable typewriter beside ' +
    'a river of interconnected thoughts and small words';

async function main() {
    const browser = findBrowser(process.argv[2]);
    if (!browser) {
        console.log('word-wrap-test: no Chromium or Chrome found, skipped');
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

        // A narrow terminal, as on a phone held upright.
        const setWidth = async (width) => {
            const before = JSON.stringify(await devtools.evaluate('exports.getSize()'));
            await devtools.send('Emulation.setDeviceMetricsOverride', {width, height: 400, deviceScaleFactor: 1, mobile: false});
            await waitFor('the new size', async () => JSON.stringify(await devtools.evaluate('exports.getSize()')) !== before);
            await sleep(100);
        };
        await setWidth(300);

        // Output as the app sends it: UTF-8 bytes in a Latin-1 string.
        const write = (text) => devtools.evaluate(`exports.write(${JSON.stringify(Buffer.from(text, 'utf8').toString('latin1'))})`);
        const inputs = async () => (await messages()).filter(([n]) => n === 'sendInput').map(([, body]) => body).join('');
        const clear = () => devtools.evaluate('window.__messages.length = 0');
        const size = () => devtools.evaluate('exports.getSize()');
        const cursor = () => devtools.evaluate('exports.cursorPosition()');
        const setWrap = async (on) => {
            await devtools.evaluate(`exports.updateStyle({wrapAtWords: ${on}})`);
            await sleep(50);
        };
        const reset = () => write(`${ESC}c${ESC}[3J`);
        // The rows on the screen as copying them one by one gives them.
        const screenRows = () => devtools.evaluate(`(() => {
            const [cols, rows] = exports.getSize();
            const [w, h] = exports.getCharacterSize();
            const rect = document.querySelector('.xterm-screen').getBoundingClientRect();
            const out = [];
            for (let r = 0; r < rows; r++) {
                const y = rect.top + (r + 0.5) * h;
                // Selecting begins with a word; its two ends are then moved.
                exports.beginSelection(rect.left + 0.5 * w, y);
                exports.grabSelection(true);
                exports.extendSelection(rect.left + 0.5 * w, y);
                exports.grabSelection(false);
                exports.extendSelection(rect.left + (cols - 0.5) * w, y);
                out.push(exports.copy().replace(/\\s+$/, ''));
            }
            exports.clearSelection();
            return out;
        })()`);
        const textRows = async () => (await screenRows()).filter((row) => row !== '');
        const copyAll = async () => {
            await devtools.evaluate('exports.selectAll()');
            const text = await devtools.evaluate('exports.copy()');
            await devtools.evaluate('exports.clearSelection()');
            return text.replace(/\s+$/, '');
        };

        async function check(name, body) {
            await clear();
            try {
                await setWrap(true);
                await reset();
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
        // The screen and the cursor after `output` with the setting on and
        // with it off.
        const bothWays = async (output) => {
            const result = [];
            for (const on of [true, false]) {
                await setWrap(on);
                await reset();
                for (const part of [].concat(output))
                    await write(part);
                await sleep(50);
                result.push({rows: await screenRows(), cursor: await cursor()});
            }
            await setWrap(true);
            return result;
        };
        const expectSameBothWays = async (output, what) => {
            const [on, off] = await bothWays(output);
            expectEqual(on, off, what);
            return on;
        };
        // Rows wrapped at words: each holds whole words, and the next word
        // (with the space after it) would not have fitted.
        const expectWordRows = (rows, text, cols) => {
            expectEqual(rows.join(' '), text, 'the rows joined');
            for (let i = 0; i < rows.length; i++) {
                if (rows[i].startsWith(' ') || rows[i].length > cols)
                    throw new Error(`row ${i} ${JSON.stringify(rows[i])}`);
                if (i + 1 < rows.length) {
                    const next = rows[i + 1].split(' ')[0];
                    if (rows[i].length + 1 + next.length < cols)
                        throw new Error(`"${next}" would have fitted after ${JSON.stringify(rows[i])}`);
                }
            }
        };

        const [cols] = await size();
        if (cols < 20 || cols > 60)
            throw new Error(`narrow terminal has ${cols} columns`);

        await check('a long line of command output wraps at words', async () => {
            // Wrapping by characters would split a word here.
            const split = [];
            for (let i = cols; i < PARAGRAPH.length; i += cols)
                if (PARAGRAPH[i - 1] !== ' ' && PARAGRAPH[i] !== ' ')
                    split.push(i);
            if (!split.length)
                throw new Error('the paragraph splits no word at this width');
            await write(`${LINES}${PARAGRAPH}\r\n`);
            const rows = await textRows();
            expectWordRows(rows, PARAGRAPH, cols);
            expectEqual(await cursor(), [0, rows.length], 'cursor after the line');
        });

        await check('the grid size and cursor reports stay true', async () => {
            const before = await size();
            await write(`${LINES}${PARAGRAPH}`);
            expectEqual(await size(), before, 'columns and rows');
            const [x, y] = await cursor();
            await clear();
            await write(`${ESC}[6n`);
            await waitFor('cursor position report', async () => (await inputs()).includes('R'));
            expectEqual(await inputs(), `${ESC}[${y + 1};${x + 1}R`, 'report');
            const rows = await textRows();
            expectEqual(rows[rows.length - 1].length, x, 'cursor at the end of the text');
        });

        await check('a word longer than the line is split by characters', async () => {
            const long = 'x'.repeat(cols + 5);
            await write(`${LINES}a ${long} b\r\n`);
            expectEqual(await textRows(), ['a', 'x'.repeat(cols), 'xxxxx b'], 'rows');
        });

        await check('a lone punctuation word stays with the next word', async () => {
            const filler = 'a'.repeat(cols - 3);
            await write(`${LINES}${filler} . ~/.profile) next\r\n`);
            expectEqual(await textRows(), [filler, '. ~/.profile) next'], 'rows');
        });

        await check('a URL that moves to the next row stays one link', async () => {
            const url = `https://example.com/${'path/'.repeat(Math.ceil(cols / 5))}end`;
            await write(`${LINES}see the page ${url} for more\r\n`);
            const rows = await textRows();
            expectEqual(rows[0], 'see the page', 'first row');
            const [w, h] = await devtools.evaluate('exports.getCharacterSize()');
            const at = async (col, row) => devtools.evaluate(`(() => {
                const rect = document.querySelector('.xterm-screen').getBoundingClientRect();
                return exports.linkAt(rect.left + ${(col + 0.5) * w}, rect.top + ${(row + 0.5) * h});
            })()`);
            expectEqual(await at(3, 1), url, 'link on the URL\'s first row');
            expectEqual(await at(2, 2), url, 'link on its second row');
        });

        await check('wide characters and emoji move whole', async () => {
            const text = `emoji \u{1F600}\u{1F600} and ${'漢字'.repeat(Math.ceil(cols / 3))} then \u{1F389} words here`;
            await write(`${LINES}${text}\r\n`);
            const rows = await textRows();
            expectEqual(await copyAll(), text, 'copied text');
            expectEqual(rows.join('').replace(/ /g, ''), text.replace(/ /g, ''), 'no character lost or split');
            const width = (s) => [...s].reduce((sum, c) => sum + (c.codePointAt(0) > 0x1100 ? 2 : 1), 0);
            for (const row of rows)
                if (width(row) > cols)
                    throw new Error(`row wider than the terminal: ${JSON.stringify(row)}`);
        });

        await check('selecting a wrapped paragraph copies the original text', async () => {
            await write(`${LINES}${PARAGRAPH}\r\nnext line\r\n`);
            const rows = await textRows();
            const [w, h] = await devtools.evaluate('exports.getCharacterSize()');
            const last = rows.length - 2;
            await devtools.evaluate(`(() => {
                const rect = document.querySelector('.xterm-screen').getBoundingClientRect();
                exports.beginSelection(rect.left + ${0.5 * w}, rect.top + ${0.5 * h});
                exports.extendSelection(rect.left + ${(rows[last].length - 0.5) * w}, rect.top + ${(last + 0.5) * h});
            })()`);
            expectEqual(await devtools.evaluate('exports.copy()'), PARAGRAPH, 'selection');
            await devtools.evaluate('exports.clearSelection()');
            expectEqual(await copyAll(), `${PARAGRAPH}\nnext line`, 'select all');
        });

        await check('a resize wraps the output at words again', async () => {
            await write(`${LINES}${PARAGRAPH}\r\n`);
            await setWidth(220);
            const [narrow] = await size();
            expectWordRows(await textRows(), PARAGRAPH, narrow);
            await setWidth(300);
            expectWordRows(await textRows(), PARAGRAPH, cols);
            expectEqual(await copyAll(), PARAGRAPH, 'copied text');
        });

        await check('a saved screen restores the same text', async () => {
            await write(`${LINES}${PARAGRAPH}\r\nnext line\r\n`);
            const snapshot = await devtools.evaluate('exports.serialize(100)');
            await reset();
            await devtools.evaluate(`exports.restore(${JSON.stringify(snapshot)}, 'note')`);
            await sleep(100);
            const text = await copyAll();
            if (!text.includes(`${PARAGRAPH}\nnext line`))
                throw new Error(`restored text: ${JSON.stringify(text)}`);
        });

        await check('turning the setting off wraps by characters again', async () => {
            await write(`${LINES}${PARAGRAPH}\r\n`);
            await setWrap(false);
            const rows = await textRows();
            for (let i = 0; i < rows.length; i++)
                expectEqual(rows[i], PARAGRAPH.slice(i * cols, (i + 1) * cols).trimEnd(), `row ${i}`);
            expectEqual(await copyAll(), PARAGRAPH, 'copied text');
            await setWrap(true);
            expectWordRows(await textRows(), PARAGRAPH, cols);
        });

        await check('prompt editing of a long command is exact', async () => {
            // A line editor works with echo and canonical mode off, typing
            // one key at a time, and moves back across the row.
            const command = `echo ${PARAGRAPH.slice(0, cols + 10)}`;
            await expectSameBothWays([RAW, '$ ', ...command, `${ESC}[A${ESC}[4C`, `X${ESC}[K`, `\r${ESC}[B${ESC}[3C`, 'more words'],
                'screen and cursor');
        });

        await check('recalling a long command from history is exact', async () => {
            const first = `ls ${PARAGRAPH.slice(0, cols * 2)}`;
            const second = `grep ${PARAGRAPH.slice(10, cols + 20)}`;
            // How readline redraws: up to the first row, back to the start,
            // clear, and the recalled line.
            await expectSameBothWays([RAW, `$ ${first}`, `\r${ESC}[2A${ESC}[J$ ${second}`, '\r\n', LINES, 'output\r\n', RAW, '$ '],
                'screen and cursor');
        });

        await check('a carriage-return progress line is exact', async () => {
            const bar = (n) => `[${'='.repeat(n)}${' '.repeat(cols - 10 - n)}] ${String(n).padStart(3)}%`;
            const updates = [LINES, 'downloading words and more words\r\n'];
            for (let n = 0; n <= cols - 10; n += 3)
                updates.push(`${bar(n)}\r`);
            updates.push('\r\ndone\r\n');
            await expectSameBothWays(updates, 'screen and cursor');
            // A progress line wider than the terminal, as curl's is on a
            // phone, goes back to the start of its last row each time.
            const wide = [LINES];
            for (let n = 0; n <= 100; n += 25)
                wide.push(`${String(n).padStart(3)}% of the words downloaded, ${PARAGRAPH.slice(0, cols)}\r`);
            wide.push('\r\n');
            await expectSameBothWays(wide, 'wide progress line');
        });

        await check('a program that redraws over its long line is exact', async () => {
            // It counts rows by characters, moves up and clears.
            const line = `status: ${PARAGRAPH.slice(0, cols * 2 - 5)}`;
            const rowsUp = Math.ceil(line.length / cols) - 1;
            await expectSameBothWays([LINES, 'before\r\n', line, `\r${ESC}[${rowsUp}A${ESC}[J`, 'status: done\r\n'],
                'screen and cursor');
        });

        await check('less and a curses redraw are exact', async () => {
            // The alternate screen, even with line mode on.
            await expectSameBothWays([LINES, `${ESC}[?1049h${ESC}[H${PARAGRAPH}\r\n${PARAGRAPH}${ESC}[H${ESC}[7m:${ESC}[m`],
                'alternate screen');
            await write(`${ESC}[?1049l`);
            // Cursor addressing on the normal screen, as curses without the
            // alternate screen does.
            await expectSameBothWays([LINES, `${ESC}[2J${ESC}[3;2H${PARAGRAPH}${ESC}[1;1Htitle ${PARAGRAPH.slice(0, cols)}${ESC}[8;5H`],
                'normal screen');
        });

        await check('tmux and editors on the alternate screen are exact', async () => {
            await expectSameBothWays([RAW, `${ESC}[?1049h${ESC}[1;24r${ESC}[H${ESC}[2J`,
                `${PARAGRAPH}${ESC}[5;1H~\r\n~ ${PARAGRAPH.slice(0, cols)}${ESC}[2;3H`], 'screen and cursor');
            await write(`${ESC}[?1049l`);
        });

        const errors = (await named('log')).filter((line) => /error|failed|rejection/i.test(line));
        if (errors.length) {
            failures++;
            console.log(`not ok - bridge logged errors: ${errors.join('; ')}`);
        }
        devtools.socket.close();
    } finally {
        await close();
    }
    if (failures) {
        console.log(`word-wrap-test: ${failures} failure(s)`);
        process.exitCode = 1;
    } else {
        console.log('word-wrap-test: all passed');
    }
}

main().catch((error) => {
    console.error(`word-wrap-test: ${error.stack || error}`);
    process.exitCode = 1;
});
