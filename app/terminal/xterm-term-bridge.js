/**
 * xterm-term-bridge.js — xterm.js terminal bridge for ios-linuxkit.
 *
 * Drop-in alternative to term.js (Ghostty). Uses the same native bridge API
 * (window.exports / webkit.messageHandlers) so the Obj-C host code doesn't
 * need changes — only the HTML entry point differs (xterm-term.html vs term.html).
 *
 * Build switch: in Terminal.m, load xterm-term.html instead of term.html to use
 * the xterm.js renderer instead of Ghostty WebGL/Canvas2D.
 */

// Pure helpers, kept free of DOM and xterm.js so tests/terminal can load this
// file with plain node.
const TerminalBridgeHelpers = (() => {
    'use strict';

    const PASTE_START = '\x1b[200~';
    const PASTE_END = '\x1b[201~';

    // Text as a terminal paste: line breaks become CR, like a typed Enter.
    // In bracketed paste mode the text is wrapped in paste markers, and every
    // ESC and C1 control in it is dropped, as other terminals do, so no
    // arrangement of the text can form an end marker and have the rest run
    // as typed commands (removing whole markers once is not enough:
    // "ESC[20 ESC[201~ 1~" leaves a new marker behind).
    function preparePaste(text, bracketed) {
        let data = String(text ?? '').replace(/\r\n|\n/g, '\r');
        if (!bracketed)
            return data;
        data = data.replace(/[\u001b\u0080-\u009f]/g, '');
        return PASTE_START + data + PASTE_END;
    }

    // Whether the program takes scroll gestures itself: on the alternate
    // screen (which has no scrollback) or with mouse reporting that includes
    // the wheel. X10 mode reports button presses only.
    function wantsApplicationScroll(mouseTrackingMode, bufferType) {
        if (bufferType === 'alternate')
            return true;
        return mouseTrackingMode === 'vt200' || mouseTrackingMode === 'drag' || mouseTrackingMode === 'any';
    }

    // Turns pixel deltas into whole lines, carrying the partial line over to
    // the next call and dropping it when the direction changes.
    function scrollLines(state, deltaY, lineHeight) {
        if (!Number.isFinite(deltaY) || !Number.isFinite(lineHeight) || lineHeight <= 0)
            return 0;
        if (deltaY * state.remainder < 0)
            state.remainder = 0;
        state.remainder += deltaY;
        const lines = Math.trunc(state.remainder / lineHeight) || 0;
        state.remainder -= lines * lineHeight;
        return lines;
    }

    // OSC 52 payload "<selections>;<base64>". Returns {query: true} for a
    // read request, {text} for a write, or null when malformed or too large.
    function parseOsc52(data, maxLength = 1 << 20) {
        const value = String(data ?? '');
        const split = value.indexOf(';');
        if (split < 0)
            return null;
        const selections = value.slice(0, split);
        const payload = value.slice(split + 1);
        if (!/^[cpqs0-7]*$/.test(selections))
            return null;
        if (payload === '?')
            return {query: true};
        if (payload.length === 0 || payload.length > maxLength)
            return null;
        if (!/^[A-Za-z0-9+/]*={0,2}$/.test(payload) || payload.length % 4 === 1)
            return null;
        let binary;
        try {
            binary = atob(payload);
        } catch (error) {
            return null;
        }
        const bytes = new Uint8Array(binary.length);
        for (let i = 0; i < binary.length; i++)
            bytes[i] = binary.charCodeAt(i);
        try {
            return {text: new TextDecoder('utf-8', {fatal: true}).decode(bytes)};
        } catch (error) {
            return null;
        }
    }

    // The link whose range covers the 1-based cell (x, y). Link ranges are
    // inclusive and can span rows.
    function linkContaining(links, x, y) {
        for (const link of links || []) {
            const range = link?.range;
            if (!range?.start || !range?.end)
                continue;
            const afterStart = y > range.start.y || (y === range.start.y && x >= range.start.x);
            const beforeEnd = y < range.end.y || (y === range.end.y && x <= range.end.x);
            if (afterStart && beforeEnd)
                return link;
        }
        return null;
    }

    // Keyboard protocols a program can ask for: the kitty keyboard protocol
    // (CSI > u push, CSI < u pop, CSI = u set, CSI ? u query; one stack per
    // screen) and xterm's modifyOtherKeys (CSI > 4 ; level m). The native key
    // path encodes keys from the active state (app/TerminalKeys.h).
    const KITTY_SUPPORTED = 0b101; // disambiguate, alternate keys
    const KITTY_STACK_LIMIT = 16;

    function createKeyboardProtocol() {
        return {kitty: {normal: [0], alternate: [0]}, modifyOtherKeys: 0};
    }

    function firstParam(params, index, fallback) {
        const value = params?.[index];
        const number = Array.isArray(value) ? value[0] : value;
        return Number.isInteger(number) && number >= 0 ? number : fallback;
    }

    function kittyStack(state, screen) {
        return state.kitty[screen === 'alternate' ? 'alternate' : 'normal'];
    }

    function kittyFlags(state, screen) {
        const stack = kittyStack(state, screen);
        return stack[stack.length - 1] || 0;
    }

    // Handles CSI <prefix> ... u. Returns the reply to send, or ''.
    function kittyKeyboardCsi(state, prefix, params, screen) {
        const stack = kittyStack(state, screen);
        switch (prefix) {
            case '>':
                stack.push(firstParam(params, 0, 0) & KITTY_SUPPORTED);
                if (stack.length > KITTY_STACK_LIMIT)
                    stack.shift();
                return '';
            case '<': {
                const count = Math.max(1, firstParam(params, 0, 1));
                if (count >= stack.length)
                    stack.splice(0, stack.length, 0);
                else
                    stack.length -= count;
                return '';
            }
            case '=': {
                const flags = firstParam(params, 0, 0) & KITTY_SUPPORTED;
                const mode = firstParam(params, 1, 1) || 1;
                const top = stack.length - 1;
                if (mode === 1)
                    stack[top] = flags;
                else if (mode === 2)
                    stack[top] |= flags;
                else if (mode === 3)
                    stack[top] &= ~flags;
                return '';
            }
            case '?':
                return `\x1b[?${kittyFlags(state, screen)}u`;
            default:
                return '';
        }
    }

    // Handles CSI > Pp ; Pv m, CSI > Pp n and CSI ? Pp m for Pp = 4.
    // Returns the reply to send, '' for none, or null for another Pp.
    function modifyOtherKeysCsi(state, prefix, final, params) {
        if (firstParam(params, 0, -1) !== 4)
            return null;
        if (prefix === '>' && final === 'm')
            state.modifyOtherKeys = Math.min(2, firstParam(params, 1, 0));
        else if (prefix === '>' && final === 'n')
            state.modifyOtherKeys = 0;
        else if (prefix === '?' && final === 'm')
            return `\x1b[>4;${state.modifyOtherKeys}m`;
        return '';
    }

    // Whether a touch from start to end is a tap: one finger, short, still.
    function isTap(start, end, maxMove = 10, maxDuration = 500) {
        if (!start || !end)
            return false;
        return Math.hypot(end.x - start.x, end.y - start.y) <= maxMove && end.time - start.time <= maxDuration;
    }

    // The 0-based viewport cell under a point, clamped to the grid, with the
    // point in pixels from the screen's top left (for SGR pixel mode).
    function cellAtPoint(x, y, rect, cellWidth, cellHeight, cols, rows) {
        if (!rect || !(cellWidth > 0) || !(cellHeight > 0) || !Number.isFinite(x) || !Number.isFinite(y))
            return null;
        const px = Math.max(0, x - rect.left);
        const py = Math.max(0, y - rect.top);
        return {
            col: Math.max(0, Math.min(cols - 1, Math.floor(px / cellWidth))),
            row: Math.max(0, Math.min(rows - 1, Math.floor(py / cellHeight))),
            x: Math.round(px),
            y: Math.round(py),
        };
    }

    // Text from a program for the app's own UI: control and bidirectional
    // override characters removed, trimmed, capped.
    function cleanText(text, limit = 200) {
        const clean = String(text ?? '')
            .replace(/[\u0000-\u001f\u007f-\u009f\u200e\u200f\u202a-\u202e\u2066-\u2069\u061c]/g, ' ')
            .replace(/\s+/g, ' ')
            .trim();
        return Array.from(clean).slice(0, limit).join('');
    }

    // OSC 7 "file://host/path": the decoded path, or null.
    function parseOsc7(data) {
        const match = /^file:\/\/[^/]*(\/.*)$/.exec(String(data ?? ''));
        if (!match)
            return null;
        try {
            const path = decodeURIComponent(match[1]);
            return /[\u0000-\u001f]/.test(path) || path.length > 4096 ? null : path;
        } catch (error) {
            return null;
        }
    }

    // OSC 9;4;state;value (ConEmu progress): state 0 clears, 1 normal, 2
    // error, 3 indeterminate, 4 paused. Returns {state, value} or null when
    // data is not a progress report.
    function parseProgress(data) {
        const match = /^4(?:;(\d*)(?:;(\d*))?)?$/.exec(String(data ?? ''));
        if (!match)
            return null;
        const state = match[1] ? Number(match[1]) : 0;
        if (state > 4)
            return null;
        const value = match[2] ? Math.min(100, Number(match[2])) : 0;
        return {state, value: state === 0 || state === 3 ? 0 : value};
    }

    // A desktop notification: OSC 9 ; body (iTerm2) or OSC 777 ; notify ;
    // title ; body (urxvt, foot). Returns {title, body} or null.
    function parseNotification(code, data) {
        const text = String(data ?? '');
        if (code === 9) {
            if (parseProgress(text) || /^\d+;/.test(text))
                return null;
            const body = cleanText(text);
            return body ? {title: '', body} : null;
        }
        if (code === 777) {
            const parts = text.split(';');
            if (parts[0] !== 'notify' || parts.length < 2)
                return null;
            const title = cleanText(parts[1], 80);
            const body = cleanText(parts.slice(2).join(';'));
            return title || body ? {title, body} : null;
        }
        return null;
    }

    // Allows `burst` events at once and then one per `interval` ms.
    // What VoiceOver should say for new output: the non-empty lines, joined,
    // cut to maxChars.
    function announcement(lines, maxChars = 300) {
        const text = lines.map((line) => cleanText(line, maxChars)).filter((line) => line.length > 0).join('. ');
        return text.length > maxChars ? `${text.slice(0, maxChars - 1)}…` : text;
    }

    function createRateLimiter(burst, interval) {
        let tokens = burst;
        let last = null;
        return (now) => {
            if (last !== null)
                tokens = Math.min(burst, tokens + (now - last) / interval);
            last = now;
            if (tokens < 1)
                return false;
            tokens -= 1;
            return true;
        };
    }

    // Escape sequences that put a fresh terminal back into the modes a
    // program had set, for after the page was reloaded: the replayed output
    // is only the recent part and may not contain them. Each is idempotent.
    function modePrefix(state) {
        let out = '';
        const set = (mode) => { out += `\x1b[?${mode}h`; };
        if (state.kittyNormal)
            out += `\x1b[=${state.kittyNormal};1u`;
        if (state.alternate) {
            set(1049);
            if (state.kittyAlternate)
                out += `\x1b[=${state.kittyAlternate};1u`;
        }
        if (state.applicationCursor)
            set(1);
        if (state.applicationKeypad)
            out += '\x1b=';
        if (state.bracketedPaste)
            set(2004);
        const mouse = {x10: 9, vt200: 1000, drag: 1002, any: 1003}[state.mouse];
        if (mouse) {
            set(mouse);
            const encoding = {SGR: 1006, SGR_PIXELS: 1016}[state.mouseEncoding];
            if (encoding)
                set(encoding);
        }
        if (state.focus)
            set(1004);
        if (state.modifyOtherKeys)
            out += `\x1b[>4;${state.modifyOtherKeys}m`;
        if (state.cursorHidden)
            out += '\x1b[?25l';
        return out;
    }

    // Watermark flow control: add() resolves at once while the bytes waiting
    // are at or below highWater, otherwise once done() brings them down to
    // lowWater.
    function createFlowControl(highWater, lowWater) {
        let pending = 0;
        const waiters = [];
        return {
            get pending() {
                return pending;
            },
            add(bytes) {
                pending += bytes;
                if (pending <= highWater)
                    return Promise.resolve();
                return new Promise((resolve) => waiters.push(resolve));
            },
            done(bytes) {
                pending = Math.max(0, pending - bytes);
                if (pending <= lowWater)
                    waiters.splice(0).forEach((resolve) => resolve());
            },
        };
    }

    // Shell integration (OSC 133): A prompt start, B command start, C
    // output start, D command end. Marks are {type, line} in buffer lines.
    // The prompt line above or below `from`, or null.
    function adjacentPrompt(marks, from, direction) {
        const prompts = marks.filter((mark) => mark.type === 'A' && mark.line >= 0).map((mark) => mark.line);
        if (direction < 0)
            return prompts.filter((line) => line < from).pop() ?? null;
        return prompts.find((line) => line > from) ?? null;
    }

    // The lines [start, end] of the last command's output: from its C mark
    // to the line before its D mark or the next prompt, or null.
    function lastOutputRange(marks, lastLine) {
        let index = -1;
        for (let i = marks.length - 1; i >= 0; i--) {
            if (marks[i].type === 'C' && marks[i].line >= 0) {
                index = i;
                break;
            }
        }
        if (index < 0)
            return null;
        const start = marks[index].line;
        let end = lastLine;
        for (let i = index + 1; i < marks.length; i++) {
            if ((marks[i].type === 'D' || marks[i].type === 'A') && marks[i].line >= start) {
                end = marks[i].type === 'D' && marks[i].column === 0 ? marks[i].line - 1 : marks[i].line - (marks[i].type === 'A' ? 1 : 0);
                break;
            }
        }
        return end >= start ? {start, end} : null;
    }

    return {
        announcement, modePrefix, createFlowControl, cleanText, parseOsc7, parseProgress, parseNotification, createRateLimiter, adjacentPrompt, lastOutputRange,
        isTap, cellAtPoint,
        preparePaste, wantsApplicationScroll, scrollLines, parseOsc52, linkContaining,
        createKeyboardProtocol, kittyKeyboardCsi, kittyFlags, modifyOtherKeysCsi,
    };
})();

