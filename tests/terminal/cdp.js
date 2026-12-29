// A small Chrome DevTools protocol client for the terminal page tests, using
// only node built-ins (child_process, fetch, WebSocket).

'use strict';

const {spawn, execFileSync} = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

function findBrowser(argument) {
    if (argument)
        return argument;
    for (const name of ['chromium', 'chromium-browser', 'google-chrome', 'google-chrome-stable', 'chrome']) {
        try {
            return execFileSync('which', [name], {encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore']}).trim();
        } catch (error) {
        }
    }
    return null;
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function waitFor(what, check, timeoutMs = 5000) {
    const deadline = Date.now() + timeoutMs;
    for (;;) {
        const value = await check();
        if (value)
            return value;
        if (Date.now() > deadline)
            throw new Error(`timed out waiting for ${what}`);
        await sleep(25);
    }
}

class Devtools {
    constructor(url) {
        this.nextId = 1;
        this.pending = new Map();
        this.socket = new WebSocket(url);
        this.socket.onmessage = (event) => {
            const message = JSON.parse(event.data);
            const waiter = this.pending.get(message.id);
            if (!waiter)
                return;
            this.pending.delete(message.id);
            if (message.error)
                waiter.reject(new Error(message.error.message));
            else
                waiter.resolve(message.result);
        };
        this.opened = new Promise((resolve, reject) => {
            this.socket.onopen = resolve;
            this.socket.onerror = reject;
        });
    }

    send(method, params = {}) {
        const id = this.nextId++;
        this.socket.send(JSON.stringify({id, method, params}));
        return new Promise((resolve, reject) => this.pending.set(id, {resolve, reject}));
    }

    async evaluate(expression) {
        const result = await this.send('Runtime.evaluate', {expression, returnByValue: true, awaitPromise: true});
        if (result.exceptionDetails)
            throw new Error(`page error: ${result.exceptionDetails.exception?.description || result.exceptionDetails.text}`);
        return result.result.value;
    }
}

// Records every message the page posts to a native handler.
const nativeStub = `
    window.__messages = [];
    window.webkit = {messageHandlers: new Proxy({}, {
        get: (_, name) => ({postMessage: (body) => window.__messages.push([name, body])}),
    })};
`;

// Starts headless Chromium on about:blank and connects to its page.
async function launch(browser, extraArgs = []) {
    const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'terminal-browser-'));
    const child = spawn(browser, [
        '--headless=new', '--no-sandbox', '--no-first-run', '--no-default-browser-check',
        '--allow-file-access-from-files', '--window-size=800,600',
        ...extraArgs,
        '--remote-debugging-port=0', `--user-data-dir=${profile}`, 'about:blank',
    ], {stdio: 'ignore'});
    const ended = new Promise((resolve) => child.once('exit', resolve));
    const close = async () => {
        child.kill();
        await Promise.race([ended, sleep(5000)]);
        // Its helper processes can still write there for a moment. A folder
        // left behind is no failure of a test.
        try {
            fs.rmSync(profile, {recursive: true, force: true, maxRetries: 10, retryDelay: 200});
        } catch (error) {
            console.log(`# ${profile} was not removed: ${error.code}`);
        }
    };
    try {
        const portFile = path.join(profile, 'DevToolsActivePort');
        const port = await waitFor('DevTools port', () =>
            fs.existsSync(portFile) && fs.readFileSync(portFile, 'utf8').split('\n')[0], 15000);
        const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
        const target = targets.find((t) => t.type === 'page');
        const devtools = new Devtools(target.webSocketDebuggerUrl);
        await devtools.opened;
        await devtools.send('Page.enable');
        await devtools.send('Runtime.enable');
        return {devtools, close};
    } catch (error) {
        await close();
        throw error;
    }
}

module.exports = {findBrowser, sleep, waitFor, Devtools, nativeStub, launch};
