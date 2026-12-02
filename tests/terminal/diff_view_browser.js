// Loads the termios diff page in headless Chromium, built from
// tests/terminal/diff_page_template.html as guest_diff_page in
// app/GuestPure.m builds it (strict Content-Security-Policy, the diff as a
// JSON data block, app/GuestDiffView.js inline with a nonce), and checks
// what it shows, that nothing in a diff runs, and that large diffs are drawn
// lazily and capped.
//
// Usage: node tests/terminal/diff_view_browser.js [path-to-chrome]
// Skips (exit 0) when no browser is found.

'use strict';

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {findBrowser, sleep, waitFor, launch} = require('./cdp');

const script = fs.readFileSync(path.join(__dirname, '../../app/GuestDiffView.js'), 'utf8');

// The same escaping as guest_json_for_html: no '<', '>' or '&' and no line
// separators reach the HTML parser inside the data block.
function jsonForHtml(value) {
    return JSON.stringify(value).replace(/[<>&\u2028\u2029]/g,
        (c) => '\\u' + c.charCodeAt(0).toString(16).padStart(4, '0'));
}

// The page as guest_diff_page builds it: tests/guest-commands/unit.m checks
// that its output is this template filled in.
const template = fs.readFileSync(path.join(__dirname, 'diff_page_template.html'), 'utf8');
function page(diff, options = {}) {
    const nonce = 'dGVzdG5vbmNlMTIzNDU2';
    const data = jsonForHtml({diff, theme: options.theme || {
        dark: true, background: '#12141a', foreground: '#ebeef0', red: '#cc6352', green: '#3e8f7f', muted: '#6c747e',
        accent: '#5a86bd',
    }, truncated: !!options.truncated});
    return template.split('{{NONCE}}').join(nonce).replace('{{DATA}}', () => data).replace('{{SCRIPT}}', () => script);
}

const hunk = (n, change) => {
    const lines = [`@@ -1,${n} +1,${n} @@`];
    for (let i = 0; i < n; i++)
        lines.push(i === change ? `-line ${i} = 1;\n+line ${i} = 2;` : ` line ${i}`);
    return lines.join('\n');
};

const sample = [
    'diff --git a/src/main.c b/src/main.c',
    '--- a/src/main.c',
    '+++ b/src/main.c',
    '@@ -1,3 +1,3 @@ int main(void)',
    ' #include <stdio.h>',
    '-int x = 1;',
    '+int x = 2;',
    ' int y;',
    'diff --git a/a.txt b/b.txt',
    'similarity index 100%',
    'rename from a.txt',
    'rename to b.txt',
    'diff --git a/run.sh b/run.sh',
    'old mode 100644',
    'new mode 100755',
    'diff --git a/logo.png b/logo.png',
    'Binary files a/logo.png and b/logo.png differ',
    'diff --git a/long.txt b/long.txt',
    '--- a/long.txt',
    '+++ b/long.txt',
    hunk(40, 30),
].join('\n');

const hostile = [
    'diff --git a/x.html b/x.html',
    '--- a/x.html',
    '+++ b/x.html',
    '@@ -1,3 +1,3 @@ </script><script>window.__pwned = "section"</script>',
    '-</script><script>window.__pwned = "removed"</script>',
    '+<img src=x onerror="window.__pwned = \'added\'"><style>body{display:none}</style>',
    ' <!-- <a href="javascript:window.__pwned=1">x</a> \u2028 \u2029 \ufffd\ufffd done',
    ' ' + 'long'.repeat(50000),
].join('\n');