if (typeof module === 'object' && module.exports)
    module.exports = TerminalBridgeHelpers;

(async () => {
    'use strict';
    if (typeof window === 'undefined')
        return;
    // Start-up marks, visible in the Web Inspector's timeline.
    const mark = (name) => performance.mark?.(`terminal-${name}`);
    mark('bridge-start');

    window.exports = {
        write() {},
        getSize: () => [0, 0],
        copy: () => false,
        setFocused() {},
        scrollToBottom() {},
        newScrollTop() {},
        updateStyle() {},
        getCharacterSize: () => [0, 0],
        clearScrollback() {},
        setUserGesture() {},
        setAccessibilityEnabled() {},
    };

    const terminalElement = document.getElementById('terminal');
    const { Terminal, FitAddon, WebLinksAddon, UnicodeGraphemesAddon, SerializeAddon, SearchAddon } = window.xtermModules || {};
    const { CanvasAddon } = window.CanvasAddon || {};
    if (!Terminal || !FitAddon || !WebLinksAddon) {
        window.__terminalBootstrapLog?.('terminal xterm modules were not loaded');
        return;
    }
    if (!CanvasAddon) {
        window.__terminalBootstrapLog?.('terminal xterm canvas addon was not loaded');
        return;
    }

    const ansiColorNames = [
        'black',
        'red',
        'green',
        'yellow',
        'blue',
        'magenta',
        'cyan',
        'white',
        'brightBlack',
        'brightRed',
        'brightGreen',
        'brightYellow',
        'brightBlue',
        'brightMagenta',
        'brightCyan',
        'brightWhite',
    ];

    // ── Native bridge (same as term.js) ──────────────────────────────────────
    const native = new Proxy({}, {
        get(_, prop) {
            return (...args) => {
                if (!window.webkit?.messageHandlers?.[prop])
                    return;
                let body = null;
                if (args.length == 1)
                    body = args[0];
                else if (args.length > 1)
                    body = args;
                window.webkit.messageHandlers[prop].postMessage(body);
            };
        }
    });

    // Fonts imported in the font picker. The web content process does not
    // see fonts the app registers in its own process, so the app hands each
    // one's URL (the termios-font scheme, served from the font's file) to the
    // page once per load; loadConfiguredFont waits for the face before the
    // terminal measures it.
    const importedFontFaces = new Map();

    function addFontFace(family, url) {
        family = String(family);
        if (importedFontFaces.has(family) || typeof FontFace !== 'function')
            return true;
        const loaded = (async () => {
            try {
                // Quoted: a family such as "3270 Nerd Font" is no CSS identifier.
                // Quotes and backslashes never reach here (ImportedFonts.m); the
                // URL is percent-encoded, so it has neither.
                const face = await new FontFace(`"${family}"`, `url("${String(url)}")`).load();
                document.fonts.add(face);
            } catch (error) {
                native.log(`imported font ${family} not loaded: ${error}`);
            }
        })();
        importedFontFaces.set(family, loaded);
        return true;
    }

    // ── Style state ──────────────────────────────────────────────────────────
    let styleState = {
        foregroundColor: '#d4d4d4',
        backgroundColor: '#1e1e1e',
        cursorColor: undefined,
        fontSize: 12,
        fontFamily: '"JetBrainsMono Nerd Font Mono", "FiraCode Nerd Font Mono", ui-monospace, "SFMono-Regular", Menlo, Monaco, monospace',
        colorPaletteOverrides: undefined,
        blinkCursor: false,
        cursorShape: 'BLOCK',
    };
    styleState = {...styleState, ...normalizeStyleUpdate(window.__terminalInitialStyle)};
    applyDocumentStyle(styleState);
    await loadConfiguredFont(styleState);
    mark('font-loaded');

    let resizeFrame = null;
    let pendingScrollSync = false;
    let lastNativeScrollHeight;
    let lastNativeScrollTop;
    let nativeScrollRequest = null;
    let oldProps = {};
    let xtermAppActive = null;
    let selectionAnchor = null;
    // The settings preview shows a selection and a solid cursor.
    let previewSelection = null;
    let replaying = 0;
    let reportedFocus = null;
    const applicationScrollState = {remainder: 0};
    let keyboardProtocol = TerminalBridgeHelpers.createKeyboardProtocol();
    // While VoiceOver runs: new output lines are announced at most once a
    // second, from the line after the last one announced.
    let accessibilityOn = false;
    let announcedLine = 0;
    let announceTimer = null;
    let shellMarks = [];
    const loadedScripts = new Map();
    // Up to 512 KiB may wait in xterm.js's parser before the app is told to
    // hold further output; it goes on below 128 KiB.
    const outputFlow = TerminalBridgeHelpers.createFlowControl(512 * 1024, 128 * 1024);
    const notificationLimiter = TerminalBridgeHelpers.createRateLimiter(3, 20000);

    // ── Terminal setup ────────────────────────────────────────────────────────
    const term = new Terminal({
        cols: 80,
        rows: 24,
        fontSize: styleState.fontSize,
        fontFamily: styleState.fontFamily,
        theme: themeForXterm(styleState),
        cursorBlink: styleState.blinkCursor,
        cursorStyle: cursorStyleForXterm(styleState.cursorShape),
        allowTransparency: true,
        scrollback: 10000,
        convertEol: false,
        // Keyboard input comes from TerminalView, and the hidden textarea is
        // made read-only below. Stdin stays enabled so that xterm.js can
        // answer the program: device attribute and cursor position reports,
        // colour queries, mouse reports.
        allowProposedApi: true,
        overviewRuler: {width: 0},
        smoothScrollDuration: 0,
        windowsMode: false,
    });

    const fitAddon = new FitAddon();
    const serializeAddon = SerializeAddon ? new SerializeAddon() : null;
    const searchAddon = SearchAddon ? new SearchAddon() : null;
    let rendererAddon = new CanvasAddon();
    let rendererName = 'canvas';
    term.loadAddon(rendererAddon);
    term.loadAddon(fitAddon);
    if (serializeAddon)
        term.loadAddon(serializeAddon);
    if (searchAddon) {
        term.loadAddon(searchAddon);
        searchAddon.onDidChangeResults?.((results) =>
            native.searchResults([results?.resultIndex ?? -1, results?.resultCount ?? 0]));
    }
    term.loadAddon(new WebLinksAddon());

    term.onData((data) => {
        // Replayed output was answered once already; do not answer its
        // queries again.
        if (replaying)
            return;
        native.sendInput(data);
        syncModes();
    });
    // Mouse reports in the default encoding are bytes, not text.
    term.onBinary((data) => {
        if (!replaying)
            native.sendBinary(data);
    });
    term.onResize(() => {
        native.resize();
        scheduleScrollSync();
    });
    term.onScroll(scheduleScrollSync);
    term.onCursorMove(syncModes);
    term.buffer.onBufferChange(syncModes);
    // The app needs only whether something is selected and a short sample;
    // copying reads the whole selection when asked.
    term.onSelectionChange(() => native.selectionChanged(term.getSelection().slice(0, 4096)));
    for (const prefix of ['>', '<', '=', '?']) {
        term.parser.registerCsiHandler({prefix, final: 'u'}, (params) => {
            const reply = TerminalBridgeHelpers.kittyKeyboardCsi(keyboardProtocol, prefix, params, term.buffer.active.type);
            if (reply && !replaying)
                native.sendInput(reply);
            syncModes();
            return true;
        });
    }
    for (const [prefix, final] of [['>', 'm'], ['>', 'n'], ['?', 'm']]) {
        term.parser.registerCsiHandler({prefix, final}, (params) => {
            const reply = TerminalBridgeHelpers.modifyOtherKeysCsi(keyboardProtocol, prefix, final, params);
            if (reply === null)
                return false;
            if (reply && !replaying)
                native.sendInput(reply);
            syncModes();
            return true;
        });
    }
    // A full reset (RIS, as sent by `reset`) drops keyboard protocol state, so
    // a program that crashed with the protocol on cannot leave keys garbled.
    term.parser.registerEscHandler({final: 'c'}, () => {
        keyboardProtocol = TerminalBridgeHelpers.createKeyboardProtocol();
        syncModes();
        return false;
    });
    // Window title (OSC 0 and 2), for the session's tab.
    term.onTitleChange((title) => syncProp('title', TerminalBridgeHelpers.cleanText(title, 100)));
    // The bell, for the session overview and an optional notification.
    // At most one bell message per 250 ms, so a flood of BEL bytes cannot
    // swamp the app.
    let lastBell = 0;
    term.onBell(() => {
        const now = Date.now();
        if (replaying || now - lastBell < 250)
            return;
        lastBell = now;
        native.bell(true);
    });
    // Current directory (OSC 7), kept per session.
    term.parser.registerOscHandler(7, (data) => {
        const path = TerminalBridgeHelpers.parseOsc7(data);
        if (path !== null)
            syncProp('workingDirectory', path);
        return true;
    });
    // Shell integration marks (OSC 133): prompts and command output.
    term.parser.registerOscHandler(133, (data) => {
        const type = String(data).charAt(0);
        if (!'ABCD'.includes(type) || !type)
            return true;
        const marker = term.registerMarker(0);
        if (marker) {
            shellMarks.push({type, marker, column: term.buffer.active.cursorX});
            shellMarks = shellMarks.filter((mark) => !mark.marker.isDisposed).slice(-2000);
            syncProp('hasPromptMarks', true);
            // A or B: the shell waits for a command; C: one is running.
            syncProp('shellState', type);
        }
        return true;
    });
    // Progress (OSC 9;4) for the tab, and notifications (OSC 9, OSC 777)
    // for the app to show when the session is not on screen.
    term.parser.registerOscHandler(9, (data) => {
        const progress = TerminalBridgeHelpers.parseProgress(data);
        if (progress) {
            syncProp('progressState', progress.state);
            syncProp('progressValue', progress.value);
            return true;
        }
        postNotification(TerminalBridgeHelpers.parseNotification(9, data));
        return true;
    });
    term.parser.registerOscHandler(777, (data) => {
        postNotification(TerminalBridgeHelpers.parseNotification(777, data));
        return true;
    });
    term.parser.registerOscHandler(52, (data) => {
        // Writes go to the clipboard. Reads are passed to the app, which
        // answers them only if the user turned that on in settings.
        const request = TerminalBridgeHelpers.parseOsc52(data);
        if (request && typeof request.text === 'string' && request.text.length > 0 && !replaying)
            native.clipboardWrite(request.text);
        else if (request?.query && !replaying)
            native.clipboardRead(true);
        return true;
    });

    // The layout report of termios doctor terminal (OSC 6973 with "?"): the
    // page sends its part to the app, which adds the views and the keyboard
    // and answers the program.
    term.parser.registerOscHandler(6973, (data) => {
        if (data === '?' && !replaying)
            native.terminalReport(layoutReport());
        return true;
    });

    term.open(terminalElement);
    mark('opened');
    installNativeFocusAdapter();
    installUnicodeWidths();
    disableWebTextInput();
    installFocusBridge();
    fitAddon.fit();
    syncModes();
    scheduleScrollSync();
    if (styleState.renderer === 'webgl')
        useRenderer('webgl');
    if (styleState.inlineImages)
        useInlineImages(true);

    // ── Resize handling ──────────────────────────────────────────────────────
    function fitTerminal() {
        if (resizeFrame !== null)
            return;
        resizeFrame = requestAnimationFrame(() => {
            resizeFrame = null;
            fitAddon.fit();
            native.resize();
            scheduleScrollSync();
        });
    }

    const ro = new ResizeObserver(() => fitTerminal());
    ro.observe(terminalElement);

    // ── Exports (native → JS) ────────────────────────────────────────────────
    function latin1StringToBytes(str) {
        const bytes = new Uint8Array(str.length);
        for (let i = 0; i < str.length; i++) {
            bytes[i] = str.charCodeAt(i) & 0xff;
        }
        return bytes;
    }

    window.exports = {
        addFontFace,
        // The app sends the next chunk when this settles: at once while
        // little output is waiting to be parsed, otherwise when xterm.js has
        // caught up, so a flood waits for the terminal instead of queueing
        // without bound in the web view.
        write(data) {
            const bytes = typeof data === 'string' ? latin1StringToBytes(data) : new Uint8Array(data);
            // A hidden page may get its timers throttled or stopped, and
            // xterm.js parses from a timer; parse inside this call instead,
            // so titles, bells and modes keep up while the app waits for it.
            if (document.hidden && typeof term._core?.writeSync === 'function') {
                term._core.writeSync(bytes);
                afterWrite();
                return Promise.resolve();
            }
            const ready = outputFlow.add(bytes.length);
            term.write(bytes, () => {
                afterWrite();
                outputFlow.done(bytes.length);
            });
            return ready;
        },
        pendingOutput() {
            return outputFlow.pending;
        },
        // [0, 0] while the page is laid out at the off-screen placeholder
        // size (10000 points), so a grid fitted to it is never reported.
        getSize() {
            if (window.innerWidth >= 5000 || window.innerHeight >= 5000)
                return [0, 0];
            return [term.cols, term.rows];
        },
        // The last line with text at or above the cursor, for previews.
        lastLine() {
            const buffer = term.buffer.active;
            for (let y = buffer.baseY + buffer.cursorY; y >= 0; y--) {
                const text = buffer.getLine(y)?.translateToString(true).trim();
                if (text)
                    return text.slice(0, 200);
            }
            return '';
        },
        cursorPosition() {
            return [term.buffer.active.cursorX, term.buffer.active.cursorY];
        },
        copy() {
            return term.getSelection();
        },
        beginSelection(x, y) {
            selectionAnchor = selectionCell(x, y);
            if (selectionAnchor)
                term.select(selectionAnchor.col, selectionAnchor.row, 1);
        },
        extendSelection(x, y) {
            const end = selectionCell(x, y);
            if (!selectionAnchor || !end)
                return;
            const a = selectionAnchor.row * term.cols + selectionAnchor.col;
            const b = end.row * term.cols + end.col;
            const start = Math.min(a, b);
            term.select(start % term.cols, Math.floor(start / term.cols), Math.abs(a - b) + 1);
        },
        selectAll() { term.selectAll(); },
        showPreviewMarks(col, row, length) {
            previewSelection = {col, row, length};
            term.options.cursorInactiveStyle = 'block';
            // After the output already queued.
            term.write('', () => term.select(col, row, length));
        },
        // The URL of the link at a point: OSC 8 hyperlinks and plain URLs
        // found by the web links addon, both through xterm.js's link
        // providers, which answer synchronously.
        linkAt(x, y) {
            const cell = selectionCell(x, y);
            if (!cell)
                return null;
            const line = cell.row + 1;
            const links = [];
            for (const provider of term._core?._linkProviderService?.linkProviders || []) {
                try {
                    provider.provideLinks(line, (found) => {
                        if (Array.isArray(found))
                            links.push(...found);
                    });
                } catch (error) {
                    native.log(`terminal link lookup failed: ${error}`);
                }
            }
            const link = TerminalBridgeHelpers.linkContaining(links, cell.col + 1, line);
            return link ? String(link.text) : null;
        },
        clearSelection() { selectionAnchor = null; term.clearSelection(); },
        setFocused(focused) {
            terminalElement.classList.toggle('terminal-focused', !!focused);
            setXtermAppActive(!!focused);
            reportFocus(!!focused);
        },
        scrollToBottom() {
            term.scrollToBottom();
            scheduleScrollSync();
        },
        newScrollTop(top) {
            if (!Number.isFinite(top))
                return;
            const cellHeight = getCellSize().height;
            if (!cellHeight)
                return;
            const buffer = term.buffer.active;
            const line = Math.max(0, Math.min(buffer.baseY, Math.round(top / cellHeight)));
            // UIKit owns fractional offsets and momentum. Do not snap its
            // offset back to the rounded row when acknowledging this request.
            nativeScrollRequest = {buffer, line, cellHeight};
            term.scrollToLine(line);
            scheduleScrollSync();
        },
        async updateStyle(newStyle) {
            styleState = {...styleState, ...normalizeStyleUpdate(newStyle)};
            applyDocumentStyle(styleState);
            await loadConfiguredFont(styleState);

            if (term.options.fontSize !== styleState.fontSize)
                term.options.fontSize = styleState.fontSize;
            if (term.options.fontFamily !== styleState.fontFamily)
                term.options.fontFamily = styleState.fontFamily;
            term.options.cursorBlink = !!styleState.blinkCursor;
            term.options.cursorStyle = cursorStyleForXterm(styleState.cursorShape);
            term.options.theme = themeForXterm(styleState);
            if ((styleState.renderer === 'webgl' ? 'webgl' : 'canvas') !== rendererName)
                await useRenderer(styleState.renderer);
            await useInlineImages(!!styleState.inlineImages);

            fitTerminal();
            if (previewSelection)
                term.select(previewSelection.col, previewSelection.row, previewSelection.length);
            term.refresh(0, term.rows - 1);
            scheduleScrollSync();
        },
        rendererName() {
            return rendererName;
        },
        // Bytes of decoded images held, or -1 when inline images are off.
        inlineImageStorage() {
            return imageAddon ? imageAddon.storageUsage : -1;
        },
        getCharacterSize() {
            const size = getCellSize();
            return [size.width || 0, size.height || 0];
        },
        clearScrollback() {
            term.clear();
            term.scrollToBottom();
            scheduleScrollSync();
        },
        // Scroll gestures for a program that takes them itself (see
        // wantsApplicationScroll). Each line scrolled becomes a wheel event
        // at the touch location, which xterm.js turns into a mouse wheel
        // report in the program's encoding, or into an arrow key on the
        // alternate screen, like xterm's alternate scroll mode.
        applicationScroll(deltaY, x, y) {
            const lines = TerminalBridgeHelpers.scrollLines(applicationScrollState, deltaY, getCellSize().height);
            const count = Math.min(Math.abs(lines), 100);
            for (let i = 0; i < count; i++) {
                term.element?.dispatchEvent(new WheelEvent('wheel', {
                    deltaY: Math.sign(lines),
                    deltaMode: WheelEvent.DOM_DELTA_LINE,
                    clientX: x,
                    clientY: y,
                    bubbles: true,
                    cancelable: true,
                }));
            }
        },
        // The normal screen and up to maxLines of scrollback as escape
        // sequences, for restoring after the app is closed. Modes and the
        // alternate screen are left out: the programs that set them will
        // not be running when this is restored.
        serialize(maxLines) {
            if (!serializeAddon)
                return null;
            return serializeAddon.serialize({
                scrollback: Math.max(0, Math.min(Number(maxLines) || 0, 100000)),
                excludeModes: true,
                excludeAltBuffer: true,
            });
        },
        // Writes a snapshot from serialize(), then a dim line saying what
        // happened since. Queries in it are not answered.
        restore(snapshot, note) {
            replaying++;
            const line = String(note || 'Restored from the previous session').replace(/[\x00-\x1f\x7f]/g, ' ');
            // Italic rather than dim, which is hard to read on some themes.
            term.write(`${String(snapshot || '')}\x1b[0m\r\n\x1b[3m-- ${line} --\x1b[0m\r\n`, () => {
                replaying--;
                afterWrite();
            });
        },
        // Finds text in the scrollback, forward (1) or backward (-1) from
        // the current match. Match counts arrive as searchResults messages.
        search(query, caseSensitive, direction, incremental) {
            if (!searchAddon || !query)
                return false;
            const options = {
                caseSensitive: !!caseSensitive,
                incremental: !!incremental && direction >= 0,
                decorations: {
                    matchBackground: '#665c00',
                    matchOverviewRuler: '#d0b000',
                    activeMatchBackground: '#d07000',
                    activeMatchColorOverviewRuler: '#ff8c00',
                },
            };
            const found = direction < 0 ? searchAddon.findPrevious(query, options) : searchAddon.findNext(query, options);
            scheduleScrollSync();
            return found;
        },
        clearSearch() {
            searchAddon?.clearDecorations();
            term.clearSelection();
        },
        // Scrolls to the previous (-1) or next (1) shell prompt; false if
        // there is none.
        jumpToPrompt(direction) {
            const line = TerminalBridgeHelpers.adjacentPrompt(currentMarks(), term.buffer.active.viewportY, direction);
            if (line === null)
                return false;
            term.scrollToLine(line);
            scheduleScrollSync();
            return true;
        },
        // The text of the last command's output, or null without marks.
        lastCommandOutput() {
            const range = lastOutputRange();
            return range ? linesText(range.start, range.end) : null;
        },
        selectLastCommandOutput() {
            const range = lastOutputRange();
            if (!range)
                return null;
            term.selectLines(range.start, range.end);
            return linesText(range.start, range.end);
        },
        // Output shown before the web content process was restarted.
        // Recent output, then the modes the program had set (modePrefix),
        // after the web content process was restarted.
        replay(data, modes) {
            replaying++;
            term.write(latin1StringToBytes(String(data || '') + String(modes || '')), () => {
                replaying--;
                afterWrite();
            });
        },
        paste(text) {
            const data = TerminalBridgeHelpers.preparePaste(text, !!term.modes.bracketedPasteMode);
            if (data.length > 0)
                native.sendInput(data);
            term.scrollToBottom();
            scheduleScrollSync();
            return true;
        },
        setUserGesture() {},
        setAccessibilityEnabled(on) {
            accessibilityOn = !!on;
            const buffer = term.buffer.active;
            announcedLine = buffer.baseY + buffer.cursorY;
        },
    };

    // ── Signal ready ─────────────────────────────────────────────────────────
    setXtermAppActive(true);
    fitTerminal();
    mark('ready');
    native.load();
    // Ligatures need a font parser that is not needed to show the terminal.
    setTimeout(installLigatures, 0);
    native.syncFocus();

    function disableWebTextInput() {
        if (!term.textarea)
            return;
        term.textarea.readOnly = true;
        term.textarea.tabIndex = -1;
        term.textarea.autocapitalize = 'off';
        term.textarea.autocomplete = 'off';
        term.textarea.autocorrect = 'off';
        term.textarea.spellcheck = false;
    }

    function selectionCell(x, y) {
        const screen = terminalElement.querySelector('.xterm-screen');
        const cell = getCellSize();
        if (!screen || !cell.width || !cell.height || !Number.isFinite(x) || !Number.isFinite(y))
            return null;
        const rect = screen.getBoundingClientRect();
        return {
            col: Math.max(0, Math.min(term.cols - 1, Math.floor((x - rect.left) / cell.width))),
            row: term.buffer.active.viewportY + Math.max(0, Math.min(term.rows - 1, Math.floor((y - rect.top) / cell.height))),
        };
    }

    function installFocusBridge() {
        let touchStart = null;
        // The app's own gestures (scrolling, selection, pinch, the two-finger
        // double tap) do the work; xterm.js's touch scrolling would scroll a
        // second time, and its preventDefault at touchstart makes WebKit fail
        // every other gesture on the touch, the outer scroll view's included.
        // The synthetic click is still prevented at touchend.
        terminalElement.addEventListener('touchstart', (event) => {
            const touch = event.touches.length === 1 ? event.touches[0] : null;
            touchStart = touch ? {x: touch.clientX, y: touch.clientY, time: Date.now()} : null;
            if (!term.hasSelection())
                event.stopPropagation();
        }, {capture: true});
        terminalElement.addEventListener('touchmove', (event) => {
            if (!term.hasSelection())
                event.stopPropagation();
        }, {capture: true});
        terminalElement.addEventListener('touchend', (event) => {
            const touch = event.changedTouches[0];
            const end = touch && event.touches.length === 0 ? {x: touch.clientX, y: touch.clientY, time: Date.now()} : null;
            const tap = TerminalBridgeHelpers.isTap(touchStart, end);
            touchStart = null;
            let link = null;
            if (term.hasSelection())
                term.clearSelection();
            else if (tap && !clickAt(end.x, end.y))
                link = window.exports.linkAt(end.x, end.y);
            event.preventDefault();
            event.stopImmediatePropagation();
            // A tap on a link asks the app to confirm opening it; any other
            // tap brings up the keyboard. The end of a swipe does neither:
            // the outer scroll view's pan does not cancel the page's touch
            // events, so a scroll ends here too.
            if (link)
                native.openLink(link);
            else if (tap)
                native.focus();
        }, {capture: true});
        terminalElement.addEventListener('touchcancel', () => {
            touchStart = null;
        }, {capture: true});
        terminalElement.addEventListener('mousedown', (event) => {
            event.preventDefault();
            if (!term.hasSelection())
                native.focus();
        }, {capture: true});
        terminalElement.addEventListener('focus', () => native.syncFocus());
        terminalElement.addEventListener('blur', () => native.syncFocus());
    }

    // A tap is a left click for a program with mouse reporting on, sent in
    // the program's mouse encoding. Long-press still selects text.
    function clickAt(x, y) {
        if (term.modes.mouseTrackingMode === 'none')
            return false;
        const mouse = term._core?.coreMouseService;
        const screen = terminalElement.querySelector('.xterm-screen');
        const size = getCellSize();
        const cell = TerminalBridgeHelpers.cellAtPoint(x, y, screen?.getBoundingClientRect(),
            size.width, size.height, term.cols, term.rows);
        if (!mouse || !cell)
            return false;
        for (const action of [1, 0]) { // press, release
            mouse.triggerMouseEvent({
                col: cell.col, row: cell.row, x: cell.x, y: cell.y,
                button: 0, action, ctrl: false, alt: false, shift: false,
            });
        }
        return true;
    }

    // Unicode 15 widths with grapheme clusters, so emoji (including ZWJ
    // sequences and flags) and combining marks take the cells programs that
    // measure strings as graphemes expect. The default tables are Unicode 6.
    function installUnicodeWidths() {
        if (!UnicodeGraphemesAddon) {
            native.log('terminal unicode graphemes addon was not loaded');
            return;
        }
        try {
            term.loadAddon(new UnicodeGraphemesAddon());
            term.unicode.activeVersion = '15-graphemes';
        } catch (error) {
            native.log(`terminal unicode graphemes addon failed: ${error?.stack || error}`);
        }
    }

    // Loads a classic script from next to this page once.
    function loadScript(src) {
        if (!loadedScripts.has(src)) {
            loadedScripts.set(src, new Promise((resolve, reject) => {
                const script = document.createElement('script');
                script.src = src;
                script.onload = resolve;
                script.onerror = () => reject(new Error(`could not load ${src}`));
                document.head.appendChild(script);
            }));
        }
        return loadedScripts.get(src);
    }

    // Canvas is the default. WebGL is optional and falls back to Canvas if
    // it cannot start or loses its context.
    async function useRenderer(name) {
        const wanted = name === 'webgl' ? 'webgl' : 'canvas';
        if (wanted === rendererName)
            return;
        if (wanted === 'webgl') {
            let previousDisposed = false;
            try {
                await loadScript('xterm-vendor/addon-webgl-classic.js');
                const { WebglAddon } = window.xtermModules || {};
                const webgl = new WebglAddon();
                rendererAddon.dispose();
                previousDisposed = true;
                rendererAddon = webgl;
                rendererName = 'webgl';
                term.loadAddon(webgl);
                webgl.onContextLoss?.(() => {
                    native.log('terminal WebGL context lost, using Canvas');
                    useRenderer('canvas');
                });
            } catch (error) {
                native.log(`terminal WebGL renderer failed, using Canvas: ${error?.stack || error}`);
                if (previousDisposed) {
                    try {
                        rendererAddon.dispose();
                    } catch (disposeError) {
                    }
                    rendererAddon = new CanvasAddon();
                    rendererName = 'canvas';
                    term.loadAddon(rendererAddon);
                }
            }
        } else {
            rendererAddon.dispose();
            rendererAddon = new CanvasAddon();
            rendererName = 'canvas';
            term.loadAddon(rendererAddon);
        }
        fitTerminal();
        term.refresh(0, term.rows - 1);
    }

    // Inline images (sixel and the iTerm2 image protocol), off unless the
    // setting is on, with limits suited to a phone.
    let imageAddon = null;
    async function useInlineImages(enabled) {
        if (enabled === !!imageAddon)
            return;
        if (!enabled) {
            imageAddon.dispose();
            imageAddon = null;
            return;
        }
        try {
            await loadScript('xterm-vendor/addon-image-classic.js');
            if (imageAddon)
                return;
            imageAddon = new window.xtermModules.ImageAddon({
                pixelLimit: 4 * 1024 * 1024,   // 4 megapixels per image
                sixelSizeLimit: 8 * 1000 * 1000,
                iipSizeLimit: 8 * 1000 * 1000,
                storageLimit: 32,              // MB of decoded images kept
                enableSizeReports: true,
            });
            term.loadAddon(imageAddon);
        } catch (error) {
            imageAddon = null;
            native.log(`terminal inline images failed: ${error?.stack || error}`);
        }
    }

    async function installLigatures() {
        try {
            await loadScript('xterm-vendor/addon-ligatures-classic.js');
            term.loadAddon(new window.xtermModules.LigaturesAddon());
        } catch (error) {
            native.log(`terminal ligatures addon failed: ${error?.stack || error}`);
        }
    }

    function installNativeFocusAdapter() {
        const browserService = term._core?._coreBrowserService;
        if (!browserService)
            return;
        try {
            Object.defineProperty(browserService, 'isFocused', {
                configurable: true,
                get: () => !!xtermAppActive,
            });
        } catch (error) {
            native.log(`terminal focus adapter failed: ${error?.stack || error}`);
        }
    }

    function setXtermAppActive(active) {
        if (xtermAppActive === active) {
            if (active)
                ensureCursorVisible();
            return;
        }
        xtermAppActive = active;

        const core = term._core;
        try {
            if (core?.element)
                core.element.classList.toggle('focus', active);
            if (active) {
                core?._renderService?.handleFocus?.();
                ensureCursorVisible();
            } else {
                core?._renderService?.handleBlur?.();
            }
        } catch (error) {
            native.log(`terminal focus sync failed: ${error?.stack || error}`);
        }
    }

    function ensureCursorVisible() {
        const coreService = term._core?.coreService;
        if (coreService)
            coreService.isCursorInitialized = true;
        term.refresh(term.buffer.active.cursorY, term.buffer.active.cursorY);
    }

    function scheduleScrollSync() {
        if (pendingScrollSync)
            return;
        pendingScrollSync = true;
        requestAnimationFrame(() => {
            pendingScrollSync = false;
            syncScroll();
        });
    }

    function syncScroll() {
        const cellHeight = getCellSize().height;
        if (!cellHeight)
            return;
        const buffer = term.buffer.active;
        // Fit rounds rows down; the unused fraction still belongs to UIKit's
        // viewport. Its maximum offset must equal baseY * cellHeight exactly.
        const scrollHeight = buffer.baseY * cellHeight + terminalElement.clientHeight;
        const scrollTop = buffer.viewportY * cellHeight;

        if (scrollHeight !== lastNativeScrollHeight) {
            native.newScrollHeight(scrollHeight);
            lastNativeScrollHeight = scrollHeight;
        }
        const acknowledgesNativeScroll = nativeScrollRequest?.buffer === buffer &&
            nativeScrollRequest.line === buffer.viewportY &&
            nativeScrollRequest.cellHeight === cellHeight;
        nativeScrollRequest = null;
        if (!acknowledgesNativeScroll && scrollTop !== lastNativeScrollTop) {
            native.newScrollTop(scrollTop);
        }
        lastNativeScrollTop = scrollTop;
    }

    // Focus in/out reports (DECSET 1004). The hidden textarea never takes
    // focus, so xterm.js does not send these itself; the app being active
    // stands in for window focus.
    function reportFocus(focused) {
        if (reportedFocus === focused)
            return;
        reportedFocus = focused;
        if (term.modes.sendFocusMode)
            native.sendInput(focused ? '\x1b[I' : '\x1b[O');
    }

    function currentMarks() {
        return shellMarks.map((mark) => ({type: mark.type, line: mark.marker.isDisposed ? -1 : mark.marker.line, column: mark.column}));
    }

    function lastOutputRange() {
        const buffer = term.buffer.active;
        if (buffer.type !== 'normal')
            return null;
        return TerminalBridgeHelpers.lastOutputRange(currentMarks(), buffer.baseY + buffer.cursorY);
    }

    function linesText(start, end) {
        const lines = [];
        const buffer = term.buffer.active;
        for (let y = start; y <= end; y++) {
            const line = buffer.getLine(y);
            if (!line)
                break;
            const text = line.translateToString(true);
            if (line.isWrapped && lines.length > 0)
                lines[lines.length - 1] += text;
            else
                lines.push(text);
        }
        while (lines.length > 0 && lines[lines.length - 1] === '')
            lines.pop();
        return lines.join('\n');
    }

    function postNotification(notification) {
        if (notification && !replaying && notificationLimiter(Date.now()))
            native.notify([notification.title, notification.body]);
    }

    function scheduleAnnouncement() {
        if (!accessibilityOn || announceTimer !== null)
            return;
        announceTimer = setTimeout(() => {
            announceTimer = null;
            const buffer = term.buffer.active;
            const end = buffer.baseY + buffer.cursorY;
            const start = Math.max(announcedLine, end - 20);
            const lines = [];
            for (let y = start; y < end; y++)
                lines.push(buffer.getLine(y)?.translateToString(true) ?? '');
            announcedLine = end;
            const text = TerminalBridgeHelpers.announcement(lines);
            if (text && !replaying)
                native.announce(text);
        }, 1000);
    }

    function afterWrite() {
        scheduleAnnouncement();
        scheduleScrollSync();
        syncModes();
    }

    function syncModes() {
        const modes = term.modes;
        syncProp('applicationCursor', !!modes?.applicationCursorKeysMode);
        syncProp('bracketedPaste', !!modes?.bracketedPasteMode);
        syncProp('applicationScroll',
            TerminalBridgeHelpers.wantsApplicationScroll(modes?.mouseTrackingMode, term.buffer.active.type));
        syncProp('kittyKeyboardFlags', TerminalBridgeHelpers.kittyFlags(keyboardProtocol, term.buffer.active.type));
        syncProp('modifyOtherKeys', keyboardProtocol.modifyOtherKeys);
        syncProp('modePrefix', TerminalBridgeHelpers.modePrefix({
            alternate: term.buffer.active.type === 'alternate',
            applicationCursor: modes?.applicationCursorKeysMode,
            applicationKeypad: modes?.applicationKeypadMode,
            bracketedPaste: modes?.bracketedPasteMode,
            mouse: modes?.mouseTrackingMode,
            mouseEncoding: term._core?.coreMouseService?.activeEncoding,
            focus: modes?.sendFocusMode,
            kittyNormal: TerminalBridgeHelpers.kittyFlags(keyboardProtocol, 'normal'),
            kittyAlternate: TerminalBridgeHelpers.kittyFlags(keyboardProtocol, 'alternate'),
            modifyOtherKeys: keyboardProtocol.modifyOtherKeys,
            cursorHidden: term._core?.coreService?.isCursorHidden,
        }));
    }

    function syncProp(name, value) {
        if (oldProps[name] !== value)
            native.propUpdate(name, value);
        oldProps[name] = value;
    }

    // Sizes in CSS pixels (points) as the page sees them.
    function layoutReport() {
        const buffer = term.buffer.active;
        const cell = getCellSize();
        const viewport = window.visualViewport;
        const round = (value) => Math.round((Number(value) || 0) * 100) / 100;
        return {
            'inner size': [window.innerWidth, window.innerHeight],
            'visual viewport': viewport ? [viewport.width, viewport.height, viewport.offsetTop].map(round) : null,
            'terminal element': [terminalElement.clientWidth, terminalElement.clientHeight],
            'columns and rows': [term.cols, term.rows],
            'cell': [cell.width, cell.height].map(round),
            'screen': buffer.type,
            'lines, first in scrollback, first shown': [buffer.length, buffer.baseY, buffer.viewportY],
            'scroll height and top sent': [lastNativeScrollHeight ?? null, lastNativeScrollTop ?? null].map((v) => v === null ? null : round(v)),
            'page scrolled by': round(document.scrollingElement?.scrollTop),
            'renderer': styleState.renderer,
        };
    }

    function getCellSize() {
        const dims = term._core?._renderService?.dimensions;
        return {
            width: dims?.css?.cell?.width || 0,
            height: dims?.css?.cell?.height || 0,
        };
    }

    function normalizeStyleUpdate(nextStyle) {
        const style = {...(nextStyle || {})};
        if (!Array.isArray(style.colorPaletteOverrides))
            style.colorPaletteOverrides = undefined;
        return style;
    }

    function applyDocumentStyle(style) {
        if (style.backgroundColor)
            document.documentElement.style.setProperty('--terminal-background', style.backgroundColor);
        if (style.foregroundColor)
            document.documentElement.style.setProperty('--terminal-foreground', style.foregroundColor);
    }

    async function loadConfiguredFont(style) {
        if (!document.fonts?.load)
            return;
        const family = firstFontFamily(style.fontFamily);
        if (!family)
            return;
        await importedFontFaces.get(family);
        try {
            await Promise.all([
                document.fonts.load(`${style.fontSize}px ${quoteCssFontFamily(family)}`),
                document.fonts.load(`700 ${style.fontSize}px ${quoteCssFontFamily(family)}`),
            ]);
            await document.fonts.ready;
        } catch (error) {
            native.log(`terminal font load failed: ${error}`);
        }
    }

    function firstFontFamily(familyList) {
        const trimmed = String(familyList || '').trim();
        if (!trimmed)
            return '';
        const match = trimmed.match(/^(['"])(.*?)\1/);
        if (match)
            return match[2];
        return trimmed.split(',')[0].trim();
    }

    function quoteCssFontFamily(family) {
        const trimmed = String(family || '').trim();
        if (!trimmed || trimmed.startsWith('"') || trimmed.startsWith("'"))
            return trimmed;
        if (/^[a-zA-Z_-][a-zA-Z0-9_-]*$/.test(trimmed))
            return trimmed;
        return `"${trimmed.replace(/\\/g, '\\\\').replace(/"/g, '\\"')}"`;
    }

    function cursorStyleForXterm(cursorShape) {
        switch (cursorShape) {
            case 'BEAM':
            case 'bar':
                return 'bar';
            case 'UNDERLINE':
            case 'underline':
                return 'underline';
            case 'BLOCK':
            case 'block':
            default:
                return 'block';
        }
    }

    // The cursor is a block of the accent (the foreground ink by default)
    // with the character in the background colour. The selection is the
    // accent's translucent fill ("#rrggbbaa") with text in its own colour;
    // without one, selected text is inverted as before.
    function themeForXterm(style) {
        const theme = {
            foreground: style.foregroundColor,
            background: style.backgroundColor,
            cursor: style.cursorColor || style.foregroundColor,
            cursorAccent: style.backgroundColor,
        };
        if (style.selectionColor) {
            theme.selectionBackground = style.selectionColor;
            theme.selectionInactiveBackground = style.selectionColor;
        } else {
            theme.selectionBackground = style.foregroundColor;
            theme.selectionForeground = style.backgroundColor;
        }
        if (Array.isArray(style.colorPaletteOverrides)) {
            for (let i = 0; i < Math.min(ansiColorNames.length, style.colorPaletteOverrides.length); i++)
                theme[ansiColorNames[i]] = style.colorPaletteOverrides[i];
        }
        return theme;
    }

})();
