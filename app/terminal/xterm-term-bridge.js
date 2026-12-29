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

    // Which process group set each part of the keyboard protocols, beside the
    // state itself: owners.normal and owners.alternate match its stacks.
    function createKeyboardOwners() {
        return {normal: [0], alternate: [0], modifyOtherKeys: 0};
    }

    // After kittyKeyboardCsi handled CSI prefix ... u sent by group.
    function noteKittyOwner(state, owners, prefix, screen, group) {
        const name = screen === 'alternate' ? 'alternate' : 'normal';
        const stack = state.kitty[name], own = owners[name];
        if (prefix === '>') {
            own.push(group);
            while (own.length > stack.length)
                own.shift();
        } else if (prefix === '<') {
            own.length = stack.length;
            if (stack.length === 1 && stack[0] === 0)
                own[0] = group;
        } else if (prefix === '=') {
            own[stack.length - 1] = group;
        }
    }

    // Undoes what groups other than those in keep set.
    function dropForeignKeyboardState(state, owners, keep) {
        for (const name of ['normal', 'alternate']) {
            const stack = state.kitty[name], own = owners[name];
            const kept = stack.map((_, i) => i).filter((i) => i === 0 || keep.includes(own[i]));
            state.kitty[name] = kept.map((i) => keep.includes(own[i]) ? stack[i] : 0);
            owners[name] = kept.map((i) => own[i]);
        }
        if (!keep.includes(owners.modifyOtherKeys))
            state.modifyOtherKeys = 0;
    }

    // The process groups that run in the foreground, each started from the
    // one before it, when group writes next. returned: it was there before,
    // or is the session's own shell, so the groups after it are gone (or
    // stopped). A new one runs on top of the others.
    function writerGroups(groups, group, session) {
        const at = group === session ? 0 : groups.indexOf(group);
        if (at < 0)
            return {groups: [...groups, group].slice(-64), returned: false};
        return {groups: [...groups.slice(0, at), group], returned: true};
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

    // The word around a cell for selecting: {start, end} as inclusive cell
    // indexes. charAt(index) is the text in a cell ('' for the second half of
    // a wide character), or null where the line starts or ends. A blank or
    // separator is selected alone.
    function wordAround(index, charAt, limit = 4096) {
        const inWord = (i) => {
            const text = charAt(i);
            return text !== null && !/^[\s()[\]{}<>'"`,;|│]/.test(text);
        };
        let start = index, end = index;
        if (!inWord(index))
            return {start, end};
        while (index - start < limit && inWord(start - 1))
            start--;
        while (end - index < limit && inWord(end + 1))
            end++;
        // Cells that only fill a row whose last word moved on (Wrap at
        // Words) look like second halves too; a word starts after them.
        while (start < index && charAt(start) === '')
            start++;
        return {start, end};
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

    // Wrap at words: a long line of plain output moves its last word to the
    // next row instead of splitting it. Only output written while the
    // program reads whole lines with echo (the shell's commands, told by the
    // app with OSC 6974) is wrapped so, on the normal screen, with
    // wraparound on, insert mode off, and until the program moves the
    // cursor on that line. Line editors, editors, pagers and the alternate
    // screen therefore see the rows exactly as without it, and a program
    // that moves the cursor up or to a row first gets the lines it can reach
    // laid out by characters, as it counts them. The grid, stty size and
    // cursor reports are unchanged; only where a row ends differs.
    //
    // This hooks into xterm.js internals (6.0): the input handler's print,
    // carriage return, line feed and backspace, BufferLine cells and
    // translateToString.
    // A cell that only fills the rest of a row whose last word moved on is a
    // pad: no content, width 0 (link detection, which counts cells of width
    // 1 or 2, skips it as it skips the second half of a wide character), and
    // bit 31 of its background word set, a bit xterm.js does not use. The
    // same bit on a content cell marks the first cell of a line printed as
    // plain output, so that a resize lays the line out by words again.
    function installWordWrap(term, options = {}) {
        const core = term._core;
        const handler = core._inputHandler;
        const bufferService = core._bufferService;
        const coreService = core.coreService || core._coreService;
        const MARK = 0x80000000 | 0;
        const CONTENT = 0x3fffff; // code point and the combined flag
        const WIDTH_SHIFT = 22;
        const COMBINED = 0x200000; // in the content word
        const EXTENDED = 0x10000000; // in the background word
        const state = {enabled: options.enabled ?? true, plain: false, addressed: false, busy: false};

        const normal = () => core.buffers.normal;
        const isNormal = () => core.buffers.active === core.buffers.normal;
        const cols = () => bufferService.cols;

        function active() {
            return state.enabled && state.plain && !state.addressed && isNormal() &&
                coreService.decPrivateModes.wraparound && !coreService.modes.insertMode;
        }

        // Cell words of a BufferLine.
        const cellContent = (line, x) => line._data[x * 3];
        const cellBg = (line, x) => line._data[x * 3 + 2];
        const isPad = (line, x) => (cellBg(line, x) & MARK) !== 0 && (cellContent(line, x) & CONTENT) === 0;
        const isMarked = (line, x) => (cellBg(line, x) & MARK) !== 0;

        // Copying, search and links: a row's trailing pads are not text.
        const lineProto = Object.getPrototypeOf(normal().lines.get(0));
        const translateToString = lineProto.translateToString;
        lineProto.translateToString = function (trimRight, startCol = 0, endCol = this.length, outColumns) {
            let end = this.length;
            while (end > 0 && isPad(this, end - 1))
                end--;
            if (end === this.length)
                return translateToString.call(this, trimRight, startCol, endCol, outColumns);
            // The spaces before the pads are text: the row is wrapped.
            return translateToString.call(this, false, startCol, Math.min(endCol, end), outColumns);
        };

        // ── Layout ───────────────────────────────────────────────────────────────
        // A unit is one cell, or a wide character and its placeholder. Units
        // are kept in flat arrays: their widths, whether each is a space, and
        // where its cells start in the cell words (with the whole cell where
        // it has combining characters or extended attributes).
        // stop: on the last row, read at least this far (the cursor); exact:
        // read only that far. atStop: the units before stop.
        function readUnits(buffer, first, last, stop, exact = false) {
            const lastLine = buffer.lines.get(last);
            const size = (last - first) * cols() + Math.max(lastLine.length, stop ?? 0) + 1;
            const units = {
                count: 0, atStop: -1, cells: 0,
                width: new Uint8Array(size), space: new Uint8Array(size), punct: new Uint8Array(size),
                start: new Uint32Array(size + 1),
                words: new Uint32Array(size * 3), whole: [],
            };
            const Cell = buffer.getNullCell().constructor;
            const {width: widths, space, punct, start, words, whole} = units;
            let cells = 0;
            const read = (line, data, x) => {
                words[cells * 3] = data[x * 3];
                words[cells * 3 + 1] = data[x * 3 + 1];
                words[cells * 3 + 2] = data[x * 3 + 2];
                if ((data[x * 3] & COMBINED) || (data[x * 3 + 2] & EXTENDED))
                    whole[cells] = line.loadCell(x, new Cell());
                cells++;
            };
            let count = 0;
            for (let y = first; y <= last; y++) {
                const line = buffer.lines.get(y);
                const data = line._data;
                let end = line.length;
                if (y === last)
                    end = exact ? Math.min(stop, line.length) : Math.max(line.getTrimmedLength(), stop ?? 0);
                for (let x = 0; x < end; x++) {
                    if (y === last && x === stop)
                        units.atStop = count;
                    const content = data[x * 3];
                    if ((data[x * 3 + 2] & MARK) && !(content & CONTENT))
                        continue; // a pad
                    const width = content >>> WIDTH_SHIFT;
                    if (width === 0)
                        continue;
                    start[count] = cells;
                    read(line, data, x);
                    if (width === 2 && x + 1 < line.length)
                        read(line, data, x + 1);
                    const cp = content & CONTENT;
                    widths[count] = width;
                    space[count] = cp === 0 || cp === 32 ? 1 : 0;
                    punct[count] = (cp >= 33 && cp <= 47) || (cp >= 58 && cp <= 64) ||
                        (cp >= 91 && cp <= 96) || (cp >= 123 && cp <= 126) ? 1 : 0;
                    count++;
                }
                // A wide character that did not fit left one empty cell before
                // the wrap; it is not text.
                if (y < last && count && !isPad(line, line.length - 1)) {
                    const next = buffer.lines.get(y + 1);
                    if (next.getWidth(0) === 2 && widths[count - 1] === 1 && (cellContent(line, line.length - 1) & CONTENT) === 0) {
                        count--;
                        cells = start[count];
                        whole.length = Math.min(whole.length, cells);
                    }
                }
            }
            units.count = count;
            units.cells = cells;
            if (units.atStop < 0)
                units.atStop = count;
            start[count] = cells;
            return units;
        }

        // Rows of units, as [first unit, end) pairs.
        function layoutUnits(units, width, byWords) {
            const rows = [];
            const {width: widths, space, punct} = units;
            let rowStart = 0;
            let used = 0;
            // A word of one or two punctuation marks (". ~/.profile",
            // "a | b", "x && y") stays with the word after it rather than
            // ending a row on its own.
            const glued = (k) => {
                let j = k - 1;
                while (j >= rowStart && space[j])
                    j--;
                let marks = 0;
                for (; j >= rowStart && !space[j]; j--)
                    if (!punct[j] || ++marks > 2)
                        return false;
                return marks > 0;
            };
            for (let i = 0; i < units.count; i++) {
                if (used + widths[i] > width && i > rowStart) {
                    let at = -1;
                    let fallback = -1;
                    const last = i - 1;
                    if (byWords && !space[i] && (space[last] || widths[i] === 2 || widths[last] === 2)) {
                        if (space[last] && glued(i))
                            fallback = i;
                        else
                            at = i;
                    }
                    if (at < 0 && byWords && (fallback >= 0 || !space[last])) {
                        // Inside a word, or a space that would begin the next
                        // row: the row's last word moves on.
                        for (let k = last; k > rowStart; k--) {
                            if (space[k] || !(space[k - 1] || widths[k - 1] === 2 || widths[k] === 2))
                                continue;
                            if (space[k - 1] && glued(k)) {
                                if (fallback < 0)
                                    fallback = k;
                                continue;
                            }
                            at = k;
                            break;
                        }
                    }
                    if (at < 0)
                        at = fallback >= 0 ? fallback : i;
                    rows.push([rowStart, at]);
                    used = 0;
                    for (let k = at; k < i; k++)
                        used += widths[k];
                    rowStart = at;
                }
                used += widths[i];
            }
            rows.push([rowStart, units.count]);
            return rows;
        }

        // Lays out the rows first..last (one wrapped line, or its tail) again.
        // cursorUnit: the cursor's place in the units when it is in these rows.
        // units: those of the rows, when already read.
        function relayout(buffer, first, last, cursorUnit, byWords = true, units = null) {
            const width = cols();
            const cursorOnLast = cursorUnit !== undefined && buffer.ybase + buffer.y === last;
            units = units || readUnits(buffer, first, last, cursorOnLast ? buffer.x : undefined);
            const rows = layoutUnits(units, width, byWords);
            const erase = handler._eraseAttrData();
            const firstWrapped = buffer.lines.get(first).isWrapped;
            const have = last - first + 1;
            const need = rows.length;
            let inserted = 0;
            let trimmed = 0;
            if (need > have) {
                const extra = [];
                for (let i = 0; i < need - have; i++)
                    extra.push(buffer.getBlankLine(erase, true));
                // A full scrollback drops its oldest rows, which renumbers the rest.
                trimmed = Math.max(0, buffer.lines.length + extra.length - buffer.lines.maxLength);
                buffer.lines.splice(last + 1, 0, ...extra);
                first -= trimmed;
                inserted = need - have;
            } else if (need < have) {
                buffer.lines.splice(first + need, have - need);
                inserted = need - have;
            }
            const padBg = erase.bg | MARK;
            for (let r = 0; r < need; r++) {
                // Rows the scrollback dropped (first < 0) are gone.
                if (first + r < 0)
                    continue;
                const line = buffer.lines.get(first + r);
                const data = line._data;
                line.isWrapped = r === 0 ? firstWrapped : true;
                let x = 0;
                for (let c = units.start[rows[r][0]]; c < units.start[rows[r][1]]; c++, x++) {
                    if (units.whole[c]) {
                        line.setCell(x, units.whole[c]);
                    } else {
                        data[x * 3] = units.words[c * 3];
                        data[x * 3 + 1] = units.words[c * 3 + 1];
                        data[x * 3 + 2] = units.words[c * 3 + 2];
                    }
                }
                // Pads after a row whose next word moved on; blank cells at
                // the end of the line.
                const last = r === need - 1;
                for (; x < line.length; x++) {
                    data[x * 3] = last ? 1 << WIDTH_SHIFT : 0;
                    data[x * 3 + 1] = erase.fg;
                    data[x * 3 + 2] = last ? erase.bg : padBg;
                }
            }
            let cursor = null;
            if (cursorUnit !== undefined) {
                for (let r = 0; r < need; r++) {
                    const [from, to] = rows[r];
                    if (cursorUnit < to || r === need - 1) {
                        let x = 0;
                        for (let k = from; k < Math.min(cursorUnit, to); k++)
                            x += units.width[k];
                        cursor = {y: first + r, x};
                        break;
                    }
                }
            }
            return {inserted, trimmed, first, cursor, rows};
        }

        // Moves the screen after rows were added or removed at row `at`.
        function settle(buffer, inserted, at, cursorAbs) {
            const rows = bufferService.rows;
            const wasAtBottom = buffer.ydisp === buffer.ybase;
            if (inserted > 0) {
                // Blank rows at the end of the screen below the cursor take the
                // new rows first.
                let spare = 0;
                for (let y = buffer.lines.length - 1; y > cursorAbs && spare < inserted; y--) {
                    const line = buffer.lines.get(y);
                    if (line.isWrapped || line.getTrimmedLength() > 0 || y < buffer.ybase + rows)
                        break;
                    spare++;
                }
                if (spare)
                    buffer.lines.splice(buffer.lines.length - spare, spare);
            }
            while (buffer.lines.length < rows)
                buffer.lines.push(buffer.getBlankLine(handler._eraseAttrData()));
            let ybase = Math.max(0, buffer.lines.length - rows);
            if (cursorAbs - ybase >= rows)
                ybase = cursorAbs - rows + 1;
            if (cursorAbs < ybase)
                ybase = Math.max(0, cursorAbs);
            if (at < buffer.ydisp && !wasAtBottom)
                buffer.ydisp = Math.max(0, Math.min(ybase, buffer.ydisp + inserted));
            buffer.ybase = ybase;
            if (wasAtBottom)
                buffer.ydisp = ybase;
            buffer.y = Math.max(0, Math.min(rows - 1, cursorAbs - ybase));
        }

        // ── Printing ─────────────────────────────────────────────────────────────
        // Rows dropped from the top of the full scrollback, counted.
        let trims = 0;
        let watchedLines = null;
        function watchTrims(lines) {
            if (lines === watchedLines)
                return;
            watchedLines = lines;
            lines.onTrim((amount) => {
                if (lines === watchedLines)
                    trims += amount;
            });
        }

        const print = handler.print;
        handler.print = function (data, start, end) {
            settleReturn();
            if (!active() || state.busy)
                return print.call(this, data, start, end);
            const buffer = this._activeBuffer;
            watchTrims(buffer.lines);
            const startAbs = buffer.ybase + buffer.y;
            const trimsBefore = trims;
            print.call(this, data, start, end);
            const cursorAbs = buffer.ybase + buffer.y;
            const cursorLine = buffer.lines.get(cursorAbs);
            // The row where this text began; rows the full scrollback dropped
            // renumber the rest, and with very long output that row is gone too,
            // so the line's rows still kept are laid out.
            let first = startAbs - (trims - trimsBefore);
            if (first < 0) {
                first = cursorAbs;
                while (first > 0 && buffer.lines.get(first).isWrapped)
                    first--;
            }
            // Mark the first cell of the line as plain output.
            let lineStart = first;
            while (lineStart > 0 && buffer.lines.get(lineStart).isWrapped)
                lineStart--;
            const head = buffer.lines.get(lineStart);
            if (head.getWidth(0) > 0 && (cellContent(head, 0) & CONTENT) !== 0)
                head._data[2] |= MARK;
            if (first === cursorAbs || !cursorLine.isWrapped)
                return;
            state.busy = true;
            try {
                // The cursor's place: units before it on the rows first..cursor.
                const units = readUnits(buffer, first, cursorAbs, buffer.x);
                const result = relayout(buffer, first, cursorAbs, units.atStop, true, units);
                if (result.cursor) {
                    if (result.trimmed)
                        buffer.ydisp = Math.max(0, buffer.ydisp - result.trimmed);
                    settle(buffer, result.inserted, result.first, result.cursor.y);
                    buffer.x = result.cursor.x;
                }
                term.refresh(0, bufferService.rows - 1);
            } catch (error) {
                fault(error);
            } finally {
                state.busy = false;
            }
        };

        // A line whose cursor was moved by the program is laid out as it says.
        // A program that moves the cursor up or to a row counts rows as xterm.js
        // lays them out, by characters: the lines it can reach are laid out so
        // first.
        const addressed = () => {
            state.addressed = true;
            return false;
        };
        const screenRow = () => normal().y;
        const firstParam = (params) => (Array.isArray(params[0]) ? params[0][0] : params[0]) || 1;
        const reach = {
            A: (params) => [screenRow() - firstParam(params), screenRow()],
            F: (params) => [screenRow() - firstParam(params), screenRow()],
            H: (params) => [firstParam(params) - 1, screenRow()],
            f: (params) => [firstParam(params) - 1, screenRow()],
            d: (params) => [firstParam(params) - 1, screenRow()],
            u: () => [0, bufferService.rows - 1],
        };
        for (const final of 'ABCDEFGHfdea`suLMSTr@PXn')
            term.parser.registerCsiHandler({final}, (params) => {
                settleReturn();
                if (reach[final])
                    unwrap(...reach[final](params));
                return addressed();
            });
        for (const final of '78MDE')
            term.parser.registerEscHandler({final}, () => {
                settleReturn();
                if (final === '8')
                    unwrap(0, bufferService.rows - 1);
                else if (final === 'M')
                    unwrap(screenRow() - 1, screenRow());
                return addressed();
            });

        function hasPads(buffer, first, last) {
            for (let y = first; y <= last; y++) {
                const line = buffer.lines.get(y);
                if (line.isWrapped || y < last)
                    if (isPad(line, line.length - 1))
                        return true;
            }
            return false;
        }

        // Lays out by characters the lines on the screen rows from..to that are
        // wrapped at words, keeping the cursor on its screen row.
        function unwrap(from, to) {
            if (!isNormal() || state.busy)
                return;
            const buffer = normal();
            const rows = bufferService.rows;
            const top = Math.max(0, Math.min(from, to));
            const bottom = Math.min(rows - 1, Math.max(from, to));
            let first = buffer.ybase + top;
            let last = buffer.ybase + bottom;
            while (first > 0 && buffer.lines.get(first).isWrapped)
                first--;
            while (last + 1 < buffer.lines.length && buffer.lines.get(last + 1).isWrapped)
                last++;
            if (!hasPads(buffer, first, last))
                return;
            const cursorRow = buffer.y;
            const wasAtBottom = buffer.ydisp === buffer.ybase;
            let cursorAbs = buffer.ybase + buffer.y;
            state.busy = true;
            try {
                let y = first;
                while (y <= last) {
                    let end = y;
                    while (end + 1 < buffer.lines.length && buffer.lines.get(end + 1).isWrapped)
                        end++;
                    if (hasPads(buffer, y, end)) {
                        const holdsCursor = cursorAbs >= y && cursorAbs <= end;
                        const unit = holdsCursor ? readUnits(buffer, y, cursorAbs, buffer.x, true).count : undefined;
                        const result = relayout(buffer, y, end, unit, false);
                        if (holdsCursor && result.cursor) {
                            cursorAbs = result.cursor.y;
                            buffer.x = result.cursor.x;
                        } else if (y < cursorAbs) {
                            cursorAbs += result.inserted;
                        }
                        end += result.inserted;
                        last += result.inserted;
                    }
                    y = end + 1;
                }
                // Rows taken out leave the cursor on its screen row, with the
                // scrollback moving down or blank rows added at the end.
                const ybase = Math.max(0, cursorAbs - cursorRow);
                while (buffer.lines.length < ybase + rows)
                    buffer.lines.push(buffer.getBlankLine(handler._eraseAttrData()));
                buffer.ybase = ybase;
                buffer.y = cursorAbs - ybase;
                buffer.ydisp = wasAtBottom ? ybase : Math.min(buffer.ydisp, ybase);
                term.refresh(0, rows - 1);
            } catch (error) {
                fault(error);
            } finally {
                state.busy = false;
            }
        }
        // A full reset starts afresh.
        term.parser.registerEscHandler({final: 'c'}, () => {
            state.addressed = false;
            pendingReturn = null;
            return false;
        });

        // A carriage return on a line wrapped at words goes, for the program,
        // to the start of the row it would be on wrapped by characters. With
        // a line feed next, as at the end of most lines, that changes
        // nothing; with anything else next (a progress line redrawn), the
        // line is first laid out by characters and the cursor put there, and
        // text written over it is the program's own layout.
        let pendingReturn = null;
        const carriageReturn = handler.carriageReturn;
        handler.carriageReturn = function (...args) {
            pendingReturn = null;
            if (this._activeBuffer.x > 0)
                state.addressed = true;
            if (!state.busy && isNormal()) {
                const buffer = normal();
                const cursorAbs = buffer.ybase + buffer.y;
                const [first, last] = lineRows(buffer, cursorAbs);
                if (hasPads(buffer, first, last))
                    pendingReturn = {line: buffer.lines.get(first), row: cursorAbs - first, x: buffer.x};
            }
            return carriageReturn.apply(this, args);
        };
        function settleReturn() {
            const pending = pendingReturn;
            pendingReturn = null;
            if (!pending || !isNormal() || state.busy)
                return;
            const buffer = normal();
            const [first, last] = lineRows(buffer, buffer.ybase + buffer.y);
            if (buffer.lines.get(first) !== pending.line || first + pending.row > last)
                return;
            state.busy = true;
            try {
                // The units before the cursor where the return was.
                const before = readUnits(buffer, first, first + pending.row, pending.x, true).count;
                const result = relayout(buffer, first, last, undefined, false);
                // The row of the last unit before the cursor.
                let row = 0;
                while (row < result.rows.length - 1 && result.rows[row][1] < before)
                    row++;
                settle(buffer, result.inserted, result.first, result.first + row);
                buffer.x = 0;
                term.refresh(0, bufferService.rows - 1);
            } catch (error) {
                fault(error);
            } finally {
                state.busy = false;
            }
        }
        function lineRows(buffer, y) {
            let first = y;
            while (first > 0 && buffer.lines.get(first).isWrapped)
                first--;
            let last = y;
            while (last + 1 < buffer.lines.length && buffer.lines.get(last + 1).isWrapped)
                last++;
            return [first, last];
        }

        const lineFeed = handler.lineFeed;
        handler.lineFeed = function (...args) {
            pendingReturn = null;
            const result = lineFeed.apply(this, args);
            state.addressed = false;
            return result;
        };
        const backspace = handler.backspace;
        handler.backspace = function (...args) {
            settleReturn();
            state.addressed = true;
            return backspace.apply(this, args);
        };

        // ── Resizing ─────────────────────────────────────────────────────────────
        // xterm.js reflows by characters (pads included); lines printed as
        // plain output are laid out by words again.
        let columns = term.cols;
        term.onResize(() => {
            // Another height, as when the keyboard opens, moves no words.
            if (term.cols === columns)
                return;
            columns = term.cols;
            if (state.enabled)
                relayoutAll(true);
        });

        // byWords false puts lines back as xterm.js lays them out (the setting
        // turned off); their marks stay for turning it on again.
        function relayoutAll(byWords) {
            const buffer = normal();
            let cursorAbs = buffer.ybase + buffer.y;
            let cursorLineStart = cursorAbs;
            while (cursorLineStart > 0 && buffer.lines.get(cursorLineStart).isWrapped)
                cursorLineStart--;
            let moved = 0;
            state.busy = true;
            try {
                let y = 0;
                while (y < buffer.lines.length) {
                    let end = y;
                    while (end + 1 < buffer.lines.length && buffer.lines.get(end + 1).isWrapped)
                        end++;
                    if (y !== cursorLineStart && groupMarked(buffer, y, end)) {
                        const result = relayout(buffer, y, end, undefined, byWords);
                        if (result.trimmed) {
                            buffer.ydisp = Math.max(0, buffer.ydisp - result.trimmed);
                            cursorAbs -= result.trimmed;
                            cursorLineStart -= result.trimmed;
                        }
                        if (result.first < cursorLineStart) {
                            cursorAbs += result.inserted;
                            cursorLineStart += result.inserted;
                            moved += result.inserted;
                        }
                        end = result.first + (end - y) + result.inserted;
                    }
                    y = end + 1;
                }
                if (moved)
                    settle(buffer, moved, 0, cursorAbs);
                term.refresh(0, bufferService.rows - 1);
            } catch (error) {
                fault(error);
            } finally {
                state.busy = false;
            }
        }

        function groupMarked(buffer, first, last) {
            for (let y = first; y <= last; y++) {
                const line = buffer.lines.get(y);
                for (let x = 0; x < line.length; x++)
                    if (isMarked(line, x))
                        return true;
            }
            return false;
        }

        // A fault in the layout must not stop the terminal's output: word wrap
        // goes off for this terminal and rows wrap where they end from then on.
        function fault(error) {
            state.enabled = false;
            state.failed = true;
            options.onFault?.(error);
        }

        return {
            setEnabled(on) {
                on = !!on && !state.failed;
                if (on === state.enabled)
                    return;
                state.enabled = on;
                relayoutAll(on);
            },
            setPlain(on) {
                state.plain = !!on;
            },
            // Lines on the normal screen and in its scrollback that are
            // wrapped at words, for termios doctor terminal.
            wrappedLines() {
                const buffer = normal();
                let count = 0;
                for (let y = 0; y < buffer.lines.length; y++) {
                    const line = buffer.lines.get(y);
                    if (!line.isWrapped && y + 1 < buffer.lines.length && buffer.lines.get(y + 1).isWrapped) {
                        let end = y + 1;
                        while (end + 1 < buffer.lines.length && buffer.lines.get(end + 1).isWrapped)
                            end++;
                        if (hasPads(buffer, y, end))
                            count++;
                        y = end;
                    }
                }
                return count;
            },
            get state() {
                return {...state};
            },
            relayoutAll,
        };
    }

    return {
        announcement, modePrefix, createFlowControl, cleanText, parseOsc7, parseProgress, parseNotification, createRateLimiter, adjacentPrompt, lastOutputRange,
        isTap, cellAtPoint, wordAround,
        preparePaste, wantsApplicationScroll, scrollLines, parseOsc52, linkContaining,
        createKeyboardOwners, noteKittyOwner, dropForeignKeyboardState, writerGroups,
        createKeyboardProtocol, kittyKeyboardCsi, kittyFlags, modifyOtherKeysCsi,
        installWordWrap,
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
    // The scroll position to keep through a resize, while a finger drags the
    // keyboard away (holdTop); null otherwise.
    let heldTop = null;
    let heldTopTimer = null;
    // It was at the end, and stays there whatever is printed meanwhile.
    let heldAtEnd = false;
    let lastNativeScrollHeight;
    let lastNativeScrollTop;
    let nativeScrollRequest = null;
    let oldProps = {};
    let xtermAppActive = null;
    // The cells a finger's selection always keeps ({start, end}, inclusive
    // indexes counted from the top of the scrollback): the word it began on,
    // or the end opposite the handle being dragged.
    let selectionAnchor = null;
    // What was selected, as it read then: a program may draw something else
    // there before the user copies.
    let selectedText = '';
    let heldMarker = null;
    // Selected by touch: the app draws handles at both ends.
    let touchSelection = false;
    let reportedSelectionEnds = 'null';
    // The settings preview shows a selection and a solid cursor.
    let previewSelection = null;
    let replaying = 0;
    let reportedFocus = null;
    const applicationScrollState = {remainder: 0};
    let keyboardProtocol = TerminalBridgeHelpers.createKeyboardProtocol();
    // Modes that change what is sent for a paste, a tap, or a key belong to
    // the program that set them. The app says in the output (OSC 6975, with a
    // token no program knows) when another process group in the foreground
    // starts to write. Once one writes again that ran before, what the groups
    // started since then set is off, so a program that ended without tidying
    // up leaves nothing behind for the shell. In the output's own order, so that a shell which sets a mode at
    // its prompt keeps it.
    const OWNED_MODES = [9, 1000, 1002, 1003, 1004, 1005, 1006, 1015, 1016, 2004];
    let writerToken = null;
    let writerGroup = 0;
    let foregroundGroups = [];
    let keyboardOwners = TerminalBridgeHelpers.createKeyboardOwners();
    const modeOwners = new Map();
    // While VoiceOver runs: new output lines are announced at most once a
    // second, from the line after the last one announced. Markers keep that
    // place, one for each screen: a full scrollback drops its oldest rows, so
    // a line number would stop moving there.
    let accessibilityOn = false;
    const announced = {normal: null, alternate: null};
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
    const wordWrap = TerminalBridgeHelpers.installWordWrap(term, {
        enabled: styleState.wrapAtWords !== false,
        onFault: (error) => native.log(`terminal word wrap failed, switched off: ${error?.stack || error}`),
    });
    // Whether the program reads whole lines with echo, from the app.
    term.parser.registerOscHandler(6974, (data) => {
        wordWrap.setPlain(data === '1');
        return true;
    });

    term.parser.registerOscHandler(6975, (data) => {
        const [token, group, session] = String(data).split(';');
        if (writerToken !== null && token === writerToken && /^\d{1,10}$/.test(group || ''))
            writerChanged(Number(group), Number(session));
        return true;
    });
    term.parser.registerCsiHandler({prefix: '?', final: 'h'}, (params) => {
        for (const mode of params.flat()) {
            if (OWNED_MODES.includes(mode))
                modeOwners.set(mode, writerGroup);
        }
        return false;
    });

    function writerChanged(group, session) {
        if (foregroundGroups.length === 0 && group !== session) {
            // The first word after the page was loaded again: the modes that
            // were restored are those of the program that runs now.
            const adopt = (owner) => owner || group;
            for (const mode of OWNED_MODES)
                modeOwners.set(mode, adopt(modeOwners.get(mode)));
            keyboardOwners = {
                normal: keyboardOwners.normal.map(adopt),
                alternate: keyboardOwners.alternate.map(adopt),
                modifyOtherKeys: adopt(keyboardOwners.modifyOtherKeys),
            };
        }
        const next = TerminalBridgeHelpers.writerGroups(foregroundGroups, group, session);
        writerGroup = group;
        foregroundGroups = next.groups;
        if (!next.returned)
            return;
        const foreign = (...modes) => !modes.some((mode) => foregroundGroups.includes(modeOwners.get(mode)));
        const core = term._core;
        const modes = core?.coreService?.decPrivateModes;
        if (modes?.bracketedPasteMode && foreign(2004))
            modes.bracketedPasteMode = false;
        if (modes?.sendFocus && foreign(1004))
            modes.sendFocus = false;
        const mouse = core?.coreMouseService;
        if (mouse && mouse.activeProtocol !== 'NONE' && foreign(9, 1000, 1002, 1003))
            mouse.activeProtocol = 'NONE';
        if (mouse && mouse.activeEncoding !== 'DEFAULT' && foreign(1005, 1006, 1015, 1016))
            mouse.activeEncoding = 'DEFAULT';
        TerminalBridgeHelpers.dropForeignKeyboardState(keyboardProtocol, keyboardOwners, foregroundGroups);
        syncModes();
    }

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
    // The other screen's cells are not the ones a finger holds.
    term.buffer.onBufferChange(forgetTouchSelection);
    // The app needs only whether something is selected and a short sample;
    // copying reads the whole selection when asked.
    term.onSelectionChange(() => {
        if (!term.hasSelection())
            forgetTouchSelection();
        native.selectionChanged(term.getSelection().slice(0, 4096));
        reportSelectionEnds();
    });
    // Scrolling, resizing and new output all move the selection on screen.
    term.onRender(reportSelectionEnds);
    for (const prefix of ['>', '<', '=', '?']) {
        term.parser.registerCsiHandler({prefix, final: 'u'}, (params) => {
            const reply = TerminalBridgeHelpers.kittyKeyboardCsi(keyboardProtocol, prefix, params, term.buffer.active.type);
            TerminalBridgeHelpers.noteKittyOwner(keyboardProtocol, keyboardOwners, prefix, term.buffer.active.type, writerGroup);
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
            if (prefix === '>')
                keyboardOwners.modifyOtherKeys = writerGroup;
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
        keyboardOwners = TerminalBridgeHelpers.createKeyboardOwners();
        // The lines are gone; xterm.js does not say so to their markers.
        for (const mark of shellMarks)
            mark.marker.dispose();
        shellMarks = [];
        syncModes();
        return false;
    });
    // Window title (OSC 0 and 2), for the session's tab.
    term.onTitleChange((title) => syncPropLater('title', TerminalBridgeHelpers.cleanText(title, 100)));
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
            syncPropLater('workingDirectory', path);
        return true;
    });
    // Shell integration marks (OSC 133): prompts and command output.
    term.parser.registerOscHandler(133, (data) => {
        const type = String(data).charAt(0);
        if (!'ABCD'.includes(type) || !type)
            return true;
        const marker = term.registerMarker(0);
        if (marker) {
            // One mark of a type for each line, and 2000 in all; xterm.js
            // keeps the others until they are disposed of.
            const screen = term.buffer.active.type;
            const next = [];
            for (const mark of shellMarks) {
                if (mark.type === type && mark.screen === screen && mark.marker.line === marker.line)
                    mark.marker.dispose();
                if (!mark.marker.isDisposed)
                    next.push(mark);
            }
            next.push({type, screen, marker, column: term.buffer.active.cursorX});
            for (const mark of next.splice(0, next.length - 2000))
                mark.marker.dispose();
            shellMarks = next;
            syncProp('hasPromptMarks', true);
            // A or B: the shell waits for a command; C: one is running.
            syncPropLater('shellState', type);
        }
        return true;
    });
    // Progress (OSC 9;4) for the tab, and notifications (OSC 9, OSC 777)
    // for the app to show when the session is not on screen.
    term.parser.registerOscHandler(9, (data) => {
        const progress = TerminalBridgeHelpers.parseProgress(data);
        if (progress) {
            syncPropLater('progressState', progress.state);
            syncPropLater('progressValue', progress.value);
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

    // The layout report of termios doctor terminal (OSC 6973 with "?", and
    // the time in seconds, after which it waits 15 s for the answer): the
    // page sends its part to the app, which adds the views and the keyboard
    // and answers the program.
    // At most four answers a second: each is far longer than its query, and
    // output that repeats the query must not flood the program's input.
    let lastLayoutReport = 0;
    term.parser.registerOscHandler(6973, (data) => {
        const now = Date.now();
        const query = /^\?(?:;(\d{1,12}))?$/.exec(data);
        const late = query?.[1] !== undefined && now / 1000 - Number(query[1]) > 13;
        if (query && !late && !replaying && now - lastLayoutReport >= 250) {
            lastLayoutReport = now;
            native.terminalReport(layoutReport());
        }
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
    // xterm.js drops the selection on every resize. The keyboard coming or
    // going changes only the number of rows, and the scrollback's lines stay
    // where they are, so a selection made by touch is put back. With another
    // width the lines wrap anew, and a full-screen program draws anew.
    function fitKeepingSelection() {
        const range = touchSelection && term.buffer.active.type === 'normal' ? term.getSelectionPosition() : undefined;
        const text = range && term.getSelection();
        const kept = {anchor: selectionAnchor, text: selectedText};
        const cols = term.cols;
        fitAddon.fit();
        if (heldTop !== null && term.buffer.active.type === 'normal' && getCellSize().height) {
            const buffer = term.buffer.active;
            const line = heldAtEnd ? buffer.baseY : Math.min(Math.round(heldTop / getCellSize().height), buffer.baseY);
            // Not term.scrollLines: it counts from the scroll bar, which
            // learns of the resize only in the next frame.
            (term._core?._bufferService ?? term).scrollLines(line - buffer.viewportY);
        }
        if (!range || term.hasSelection() || term.cols !== cols)
            return;
        selectCells(range.start.y * cols + range.start.x, range.end.y * cols + range.end.x - 1);
        touchSelection = term.getSelection() === text;
        if (touchSelection) {
            selectionAnchor = kept.anchor;
            selectedText = kept.text;
        } else {
            term.clearSelection();
        }
        reportSelectionEnds();
    }

    function fitTerminal() {
        if (resizeFrame !== null)
            return;
        resizeFrame = requestAnimationFrame(() => {
            resizeFrame = null;
            fitKeepingSelection();
            renderNow();
            native.resize();
            scheduleScrollSync();
        });
    }

    // A resize clears the renderer's canvas, and xterm.js paints it again in
    // the next animation frame, so the page would show one empty frame: a
    // flash each time the keyboard comes or goes. Paint now instead, in the
    // same frame. Uses xterm.js internals; without them the usual repaint
    // follows a frame later.
    function renderNow() {
        const debouncer = term._core?._renderService?._renderDebouncer;
        if (!debouncer?._animationFrame || typeof debouncer._innerRefresh !== 'function')
            return;
        try {
            window.cancelAnimationFrame(debouncer._animationFrame);
            debouncer._innerRefresh();
        } catch (e) {
            console.warn('terminal: immediate repaint failed', e);
        }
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
            return touchSelection && term.hasSelection() ? selectedText : term.getSelection();
        },
        // Selects the word at a point.
        beginSelection(x, y) {
            const cell = selectionCell(x, y);
            if (!cell)
                return;
            const word = TerminalBridgeHelpers.wordAround(cell.row * term.cols + cell.col, cellTextIn(cell.row));
            holdCells(word.start, word.end);
            touchSelection = true;
            selectCells(word.start, word.end);
        },
        // Extends the selection from what it began with to a point.
        extendSelection(x, y) {
            const cell = selectionCell(x, y);
            const held = heldCells();
            if (!held || !cell)
                return;
            const index = cell.row * term.cols + cell.col;
            selectCells(Math.min(held.start, index), Math.max(held.end, index));
        },
        // Takes hold of the selection's start or end: extendSelection then
        // moves that end and keeps the other.
        grabSelection(start) {
            const range = term.getSelectionPosition();
            if (!range)
                return false;
            const kept = start ? range.end.y * term.cols + range.end.x - 1 : range.start.y * term.cols + range.start.x;
            holdCells(kept, kept);
            if (!touchSelection)
                selectedText = term.getSelection();
            touchSelection = true;
            return true;
        },
        selectAll() {
            touchSelection = true;
            term.selectAll();
            selectedText = term.getSelection();
            reportSelectionEnds();
        },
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
        clearSelection() {
            forgetTouchSelection();
            term.clearSelection();
            reportSelectionEnds();
        },
        setFocused(focused) {
            terminalElement.classList.toggle('terminal-focused', !!focused);
            setXtermAppActive(!!focused);
            reportFocus(!!focused);
        },
        scrollToBottom() {
            term.scrollToBottom();
            scheduleScrollSync();
        },
        // While the keyboard is dragged away the terminal gets its rows
        // below it at once. xterm.js would take them from the scrollback
        // above and move everything down; the row at the top stays instead,
        // as far as there are rows below.
        holdTop(top) {
            clearTimeout(heldTopTimer);
            heldTop = Number.isFinite(top) ? top : null;
            heldAtEnd = heldTop !== null && Math.round(heldTop / (getCellSize().height || 1)) >= term.buffer.active.baseY;
        },
        // After the resize that may still be on its way.
        releaseTop() {
            clearTimeout(heldTopTimer);
            heldTopTimer = setTimeout(() => {
                const {height} = getCellSize();
                // Output has moved the page from where the app's scroll view
                // is: say so again.
                if (heldTop !== null && Math.abs(heldTop - term.buffer.active.viewportY * height) > height) {
                    lastNativeScrollTop = undefined;
                    scheduleScrollSync();
                }
                heldTop = null;
            }, 400);
        },
        newScrollTop(top) {
            if (!Number.isFinite(top))
                return;
            const cellHeight = getCellSize().height;
            if (heldTop !== null) {
                if (top < heldTop - cellHeight / 2)
                    heldAtEnd = false;
                heldTop = top;
            }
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
            wordWrap.setEnabled(styleState.wrapAtWords !== false);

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
        setWriterToken(token) {
            writerToken = String(token);
        },
        // For tests: the prompt marks kept, and all markers in xterm.js.
        markCounts() {
            return [shellMarks.length, term.markers.length];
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
        // expected: the bracketed paste mode the app asked its question by.
        // Pastes nothing and returns 'mode' when the program changed it since.
        paste(text, expected) {
            const bracketed = !!term.modes.bracketedPasteMode;
            if (expected !== undefined && !!expected !== bracketed)
                return 'mode';
            const data = TerminalBridgeHelpers.preparePaste(text, bracketed);
            if (data.length > 0)
                native.sendInput(data);
            term.scrollToBottom();
            scheduleScrollSync();
            return true;
        },
        setUserGesture() {},
        setAccessibilityEnabled(on) {
            accessibilityOn = !!on;
            for (const type of Object.keys(announced)) {
                announced[type]?.dispose();
                announced[type] = null;
            }
            if (accessibilityOn)
                announced[term.buffer.active.type] = term.registerMarker(0);
            exposeRows(accessibilityOn);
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

    // The text in a cell for wordAround, counted from the top of the
    // scrollback; null outside the wrapped line that row is part of.
    function cellTextIn(ofRow) {
        const buffer = term.buffer.active;
        let first = ofRow, last = ofRow;
        while (first > 0 && buffer.getLine(first)?.isWrapped)
            first--;
        while (buffer.getLine(last + 1)?.isWrapped)
            last++;
        return (index) => {
            const row = Math.floor(index / term.cols);
            const cell = row < first || row > last ? undefined : buffer.getLine(row)?.getCell(index - row * term.cols);
            if (!cell)
                return null;
            return cell.getChars() || (cell.getWidth() === 0 ? '' : ' ');
        };
    }

    // A wide character (CJK, most emoji) has two cells: one of them alone
    // would leave the character out of the text, or half highlighted.
    function selectCells(start, end) {
        const buffer = term.buffer.active;
        const width = (index) => buffer.getLine(Math.floor(index / term.cols))?.getCell(index % term.cols)?.getWidth();
        if (start % term.cols > 0 && width(start) === 0 && width(start - 1) === 2)
            start--;
        if (end % term.cols < term.cols - 1 && width(end) === 2)
            end++;
        term.select(start % term.cols, Math.floor(start / term.cols), end - start + 1);
        selectedText = term.getSelection();
    }

    // Cell indexes count from the top of the scrollback, which loses rows
    // once it is full; a marker moves with them.
    function holdCells(start, end) {
        heldMarker?.dispose();
        const buffer = term.buffer.active;
        const row = Math.floor(start / term.cols);
        heldMarker = term.registerMarker(row - buffer.baseY - buffer.cursorY);
        selectionAnchor = {start, end, row, marker: heldMarker};
    }

    function heldCells() {
        if (!selectionAnchor)
            return null;
        const {start, end, row, marker} = selectionAnchor;
        if (!marker)
            return {start, end};
        if (marker.isDisposed || marker.line < 0)
            return null;
        const moved = (marker.line - row) * term.cols;
        return {start: start + moved, end: end + moved};
    }

    function forgetTouchSelection() {
        // A resize may put the selection back, with its marker.
        selectionAnchor = null;
        touchSelection = false;
        selectedText = '';
        reportSelectionEnds();
    }

    // Where the ends of a selection made by touch are on screen, for the
    // app's handles: [start x, start y, end x, end y, cell width, cell
    // height], y at the top of the row; null without one. A scrolled-off end
    // has a y outside the page.
    function reportSelectionEnds() {
        let ends = null;
        const range = touchSelection ? term.getSelectionPosition() : undefined;
        const rect = range && terminalElement.querySelector('.xterm-screen')?.getBoundingClientRect();
        const cell = getCellSize();
        if (rect && cell.width && cell.height) {
            const top = term.buffer.active.viewportY;
            ends = [
                rect.left + range.start.x * cell.width, rect.top + (range.start.y - top) * cell.height,
                rect.left + range.end.x * cell.width, rect.top + (range.end.y - top) * cell.height,
                cell.width, cell.height,
            ];
        }
        const report = JSON.stringify(ends);
        if (report === reportedSelectionEnds)
            return;
        reportedSelectionEnds = report;
        native.selectionEnds(ends);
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
            touchStart = touch ? {x: touch.clientX, y: touch.clientY, time: Date.now(), selection: term.hasSelection()} : null;
            event.stopPropagation();
        }, {capture: true});
        terminalElement.addEventListener('touchmove', (event) => event.stopPropagation(), {capture: true});
        terminalElement.addEventListener('touchend', (event) => {
            const touch = event.changedTouches[0];
            const end = touch && event.touches.length === 0 ? {x: touch.clientX, y: touch.clientY, time: Date.now()} : null;
            // The touch that made a selection ends here too, and a scroll
            // keeps one: only a later tap clears it, and one made by touch
            // is then cleared without bringing up the keyboard.
            const selected = term.hasSelection();
            let tap = TerminalBridgeHelpers.isTap(touchStart, end) && (!selected || touchStart.selection);
            touchStart = null;
            let link = null;
            if (tap && selected) {
                tap = !touchSelection;
                window.exports.clearSelection();
            } else if (tap && !clickAt(end.x, end.y))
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

    // The screen is drawn on a canvas, which VoiceOver cannot read: with this
    // on, xterm.js keeps the rows in view as text elements over it, too. Its
    // own live region stays silent, because the app announces new output, and
    // empty, because without key events nothing ever clears it.
    function exposeRows(on) {
        term.options.screenReaderMode = on;
        const manager = term._core?._accessibilityManager?.value;
        if (on && manager)
            manager._handleChar = () => {};
        terminalElement.querySelector('.live-region')?.setAttribute('aria-live', 'off');
    }

    function scheduleAnnouncement() {
        if (!accessibilityOn || announceTimer !== null)
            return;
        announceTimer = setTimeout(() => {
            announceTimer = null;
            if (!accessibilityOn)
                return;
            const buffer = term.buffer.active;
            const end = buffer.baseY + buffer.cursorY;
            const last = announced[buffer.type];
            // A full-screen program draws a new screen, which is read by
            // touch; announcing starts below what it has drawn first.
            const drawn = last === null && buffer.type === 'alternate';
            const from = last && !last.isDisposed ? last.line : drawn ? end : 0;
            const start = Math.max(from, end - 20);
            const lines = [];
            for (let y = start; y < end; y++)
                lines.push(buffer.getLine(y)?.translateToString(true) ?? '');
            last?.dispose();
            announced[buffer.type] = term.registerMarker(0);
            if (buffer.type === 'normal') {
                announced.alternate?.dispose();
                announced.alternate = null;
            }
            const text = TerminalBridgeHelpers.announcement(lines);
            if (text && !replaying)
                native.announce(text);
        }, 1000);
    }

    function afterWrite() {
        scheduleAnnouncement();
        scheduleScrollSync();
        syncModes();
        flushLaterProps(); // the timer of a hidden page can be very late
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

    // For what output can change thousands of times a second and the app only
    // shows: at once, then at most ten times a second, always the last value.
    const laterProps = new Map();
    let laterPropsTimer = null;
    let laterPropsSent = -Infinity;

    function syncPropLater(name, value) {
        laterProps.set(name, value);
        flushLaterProps();
    }

    function flushLaterProps() {
        if (laterProps.size === 0)
            return;
        const wait = laterPropsSent + 100 - performance.now();
        if (wait > 0) {
            laterPropsTimer ??= setTimeout(() => {
                laterPropsTimer = null;
                flushLaterProps();
            }, wait);
            return;
        }
        laterPropsSent = performance.now();
        for (const [name, value] of laterProps)
            syncProp(name, value);
        laterProps.clear();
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
            'wrap at words': `${styleState.wrapAtWords !== false ? 'on' : 'off'}; ${wordWrap.wrappedLines()} lines wrapped at words; ` +
                `the program ${wordWrap.state.plain ? 'reads lines' : 'reads keys'}`,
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
