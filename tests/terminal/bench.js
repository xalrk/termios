// Measures the terminal page in headless Chromium: how long it takes to
// become ready, and how fast the Canvas and WebGL renderers take a large,
// colourful output (throughput and frame times). Numbers from a desktop
// software renderer only compare the two; they say little about an iPhone.
//
// Usage: node tests/terminal/bench.js [path-to-chrome] [--megabytes N] [--runs N]

'use strict';

const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {findBrowser, waitFor, nativeStub, launch} = require('./cdp');

const page = pathToFileURL(path.join(__dirname, '../../app/terminal/xterm-term.html')).href;
const args = process.argv.slice(2);
const option = (name, fallback) => {
    const index = args.indexOf(name);
    return index >= 0 ? Number(args[index + 1]) : fallback;
};
const megabytes = option('--megabytes', 8);
const runs = option('--runs', 5);
const browser = findBrowser(args[0] && !args[0].startsWith('--') ? args[0] : null);

// Software WebGL in headless Chromium.
const gpuFlags = ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist'];

function percentile(values, p) {
    if (values.length === 0)
        return 0;
    const sorted = [...values].sort((a, b) => a - b);
    return sorted[Math.min(sorted.length - 1, Math.floor(p * sorted.length))];
}

async function openPage(devtools, style) {
    await devtools.send('Page.addScriptToEvaluateOnNewDocument', {
        source: `${nativeStub}; window.__terminalInitialStyle = ${JSON.stringify(style)};`,
    });
    const started = Date.now();
    await devtools.send('Page.navigate', {url: page});
    await waitFor('load', async () => (await devtools.evaluate(
        'window.__messages?.some(([name]) => name === "load") ?? false')), 20000);
    return Date.now() - started;
}

async function startup() {
    const times = [];
    const marks = [];
    for (let run = 0; run < runs; run++) {
        const {devtools, close} = await launch(browser, gpuFlags);
        try {
            times.push(await openPage(devtools, {}));
            marks.push(await devtools.evaluate(`(() => {
                const nav = performance.getEntriesByType('navigation')[0];
                const scripts = performance.getEntriesByType('resource')
                    .filter((entry) => entry.name.endsWith('.js'))
                    .map((entry) => [entry.name.split('/').pop(), Math.round(entry.duration)]);
                return {domContentLoaded: Math.round(nav?.domContentLoadedEventEnd ?? 0),
                        ready: Math.round(window.__terminalReadyAt ?? performance.now()), scripts};
            })()`));
        } finally {
            await close();
        }
    }
    console.log(`startup (navigation to ready message), ${runs} runs: median ${percentile(times, 0.5)} ms, ` +
        `min ${Math.min(...times)} ms, max ${Math.max(...times)} ms`);
    console.log(`  DOMContentLoaded median ${percentile(marks.map((m) => m.domContentLoaded), 0.5)} ms; ` +
        `scripts: ${marks[0].scripts.map(([name, ms]) => `${name} ${ms} ms`).join(', ')}`);
}

async function renderer(name) {
    const {devtools, close} = await launch(browser, gpuFlags);
    try {
        await openPage(devtools, {renderer: name});
        if (name === 'webgl')
            await waitFor('WebGL', async () => (await devtools.evaluate('exports.rendererName()')) === 'webgl', 5000)
                .catch(() => null);
        const active = await devtools.evaluate('exports.rendererName()');
        const result = await devtools.evaluate(`(async () => {
            // Lines of 256-colour and truecolour text with Unicode.
            const words = ['build', 'ok', 'warning', 'αβγ', '漢字', 'done', '█▓▒░', 'test'];
            let text = '';
            let i = 0;
            while (text.length < 64 * 1024) {
                let line = '';
                for (let w = 0; w < 10; w++) {
                    const c = (i * 7 + w * 13) % 256;
                    line += '\\x1b[38;5;' + c + 'm' + words[(i + w) % words.length] + ' ';
                    line += '\\x1b[38;2;' + (c * 3 % 256) + ';' + (c * 5 % 256) + ';' + (c * 11 % 256) + 'm#' + i;
                }
                text += line + '\\x1b[0m\\r\\n';
                i++;
            }
            const block = unescape(encodeURIComponent(text)); // UTF-8 as latin1, like the app sends
            const chunks = [];
            for (let offset = 0; offset < block.length; offset += 16384)
                chunks.push(block.slice(offset, offset + 16384));
            const total = ${megabytes} * 1024 * 1024;
            const frames = [];
            let last = performance.now();
            let running = true;
            const tick = (now) => {
                frames.push(now - last);
                last = now;
                if (running)
                    requestAnimationFrame(tick);
            };
            requestAnimationFrame(tick);
            const start = performance.now();
            let sent = 0;
            while (sent < total) {
                for (const chunk of chunks) {
                    await exports.write(chunk);
                    sent += chunk.length;
                }
            }
            const elapsed = performance.now() - start;
            await new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(resolve)));
            running = false;
            return {bytes: sent, elapsed, frames};
        })()`);
        const intervals = result.frames.slice(1);
        console.log(`${name} (active: ${active}): ${(result.bytes / 1048576 / (result.elapsed / 1000)).toFixed(1)} MB/s, ` +
            `${intervals.length} frames, frame interval p50 ${percentile(intervals, 0.5).toFixed(1)} ms, ` +
            `p95 ${percentile(intervals, 0.95).toFixed(1)} ms, max ${Math.max(...intervals).toFixed(1)} ms, ` +
            `long (>50 ms) ${intervals.filter((t) => t > 50).length}`);
    } finally {
        await close();
    }
}

async function main() {
    if (!browser) {
        console.log('bench: no Chromium or Chrome found');
        return;
    }
    await startup();
    await renderer('canvas');
    await renderer('webgl');
}

main().catch((error) => {
    console.error(`bench: ${error.stack || error}`);
    process.exitCode = 1;
});
