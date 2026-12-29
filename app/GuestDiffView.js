// The diff view of termios diff (GuestPreview.m): parses a unified diff, as
// git diff or diff -u print it, and renders it for a phone screen. The page
// that loads this script holds the diff as JSON in a data block and allows
// no other script, style, image, frame or connection (its
// Content-Security-Policy), so nothing in the diff can run: every piece of
// it reaches the page as text (textContent), never as markup.
//
// Also loaded by node for the tests (tests/terminal/diff_view.test.js and
// diff_view_browser.js): module.exports is the same object as the page's
// TermiosDiff.

(function (root) {
    'use strict';

    // Limits that keep a phone responsive. Lines beyond LINE_DISPLAY_LIMIT
    // characters are cut for display; word highlights are computed only for
    // shorter lines and smaller blocks; a file with more than FILE_LINE_LIMIT
    // lines, and every file after TOTAL_LINE_LIMIT lines in all, waits for a
    // tap before it is drawn.
    const LIMITS = {
        LINE_DISPLAY_LIMIT: 4000,
        WORD_DIFF_LINE_LIMIT: 600,
        WORD_DIFF_TOKEN_LIMIT: 400,
        FILE_LINE_LIMIT: 3000,
        TOTAL_LINE_LIMIT: 20000,
        FILE_SECTION_LIMIT: 500,
        CONTEXT_KEEP: 3,
        CONTEXT_COLLAPSE: 8,
        SIDE_BY_SIDE_WIDTH: 700,
    };

    // --- Parsing ---

    // A path as git prints it: plain, or in double quotes with C escapes
    // (octal bytes for non-ASCII, which are UTF-8).
    function unquote(text) {
        if (text.length < 2 || text[0] !== '"' || text[text.length - 1] !== '"')
            return text;
        const bytes = [];
        const pushText = (s) => {
            for (const b of new TextEncoder().encode(s))
                bytes.push(b);
        };
        const simple = {n: 10, t: 9, r: 13, '"': 34, '\\': 92, a: 7, b: 8, f: 12, v: 11};
        for (let i = 1; i < text.length - 1; i++) {
            const c = text[i];
            if (c !== '\\') {
                pushText(c);
                continue;
            }
            const next = text[i + 1];
            if (next !== undefined && /[0-7]/.test(next)) {
                const octal = text.slice(i + 1, i + 4).match(/^[0-7]{1,3}/)[0];
                bytes.push(parseInt(octal, 8) & 255);
                i += octal.length;
            } else if (next !== undefined && Object.prototype.hasOwnProperty.call(simple, next)) {
                bytes.push(simple[next]);
                i++;
            } else {
                pushText(c);
            }
        }
        return new TextDecoder('utf-8').decode(new Uint8Array(bytes));
    }

    // "a/x" -> "x"; /dev/null -> null.
    function stripPrefix(path) {
        if (path === '/dev/null')
            return null;
        return /^[abciwo12]\//.test(path) ? path.slice(2) : path;
    }

    // The path on a ---/+++ line: up to a tab (diff -u adds a date), unquoted.
    function headerPath(rest) {
        let path = rest;
        if (path[0] !== '"') {
            const tab = path.indexOf('\t');
            if (tab >= 0)
                path = path.slice(0, tab);
        } else {
            const end = path.lastIndexOf('"');
            path = path.slice(0, end + 1);
        }
        return stripPrefix(unquote(path.replace(/\s+$/, '')));
    }

    // diff --git a/x b/y: the two paths, when they can be told apart.
    function gitPaths(rest) {
        if (rest[0] === '"') {
            const m = rest.match(/^("(?:[^"\\]|\\.)*") ("(?:[^"\\]|\\.)*"|\S.*)$/);
            if (m)
                return [stripPrefix(unquote(m[1])), stripPrefix(unquote(m[2]))];
        }
        // a/PATH b/PATH with the same PATH (no rename): split in the middle.
        const half = (rest.length - 1) / 2;
        if (Number.isInteger(half) && rest[half] === ' ' && rest.slice(2, half) === rest.slice(half + 3))
            return [stripPrefix(rest.slice(0, half)), stripPrefix(rest.slice(half + 1))];
        const m = rest.match(/^(\S+) (\S+)$/);
        return m ? [stripPrefix(m[1]), stripPrefix(m[2])] : [null, null];
    }

    function newFile() {
        return {
            oldPath: null, newPath: null, status: 'modified', binary: false, oldMode: null, newMode: null,
            similarity: null, hunks: [], additions: 0, deletions: 0, lineCount: 0, notes: [],
        };
    }

    const HUNK = /^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@ ?(.*)$/;

    function parse(text) {
        if (typeof text !== 'string')
            text = '';
        const lines = text.split('\n');
        if (lines.length && lines[lines.length - 1] === '')
            lines.pop();
        const files = [];
        let file = null;
        let i = 0;
        const start = () => {
            file = newFile();
            files.push(file);
        };
        while (i < lines.length) {
            let line = lines[i].replace(/\r$/, '');
            if (line.startsWith('diff --git ')) {
                start();
                [file.oldPath, file.newPath] = gitPaths(line.slice(11));
                i++;
                continue;
            }
            if (line.startsWith('diff ') && !line.startsWith('diff --git')) {
                // diff -u, -r or --cc: a new file follows.
                start();
                file.notes.push(line);
                i++;
                continue;
            }
            if (line.startsWith('--- ') && i + 1 < lines.length && lines[i + 1].startsWith('+++ ')) {
                if (!file || file.hunks.length > 0 || file.binary)
                    start();
                const oldPath = headerPath(line.slice(4));
                const newPath = headerPath(lines[i + 1].replace(/\r$/, '').slice(4));
                if (oldPath !== null || file.oldPath === null)
                    file.oldPath = oldPath;
                if (newPath !== null || file.newPath === null)
                    file.newPath = newPath;
                if (oldPath === null)
                    file.status = 'added';
                else if (newPath === null)
                    file.status = 'deleted';
                i += 2;
                continue;
            }
            const hunk = file && line.match(HUNK);
            if (hunk) {
                const h = {
                    oldStart: +hunk[1], oldLines: hunk[2] === undefined ? 1 : +hunk[2],
                    newStart: +hunk[3], newLines: hunk[4] === undefined ? 1 : +hunk[4],
                    section: hunk[5] || '', lines: [],
                };
                file.hunks.push(h);
                i++;
                let oldLeft = h.oldLines, newLeft = h.newLines;
                let oldNo = h.oldStart, newNo = h.newStart;
                // The counts in the header say where the hunk ends, so a
                // removed line that reads "-- x" is not taken for a header.
                while (i < lines.length && (oldLeft > 0 || newLeft > 0 || lines[i].startsWith('\\'))) {
                    const body = lines[i].replace(/\r$/, '');
                    const mark = body[0];
                    if (mark === '\\') {
                        if (h.lines.length)
                            h.lines[h.lines.length - 1].noNewline = true;
                    } else if (mark === '+' && newLeft > 0) {
                        h.lines.push({type: 'add', text: body.slice(1), oldNo: null, newNo: newNo++});
                        newLeft--;
                        file.additions++;
                    } else if (mark === '-' && oldLeft > 0) {
                        h.lines.push({type: 'del', text: body.slice(1), oldNo: oldNo++, newNo: null});
                        oldLeft--;
                        file.deletions++;
                    } else if ((mark === ' ' || body === '') && oldLeft > 0 && newLeft > 0) {
                        h.lines.push({type: 'ctx', text: body.slice(1), oldNo: oldNo++, newNo: newNo++});
                        oldLeft--;
                        newLeft--;
                    } else {
                        break;  // a malformed hunk ends here
                    }
                    i++;
                }
                file.lineCount += h.lines.length;
                continue;
            }
            if (file) {
                let m;
                if ((m = line.match(/^new file mode (\d+)/))) {
                    file.status = 'added';
                    file.newMode = m[1];
                } else if ((m = line.match(/^deleted file mode (\d+)/))) {
                    file.status = 'deleted';
                    file.oldMode = m[1];
                } else if ((m = line.match(/^old mode (\d+)/))) {
                    file.oldMode = m[1];
                } else if ((m = line.match(/^new mode (\d+)/))) {
                    file.newMode = m[1];
                } else if ((m = line.match(/^(?:similarity|dissimilarity) index (\d+)%/))) {
                    file.similarity = +m[1];
                } else if ((m = line.match(/^rename from (.*)$/))) {
                    file.status = 'renamed';
                    file.oldPath = unquote(m[1]);
                } else if ((m = line.match(/^rename to (.*)$/))) {
                    file.status = 'renamed';
                    file.newPath = unquote(m[1]);
                } else if ((m = line.match(/^copy from (.*)$/))) {
                    file.status = 'copied';
                    file.oldPath = unquote(m[1]);
                } else if ((m = line.match(/^copy to (.*)$/))) {
                    file.status = 'copied';
                    file.newPath = unquote(m[1]);
                } else if (/^Binary files .* differ$/.test(line) || line === 'GIT binary patch') {
                    file.binary = true;
                    if (line === 'GIT binary patch') {
                        // Skip the encoded data: literal/delta blocks up to
                        // the next file.
                        i++;
                        while (i < lines.length && !lines[i].startsWith('diff '))
                            i++;
                        continue;
                    }
                }
            }
            i++;
        }
        for (const f of files) {
            if (f.oldPath === null && f.newPath === null)
                f.newPath = f.notes.length ? f.notes[0] : '(unnamed)';
        }
        return {files};
    }

    // --- Word differences ---

    // Words, runs of spaces and single other characters.
    function tokenize(text) {
        return text.match(/[\p{L}\p{N}_]+|\s+|[^\p{L}\p{N}_\s]/gu) || [];
    }

    // Marks the tokens of two lines that differ, by a longest common
    // subsequence of tokens. Returns [oldParts, newParts], each a list of
    // [text, changed]; null when the lines are too long or too different to
    // be worth it.
    function wordDiff(a, b) {
        if (a.length > LIMITS.WORD_DIFF_LINE_LIMIT || b.length > LIMITS.WORD_DIFF_LINE_LIMIT)
            return null;
        const x = tokenize(a), y = tokenize(b);
        if (x.length > LIMITS.WORD_DIFF_TOKEN_LIMIT || y.length > LIMITS.WORD_DIFF_TOKEN_LIMIT)
            return null;
        const n = x.length, m = y.length;
        const table = Array.from({length: n + 1}, () => new Uint16Array(m + 1));
        for (let i = n - 1; i >= 0; i--) {
            for (let j = m - 1; j >= 0; j--)
                table[i][j] = x[i] === y[j] ? table[i + 1][j + 1] + 1 : Math.max(table[i + 1][j], table[i][j + 1]);
        }
        const oldParts = [], newParts = [];
        const add = (parts, text, changed) => {
            const last = parts[parts.length - 1];
            if (last && last[1] === changed)
                last[0] += text;
            else
                parts.push([text, changed]);
        };
        let i = 0, j = 0, common = 0;
        while (i < n && j < m) {
            if (x[i] === y[j]) {
                add(oldParts, x[i], false);
                add(newParts, y[j], false);
                common += x[i].length;
                i++;
                j++;
            } else if (table[i + 1][j] >= table[i][j + 1]) {
                add(oldParts, x[i++], true);
            } else {
                add(newParts, y[j++], true);
            }
        }
        while (i < n)
            add(oldParts, x[i++], true);
        while (j < m)
            add(newParts, y[j++], true);
        // Lines with little in common read better as wholly changed.
        if (common * 3 < Math.max(a.length, b.length))
            return null;
        return [oldParts, newParts];
    }

    // Pairs each block of removed lines with the added lines after it, for
    // word highlights and the side-by-side view. Returns rows of
    // {left, right} (either may be null) in order.
    function pairRows(lines) {
        const rows = [];
        let k = 0;
        while (k < lines.length) {
            const line = lines[k];
            if (line.type === 'ctx') {
                rows.push({left: line, right: line});
                k++;
                continue;
            }
            const dels = [], adds = [];
            while (k < lines.length && lines[k].type === 'del')
                dels.push(lines[k++]);
            while (k < lines.length && lines[k].type === 'add')
                adds.push(lines[k++]);
            for (let r = 0; r < Math.max(dels.length, adds.length); r++)
                rows.push({left: dels[r] || null, right: adds[r] || null});
        }
        return rows;
    }

    // --- Rendering ---

    const CSS = `
:root { color-scheme: light dark; }
* { box-sizing: border-box; }
html, body { margin: 0; padding: 0; background: var(--bg); color: var(--fg);
  font: 15px -apple-system, system-ui, sans-serif; -webkit-text-size-adjust: 100%; }
button { font: inherit; color: inherit; background: transparent; border: 0; padding: 0; cursor: pointer; }
.bar { position: sticky; top: 0; z-index: 3; display: flex; flex-wrap: wrap; align-items: center; gap: 8px;
  padding: 8px 12px; background: var(--bg); border-bottom: 1px solid var(--rule); }
.bar .summary { flex: 1 1 auto; min-width: 0; }
.add-count { color: var(--green); }
.del-count { color: var(--red); }
.toggle { min-height: 44px; min-width: 44px; padding: 0 14px; border-radius: 10px; border: 1px solid var(--accent);
  color: var(--accent); }
.toggle[aria-pressed="true"] { background: var(--accent-fill); }
.toggle[disabled] { opacity: 0.4; }
.notice { margin: 10px 12px; padding: 10px 12px; border-radius: 10px; border: 1px solid var(--accent);
  background: var(--accent-fill); }
.files { list-style: none; margin: 0; padding: 4px 0; border-bottom: 1px solid var(--rule); }
.files li button { display: flex; width: 100%; min-height: 44px; align-items: center; gap: 8px; padding: 6px 12px;
  text-align: left; }
.files .path { flex: 1 1 auto; min-width: 0; overflow-wrap: anywhere; }
.badge { font-size: 12px; padding: 2px 6px; border-radius: 6px; border: 1px solid var(--rule); white-space: nowrap; }
.file { border-bottom: 1px solid var(--rule); scroll-margin-top: var(--bar-height, 60px); }
.file-head { position: sticky; top: var(--bar-height, 60px); z-index: 2; display: flex; width: 100%; align-items: center;
  gap: 8px; min-height: 48px; padding: 6px 12px; background: var(--head-bg); text-align: left; }
.file-head .path { flex: 1 1 auto; min-width: 0; font-weight: 600; overflow-wrap: anywhere; }
.file-head .chevron { width: 1em; }
.file-notes { padding: 6px 12px; color: var(--muted); font-size: 14px; }
.hunk-head { padding: 6px 12px; color: var(--muted); background: var(--hunk-bg);
  font: 13px ui-monospace, Menlo, monospace; overflow-wrap: anywhere; }
.lines { font: 13px/1.45 ui-monospace, "SF Mono", Menlo, monospace; }
.row { display: grid; grid-template-columns: 3.2em 3.2em 1.2em minmax(0, 1fr); }
.side .row { grid-template-columns: 3em minmax(0, 1fr) 3em minmax(0, 1fr); }
.no { color: var(--muted); text-align: right; padding-right: 6px; user-select: none; -webkit-user-select: none; }
.mark { color: var(--muted); user-select: none; -webkit-user-select: none; }
.text { white-space: pre-wrap; overflow-wrap: anywhere; min-width: 0; padding-right: 8px; }
.add { background: var(--green-bg); }
.del { background: var(--red-bg); }
.add .mark { color: var(--green); }
.del .mark { color: var(--red); }
.add .wd { background: var(--green-word); border-radius: 2px; }
.del .wd { background: var(--red-word); border-radius: 2px; }
.empty { background: var(--hunk-bg); }
.cut { color: var(--muted); font-style: italic; }
.eol { color: var(--muted); font-style: italic; }
.expand { display: block; width: 100%; min-height: 44px; padding: 0 12px; text-align: left; color: var(--accent);
  background: var(--hunk-bg); font: 13px ui-monospace, Menlo, monospace; }
.placeholder { padding: 12px; color: var(--muted); }
.show-file { min-height: 44px; padding: 0 14px; border-radius: 10px; border: 1px solid var(--accent); color: var(--accent);
  margin: 4px 12px 12px; }
.collapsed .body { display: none; }
`;

    function hexToRgb(hex) {
        const m = /^#([0-9a-f]{3}|[0-9a-f]{6})(?:[0-9a-f]{2})?$/i.exec(String(hex || ''));
        if (!m)
            return null;
        let h = m[1];
        if (h.length === 3)
            h = h.split('').map((c) => c + c).join('');
        return [parseInt(h.slice(0, 2), 16), parseInt(h.slice(2, 4), 16), parseInt(h.slice(4, 6), 16)];
    }

    // Colours from the app's theme; anything that is not a #rgb or #rrggbb
    // colour falls back, so a theme value can never carry CSS.
    function themeVariables(theme) {
        theme = theme && typeof theme === 'object' ? theme : {};
        const dark = theme.dark !== false;
        const pick = (value, fallback) => (hexToRgb(value) ? value : fallback);
        const bg = pick(theme.background, dark ? '#12141a' : '#f0f0ec');
        const fg = pick(theme.foreground, dark ? '#ebeef0' : '#12141a');
        const red = pick(theme.red, dark ? '#cc6352' : '#a8402f');
        const green = pick(theme.green, dark ? '#3e8f7f' : '#255d52');
        const muted = pick(theme.muted, dark ? '#6c747e' : '#5b6169');
        const accent = pick(theme.accent, fg);
        const rgba = (hex, alpha) => `rgba(${hexToRgb(hex).join(', ')}, ${alpha})`;
        return {
            '--bg': bg, '--fg': fg, '--red': red, '--green': green, '--muted': muted, '--accent': accent,
            '--accent-fill': rgba(accent, 0.16), '--rule': rgba(fg, 0.14), '--head-bg': bg,
            '--hunk-bg': rgba(fg, 0.05), '--red-bg': rgba(red, dark ? 0.16 : 0.12),
            '--green-bg': rgba(green, dark ? 0.18 : 0.13), '--red-word': rgba(red, dark ? 0.42 : 0.32),
            '--green-word': rgba(green, dark ? 0.45 : 0.35),
        };
    }

    function el(doc, tag, className, text) {
        const node = doc.createElement(tag);
        if (className)
            node.className = className;
        if (text !== undefined)
            node.textContent = text;
        return node;
    }

    function displayPath(file) {
        if ((file.status === 'renamed' || file.status === 'copied') && file.oldPath && file.newPath &&
                file.oldPath !== file.newPath)
            return `${file.oldPath} \u2192 ${file.newPath}`;
        return file.newPath || file.oldPath || '(unnamed)';
    }

    function badges(file) {
        const list = [];
        if (file.status !== 'modified')
            list.push(file.similarity !== null && file.status !== 'added' && file.status !== 'deleted' ?
                `${file.status} ${file.similarity}%` : file.status);
        if (file.oldMode && file.newMode && file.oldMode !== file.newMode)
            list.push(`mode ${file.oldMode} \u2192 ${file.newMode}`);
        else if (file.status === 'added' && file.newMode && file.newMode !== '100644')
            list.push(`mode ${file.newMode}`);
        if (file.binary)
            list.push('binary');
        return list;
    }

    // The text of one line, cut for display when very long, with word
    // highlights when parts are given.
    function fillText(doc, cell, text, parts) {
        if (parts) {
            for (const [piece, changed] of parts)
                cell.appendChild(changed ? el(doc, 'span', 'wd', piece) : doc.createTextNode(piece));
            return;
        }
        if (text.length > LIMITS.LINE_DISPLAY_LIMIT) {
            cell.appendChild(doc.createTextNode(text.slice(0, LIMITS.LINE_DISPLAY_LIMIT)));
            cell.appendChild(el(doc, 'span', 'cut', ` \u2026 ${text.length - LIMITS.LINE_DISPLAY_LIMIT} more characters`));
            return;
        }
        cell.appendChild(doc.createTextNode(text));
    }

    function numberCell(doc, value) {
        return el(doc, 'span', 'no', value === null || value === undefined ? '' : String(value));
    }

    // Word parts for each line object, by pairing removed and added lines.
    function wordParts(lines) {
        const parts = new Map();
        for (const row of pairRows(lines)) {
            if (row.left && row.right && row.left !== row.right) {
                const d = wordDiff(row.left.text, row.right.text);
                if (d) {
                    parts.set(row.left, d[0]);
                    parts.set(row.right, d[1]);
                }
            }
        }
        return parts;
    }

    function unifiedRow(doc, line, parts) {
        const row = el(doc, 'div', `row ${line.type}`);
        row.appendChild(numberCell(doc, line.oldNo));
        row.appendChild(numberCell(doc, line.newNo));
        row.appendChild(el(doc, 'span', 'mark', line.type === 'add' ? '+' : line.type === 'del' ? '\u2212' : ''));
        const text = el(doc, 'span', 'text');
        fillText(doc, text, line.text, parts.get(line));
        if (line.noNewline)
            text.appendChild(el(doc, 'span', 'eol', ' (no newline at end)'));
        row.appendChild(text);
        return row;
    }

    function sideRow(doc, pair, parts) {
        const row = el(doc, 'div', 'row');
        const half = (line, side) => {
            const no = numberCell(doc, line ? (side === 'left' ? line.oldNo : line.newNo) : null);
            const text = el(doc, 'span', 'text');
            const kind = !line ? 'empty' : line.type;
            no.classList.add(kind);
            text.classList.add(kind);
            if (line) {
                fillText(doc, text, line.text, parts.get(line));
                if (line.noNewline)
                    text.appendChild(el(doc, 'span', 'eol', ' (no newline at end)'));
            }
            row.appendChild(no);
            row.appendChild(text);
        };
        half(pair.left, 'left');
        half(pair.right, 'right');
        return row;
    }

    // Runs of more than CONTEXT_COLLAPSE unchanged lines show their first and
    // last CONTEXT_KEEP lines; a button shows the rest.
    function segments(items, isContext) {
        const out = [];
        let k = 0;
        while (k < items.length) {
            if (!isContext(items[k])) {
                out.push({show: [items[k]]});
                k++;
                continue;
            }
            let end = k;
            while (end < items.length && isContext(items[end]))
                end++;
            const run = items.slice(k, end);
            const keepHead = k === 0 ? 0 : LIMITS.CONTEXT_KEEP;
            const keepTail = end === items.length ? 0 : LIMITS.CONTEXT_KEEP;
            if (run.length > LIMITS.CONTEXT_COLLAPSE && run.length > keepHead + keepTail + 1) {
                out.push({show: run.slice(0, keepHead)});
                out.push({hidden: run.slice(keepHead, run.length - keepTail)});
                out.push({show: run.slice(run.length - keepTail)});
            } else {
                out.push({show: run});
            }
            k = end;
        }
        return out;
    }

    function renderHunk(doc, hunk, sideBySide) {
        const box = el(doc, 'div', 'hunk');
        box.appendChild(el(doc, 'div', 'hunk-head',
            `@@ \u2212${hunk.oldStart},${hunk.oldLines} +${hunk.newStart},${hunk.newLines} @@${hunk.section ? ' ' + hunk.section : ''}`));
        const lines = el(doc, 'div', 'lines');
        const parts = wordParts(hunk.lines);
        const items = sideBySide ? pairRows(hunk.lines) : hunk.lines;
        const isContext = sideBySide ? (r) => r.left && r.left === r.right : (l) => l.type === 'ctx';
        const draw = (item) => (sideBySide ? sideRow(doc, item, parts) : unifiedRow(doc, item, parts));
        for (const segment of segments(items, isContext)) {
            if (segment.show) {
                for (const item of segment.show)
                    lines.appendChild(draw(item));
                continue;
            }
            const hidden = segment.hidden;
            const button = el(doc, 'button', 'expand',
                `\u22ef ${hidden.length} unchanged line${hidden.length === 1 ? '' : 's'}`);
            button.type = 'button';
            button.addEventListener('click', () => {
                const fragment = doc.createDocumentFragment();
                for (const item of hidden)
                    fragment.appendChild(draw(item));
                button.replaceWith(fragment);
            });
            lines.appendChild(button);
        }
        box.appendChild(lines);
        return box;
    }

    function renderFileBody(doc, body, file, sideBySide) {
        body.textContent = '';
        if (file.notes.length && !file.hunks.length)
            body.appendChild(el(doc, 'div', 'file-notes', file.notes.join('\n')));
        if (file.binary && !file.hunks.length)
            body.appendChild(el(doc, 'div', 'file-notes', 'Binary file; its contents are not shown.'));
        else if (!file.hunks.length && !file.notes.length)
            body.appendChild(el(doc, 'div', 'file-notes',
                file.oldMode || file.newMode ? 'Only the mode changed.' :
                    file.status === 'renamed' || file.status === 'copied' ? 'The contents are unchanged.' : 'No changes shown.'));
        for (const hunk of file.hunks)
            body.appendChild(renderHunk(doc, hunk, sideBySide));
    }

    function render(doc, container, model, options) {
        options = options || {};
        const win = doc.defaultView;
        container.textContent = '';
        const files = model.files || [];
        let sideBySide = false;
        const additions = files.reduce((n, f) => n + f.additions, 0);
        const deletions = files.reduce((n, f) => n + f.deletions, 0);

        const bar = el(doc, 'div', 'bar');
        const summary = el(doc, 'div', 'summary');
        summary.appendChild(doc.createTextNode(`${files.length} file${files.length === 1 ? '' : 's'} `));
        summary.appendChild(el(doc, 'span', 'add-count', `+${additions}`));
        summary.appendChild(doc.createTextNode(' '));
        summary.appendChild(el(doc, 'span', 'del-count', `\u2212${deletions}`));
        bar.appendChild(summary);
        const toggle = el(doc, 'button', 'toggle', 'Side by side');
        toggle.type = 'button';
        toggle.setAttribute('aria-pressed', 'false');
        bar.appendChild(toggle);
        container.appendChild(bar);

        if (options.truncated)
            container.appendChild(el(doc, 'div', 'notice',
                'The diff was longer than Termios shows; only its beginning is here. Narrow it with a path, ' +
                'for example: termios diff -- src/'));
        if (!files.length) {
            container.appendChild(el(doc, 'div', 'notice', options.emptyText || 'No changes.'));
            toggle.disabled = true;
            return {files: [], setSideBySide() {}};
        }

        // Every file costs page elements even before it is drawn; past the
        // limit they are only counted.
        const shown = files.slice(0, LIMITS.FILE_SECTION_LIMIT);
        if (files.length > shown.length)
            container.appendChild(el(doc, 'div', 'notice',
                `${files.length - shown.length} more files are not shown. Narrow the diff with a path, ` +
                'for example: termios diff -- src/'));
        const list = el(doc, 'ul', 'files');
        const sections = [];
        let budget = LIMITS.TOTAL_LINE_LIMIT;
        shown.forEach((file, index) => {
            const item = el(doc, 'li');
            const jump = el(doc, 'button');
            jump.type = 'button';
            jump.appendChild(el(doc, 'span', 'path', displayPath(file)));
            for (const badge of badges(file))
                jump.appendChild(el(doc, 'span', 'badge', badge));
            jump.appendChild(el(doc, 'span', 'add-count', `+${file.additions}`));
            jump.appendChild(el(doc, 'span', 'del-count', `\u2212${file.deletions}`));
            item.appendChild(jump);
            list.appendChild(item);

            const section = el(doc, 'section', 'file');
            section.id = `file-${index}`;
            const head = el(doc, 'button', 'file-head');
            head.type = 'button';
            head.setAttribute('aria-expanded', 'true');
            head.appendChild(el(doc, 'span', 'chevron', '\u25be'));
            head.appendChild(el(doc, 'span', 'path', displayPath(file)));
            for (const badge of badges(file))
                head.appendChild(el(doc, 'span', 'badge', badge));
            head.appendChild(el(doc, 'span', 'add-count', `+${file.additions}`));
            head.appendChild(el(doc, 'span', 'del-count', `\u2212${file.deletions}`));
            const body = el(doc, 'div', 'body');
            section.appendChild(head);
            section.appendChild(body);
            container.appendChild(section);

            // Large files, and every file once the budget is spent, wait
            // for a tap; the rest are drawn when they come near the screen.
            const large = file.lineCount > LIMITS.FILE_LINE_LIMIT || file.lineCount > budget;
            budget -= Math.min(file.lineCount, budget);
            const state = {file, section, body, drawn: false, held: large};
            const placeholder = () => {
                body.textContent = '';
                if (state.held) {
                    body.appendChild(el(doc, 'div', 'placeholder',
                        `${file.lineCount} lines: too many to draw at once.`));
                    const show = el(doc, 'button', 'show-file', 'Show this file');
                    show.type = 'button';
                    show.addEventListener('click', () => {
                        state.held = false;
                        draw();
                    });
                    body.appendChild(show);
                } else {
                    body.appendChild(el(doc, 'div', 'placeholder', `${file.lineCount} lines`));
                    // Roughly the height the lines will take.
                    body.firstChild.style.minHeight = `${Math.min(file.lineCount, 200) * 19}px`;
                }
            };
            const draw = () => {
                if (state.held)
                    return;
                state.drawn = true;
                renderFileBody(doc, body, file, sideBySide);
            };
            state.draw = draw;
            state.reset = () => {
                state.drawn = false;
                placeholder();
            };
            placeholder();
            head.addEventListener('click', () => {
                const collapsed = section.classList.toggle('collapsed');
                head.setAttribute('aria-expanded', String(!collapsed));
                head.firstChild.textContent = collapsed ? '\u25b8' : '\u25be';
            });
            jump.addEventListener('click', () => {
                if (!state.drawn)
                    draw();
                section.classList.remove('collapsed');
                section.scrollIntoView({block: 'start'});
            });
            sections.push(state);
        });
        container.insertBefore(list, sections.length ? sections[0].section : null);

        // Draw files as they approach the screen.
        let observer = null;
        if (win && typeof win.IntersectionObserver === 'function') {
            observer = new win.IntersectionObserver((entries) => {
                for (const entry of entries) {
                    if (!entry.isIntersecting)
                        continue;
                    const state = sections.find((s) => s.section === entry.target);
                    if (state && !state.drawn)
                        state.draw();
                }
            }, {rootMargin: '800px 0px'});
            for (const state of sections)
                observer.observe(state.section);
        } else {
            for (const state of sections)
                state.draw();
        }

        const setSideBySide = (on) => {
            sideBySide = !!on;
            toggle.setAttribute('aria-pressed', String(sideBySide));
            toggle.textContent = sideBySide ? 'Unified' : 'Side by side';
            container.classList.toggle('side', sideBySide);
            for (const state of sections) {
                if (state.drawn)
                    state.draw();
            }
        };
        const fit = () => {
            const wide = !win || win.innerWidth >= LIMITS.SIDE_BY_SIDE_WIDTH;
            toggle.disabled = !wide;
            toggle.title = wide ? '' : 'Needs a wider screen: turn the phone sideways';
            if (!wide && sideBySide)
                setSideBySide(false);
            doc.documentElement.style.setProperty('--bar-height', `${bar.offsetHeight || 60}px`);
        };
        toggle.addEventListener('click', () => {
            if (!toggle.disabled)
                setSideBySide(!sideBySide);
        });
        if (win)
            win.addEventListener('resize', fit);
        fit();
        return {files: sections, setSideBySide};
    }

    // Reads the page's data block and draws the diff.
    function start(doc) {
        const data = JSON.parse(doc.getElementById('termios-diff-data').textContent);
        const nonce = doc.currentScript ? doc.currentScript.nonce || doc.currentScript.getAttribute('nonce') : '';
        const style = doc.createElement('style');
        if (nonce)
            style.setAttribute('nonce', nonce);
        style.textContent = CSS;
        doc.head.appendChild(style);
        const variables = themeVariables(data.theme);
        for (const name of Object.keys(variables))
            doc.documentElement.style.setProperty(name, variables[name]);
        const model = parse(data.diff);
        const container = doc.createElement('main');
        doc.body.appendChild(container);
        return render(doc, container, model, {truncated: !!data.truncated});
    }

    const api = {LIMITS, parse, tokenize, wordDiff, pairRows, segments, themeVariables, render, start, unquote, css: CSS};
    if (typeof module === 'object' && module.exports)
        module.exports = api;
    else
        root.TermiosDiff = api;
})(typeof window !== 'undefined' ? window : this);