async function main() {
    const browser = findBrowser(process.argv[2]);
    if (!browser) {
        console.log('diff_view_browser: no Chromium or Chrome found, skipped');
        return;
    }
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'diff-view-'));
    // A busy runner sometimes starts the browser too slowly: one retry.
    let session;
    try {
        session = await launch(browser, ['--disable-gpu']);
    } catch (error) {
        console.log(`diff_view_browser: ${error.message}; trying once more`);
        session = await launch(browser, ['--disable-gpu']);
    }
    const {devtools, close} = session;
    let failures = 0;
    try {
        await devtools.send('Page.addScriptToEvaluateOnNewDocument', {source: `
            window.__violations = [];
            document.addEventListener('securitypolicyviolation', (e) => window.__violations.push(e.violatedDirective + ' ' + e.blockedURI));
        `});
        let count = 0;
        const load = async (diff, options) => {
            const file = path.join(dir, `page${count++}.html`);
            fs.writeFileSync(file, page(diff, options));
            await devtools.send('Page.navigate', {url: pathToFileURL(file).href});
            await waitFor('the diff to render', () => devtools.evaluate(
                `document.readyState === 'complete' && !!document.querySelector('main .bar')`), 10000);
            await sleep(100);
        };
        const width = (w) => devtools.send('Emulation.setDeviceMetricsOverride',
            {width: w, height: 800, deviceScaleFactor: 2, mobile: w < 700});
        async function check(name, body) {
            try {
                await body();
                console.log(`ok - ${name}`);
            } catch (error) {
                failures++;
                console.log(`not ok - ${name}: ${error.message}`);
            }
        }
        const equal = (actual, expected, what) => {
            if (JSON.stringify(actual) !== JSON.stringify(expected))
                throw new Error(`${what}: got ${JSON.stringify(actual)}, want ${JSON.stringify(expected)}`);
        };
        const ev = (expression) => devtools.evaluate(expression);

        await width(390);
        await load(sample);
        await check('our own script and style run under the policy; nothing is blocked', async () => {
            equal(await ev('window.__violations'), [], 'violations');
            equal(await ev('getComputedStyle(document.body).backgroundColor'), 'rgb(18, 20, 26)', 'theme background');
        });
        await check('file list, badges and counts', async () => {
            equal(await ev(`[...document.querySelectorAll('.files li .path')].map((e) => e.textContent)`),
                ['src/main.c', 'a.txt \u2192 b.txt', 'run.sh', 'logo.png', 'long.txt'], 'paths');
            equal(await ev(`[...document.querySelectorAll('.files li .badge')].map((e) => e.textContent)`),
                ['renamed 100%', 'mode 100644 \u2192 100755', 'binary'], 'badges');
            equal(await ev(`document.querySelector('.bar .summary').textContent`), '5 files +2 \u22122', 'summary');
        });
        await check('word highlights mark only what changed', async () => {
            equal(await ev(`[...document.querySelectorAll('#file-0 .wd')].map((e) => e.textContent)`), ['1', '2'], 'words');
        });
        await check('binary files, renames and mode changes say so', async () => {
            const notes = await ev(`[...document.querySelectorAll('.file-notes')].map((e) => e.textContent)`);
            equal(notes, ['The contents are unchanged.', 'Only the mode changed.', 'Binary file; its contents are not shown.'], 'notes');
        });
        await check('long unchanged runs collapse and expand on tap', async () => {
            const before = await ev(`document.querySelectorAll('#file-4 .row').length`);
            const label = await ev(`document.querySelector('#file-4 .expand').textContent`);
            equal(label, '\u22ef 27 unchanged lines', 'button');
            await ev(`document.querySelector('#file-4 .expand').click()`);
            equal(await ev(`document.querySelectorAll('#file-4 .row').length`), before + 27, 'rows after expanding');
        });
        await check('side by side needs a wide screen', async () => {
            equal(await ev(`document.querySelector('.toggle').disabled`), true, 'disabled on a phone');
            await width(1024);
            await sleep(100);
            equal(await ev(`document.querySelector('.toggle').disabled`), false, 'enabled when wide');
            await ev(`document.querySelector('.toggle').click()`);
            equal(await ev(`document.querySelector('main').classList.contains('side')`), true, 'side class');
            equal(await ev(`getComputedStyle(document.querySelector('#file-0 .row')).gridTemplateColumns.split(' ').length`), 4,
                'four columns');
            equal(await ev(`[...document.querySelectorAll('#file-0 .row')][1].querySelectorAll('.text')[0].textContent`),
                'int x = 1;', 'old text on the left');
            await width(390);
            await sleep(100);
            equal(await ev(`document.querySelector('main').classList.contains('side')`), false, 'back to unified when narrow');
        });
        await check('jump links scroll to a file and draw it', async () => {
            await ev(`window.scrollTo(0, 0)`);
            await ev(`document.querySelectorAll('.files li button')[4].click()`);
            await sleep(50);
            const [top, bar, height] = await ev(`[document.getElementById('file-4').getBoundingClientRect().top,
                document.querySelector('.bar').getBoundingClientRect().bottom, innerHeight]`);
            if (top < bar - 1 || top > height - 48)
                throw new Error(`file 4 is at ${top}, below a bar ending at ${bar} in ${height}`);
            if (await ev('window.scrollY') <= 0)
                throw new Error('the page did not scroll');
        });
        await check('tapping a file header collapses it', async () => {
            await ev(`document.querySelector('#file-0 .file-head').click()`);
            equal(await ev(`getComputedStyle(document.querySelector('#file-0 .body')).display`), 'none', 'hidden body');
        });

        await load(hostile);
        await check('nothing in a diff runs or styles the page', async () => {
            equal(await ev('window.__pwned'), undefined, 'script ran');
            equal(await ev('document.querySelectorAll("main img, main style, main a, main script").length'), 0, 'elements');
            equal(await ev('getComputedStyle(document.body).display'), 'block', 'body display');
            const text = await ev(`document.querySelector('main').textContent`);
            for (const literal of ['</script><script>window.__pwned = "removed"</script>', '<img src=x onerror=',
                '<!-- <a href="javascript:', '\ufffd\ufffd done'])
                if (!text.includes(literal))
                    throw new Error(`missing literal text ${literal}`);
        });
        await check('very long lines are cut for display', async () => {
            const cut = await ev(`[...document.querySelectorAll('.cut')].map((e) => e.textContent)`);
            equal(cut, [' \u2026 196000 more characters'], 'cut marker');
        });

        const many = [];
        for (let f = 0; f < 120; f++)
            many.push(`diff --git a/f${f} b/f${f}`, `--- a/f${f}`, `+++ b/f${f}`, hunk(150, 1));
        many.push('diff --git a/huge b/huge', '--- a/huge', '+++ b/huge', hunk(5000, 2));
        await load(many.join('\n'), {truncated: true});
        await check('large diffs are drawn lazily, capped, and say when cut', async () => {
            const drawn = await ev(`document.querySelectorAll('.row').length`);
            if (drawn >= 120 * 151)
                throw new Error(`all ${drawn} rows drawn at once`);
            equal(await ev(`document.querySelectorAll('.notice').length`), 1, 'truncation notice');
            equal(await ev(`document.querySelector('#file-120 .show-file').textContent`), 'Show this file', 'held file');
            await ev(`document.querySelector('#file-120 .show-file').click()`);
            const rows = await ev(`document.querySelectorAll('#file-120 .row').length`);
            if (rows < 7)
                throw new Error(`only ${rows} rows after Show`);
            await ev(`window.scrollTo(0, document.body.scrollHeight / 2)`);
            await sleep(200);
            const later = await ev(`document.querySelectorAll('.row').length`);
            if (later <= drawn)
                throw new Error('scrolling drew nothing more');
        });

        const files = [];
        for (let f = 0; f < 600; f++)
            files.push(`diff --git a/n${f} b/n${f}`, 'old mode 100644', 'new mode 100755');
        await load(files.join('\n'));
        await check('only the first 500 files get page elements', async () => {
            equal(await ev(`document.querySelectorAll('section.file').length`), 500, 'sections');
            equal(await ev(`document.querySelectorAll('.files li').length`), 500, 'list items');
            equal(await ev(`document.querySelector('.bar .summary').textContent`), '600 files +0 \u22120', 'summary');
            const notice = await ev(`document.querySelector('.notice').textContent`);
            if (!notice.startsWith('100 more files are not shown'))
                throw new Error(notice);
        });

        await load('');
        await check('an empty diff says so', async () => {
            equal(await ev(`document.querySelector('.notice').textContent`), 'No changes.', 'notice');
        });
    } finally {
        await close();
        fs.rmSync(dir, {recursive: true, force: true});
    }
    if (failures) {
        console.log(`${failures} diff view check(s) failed`);
        process.exit(1);
    }
    console.log('diff_view_browser: all passed');
}

main().catch((error) => {
    console.error(error);
    process.exit(1);
});
