// Driver helpers for `termios web`, loaded into an isolated content world
// ("termios"), so the page's own scripts can neither see nor replace them.
// They share the page's DOM. Every function returns a plain JSON-compatible
// object; failures are {error: CODE, message: TEXT}, never exceptions.
(function () {
    'use strict';
    if (window.__termios)
        return;

    const LIMIT = 500;
    const TEXT_LIMIT = 4 * 1024 * 1024;
    const TYPE_LIMIT = 10000;

    // A page can shadow document.querySelectorAll, title, body and the rest
    // with named elements (<form name="querySelectorAll">), so the driver
    // keeps its own copies of the Document methods and getters.
    const DOC = Document.prototype;
    const getter = name => Object.getOwnPropertyDescriptor(DOC, name).get;
    const qsa = DOC.querySelectorAll, fromPoint = DOC.elementFromPoint, exec = DOC.execCommand;
    const docTitle = getter('title'), docBody = getter('body'), docRoot = getter('documentElement'),
        docActive = getter('activeElement'), docReady = getter('readyState');
    const all = selector => qsa.call(document, selector);
    const root = () => docRoot.call(document);
    const body = () => docBody.call(document);

    // Element references count from a random base for each document, so a
    // reference from an earlier page is reported as stale instead of
    // silently naming a different element.
    const base = 1000 + Math.floor(Math.random() * 900000) * 1000;
    const refs = [];
    const refIds = new Map();

    function clip(text, limit) {
        text = text == null ? '' : String(text);
        return text.length > (limit || LIMIT) ? text.slice(0, limit || LIMIT) + '…' : text;
    }

    function failure(code, message) {
        return {error: code, message: message};
    }

    function refOf(el) {
        let id = refIds.get(el);
        if (id === undefined) {
            refs.push(el);
            id = base + refs.length - 1;
            refIds.set(el, id);
        }
        return id;
    }

    function visible(el) {
        if (!el.isConnected)
            return false;
        const rect = el.getBoundingClientRect();
        const style = getComputedStyle(el);
        return rect.width > 0 && rect.height > 0 && style.visibility !== 'hidden' && style.display !== 'none' &&
            parseFloat(style.opacity || '1') > 0;
    }

    function box(el) {
        const rect = el.getBoundingClientRect();
        return {x: Math.round(rect.left + window.scrollX), y: Math.round(rect.top + window.scrollY),
            width: Math.round(rect.width), height: Math.round(rect.height)};
    }

    function describe(el) {
        const attributes = {};
        let count = 0;
        for (const attribute of Array.from(el.attributes || [])) {
            if (count++ >= 30)
                break;
            attributes[attribute.name] = clip(attribute.value);
        }
        const result = {
            ref: refOf(el),
            tag: el.tagName ? el.tagName.toLowerCase() : '#node',
            text: clip((el.innerText || el.textContent || '').trim()),
            attributes: attributes,
            box: box(el),
            visible: visible(el),
        };
        if ('value' in el && typeof el.value !== 'function')
            result.value = clip(el.value);
        if ('checked' in el)
            result.checked = !!el.checked;
        if ('disabled' in el)
            result.disabled = !!el.disabled;
        return result;
    }

    const TEXT_CANDIDATES = 'a,button,input,label,select,textarea,summary,option,[role],[onclick],' +
        'h1,h2,h3,h4,h5,h6,p,span,div,li,td,th,dt,dd,legend,figcaption';

    // target: {ref: N} | {selector: CSS} | {text: STRING}
    function resolve(target) {
        if (target.ref) {
            if (target.ref < base || target.ref >= base + refs.length)
                return 'stale';
            const el = refs[target.ref - base];
            return el && el.isConnected ? [el] : [];
        }
        if (target.text != null) {
            const wanted = String(target.text).trim();
            // textContent needs no layout, so it narrows the candidates before
            // innerText is read (compared without case or spacing, which CSS
            // can change).
            const fold = text => String(text || '').replace(/\s+/g, ' ').toLowerCase();
            const folded = fold(wanted);
            const candidates = Array.from(all(TEXT_CANDIDATES)).filter(el =>
                fold(el.textContent).includes(folded) || fold(el.value).includes(folded) ||
                fold(el.getAttribute('aria-label')).includes(folded));
            const label = el => ((el.innerText || el.value || el.getAttribute('aria-label') || '') + '').trim();
            let matches = candidates.filter(el => label(el) === wanted);
            if (matches.length === 0)
                matches = candidates.filter(el => label(el).includes(wanted));
            // The innermost matches: drop elements that contain another match.
            return matches.filter(el => !matches.some(other => other !== el && el.contains(other)));
        }
        try {
            return Array.from(all(target.selector));
        } catch (e) {
            return null;
        }
    }

    function stale(target) {
        return failure('stale-reference', '@' + target.ref + ' belongs to an earlier page; query again');
    }

    function one(target, needVisible) {
        const els = resolve(target);
        if (els === 'stale')
            return stale(target);
        if (els === null)
            return failure('bad-selector', 'not a valid CSS selector: ' + target.selector);
        if (els.length === 0)
            return failure('no-such-element', 'no element matches ' + JSON.stringify(target));
        const el = needVisible ? (els.find(visible) || els[0]) : els[0];
        if (needVisible && !visible(el)) {
            el.scrollIntoView({block: 'center', inline: 'center'});
            if (!visible(el))
                return failure('not-visible', 'the element is not visible');
        }
        return {element: el};
    }

    function mouse(el, type, x, y) {
        const options = {bubbles: true, cancelable: true, composed: true, clientX: x, clientY: y, button: 0,
            view: window};
        if (type.startsWith('pointer') && window.PointerEvent)
            el.dispatchEvent(new PointerEvent(type, Object.assign({pointerId: 1, isPrimary: true,
                pointerType: 'touch'}, options)));
        else
            el.dispatchEvent(new MouseEvent(type, options));
    }

    function activate(el) {
        if (el.disabled === true || el.getAttribute('aria-disabled') === 'true')
            return failure('disabled', 'the element is disabled');
        el.scrollIntoView({block: 'center', inline: 'center'});
        const rect = el.getBoundingClientRect();
        const x = rect.left + rect.width / 2, y = rect.top + rect.height / 2;
        // Another element on top would receive a real tap.
        const hit = fromPoint.call(document, x, y);
        const obscured = !!hit && hit !== el && !el.contains(hit);
        for (const type of ['pointerdown', 'mousedown', 'pointerup', 'mouseup'])
            mouse(el, type, x, y);
        if (typeof el.focus === 'function')
            el.focus();
        el.click();
        const result = describe(el);
        result.obscured = obscured;
        return result;
    }

    // Sets value through the prototype setter, so frameworks that track the
    // value property (React and others) see the change.
    function setValue(el, value) {
        const proto = el instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype :
            el instanceof HTMLSelectElement ? HTMLSelectElement.prototype : HTMLInputElement.prototype;
        const setter = Object.getOwnPropertyDescriptor(proto, 'value');
        if (setter && setter.set)
            setter.set.call(el, value);
        else
            el.value = value;
    }

    // Returns false when a listener cancelled the event.
    function key(el, info, type) {
        return el.dispatchEvent(new KeyboardEvent(type, {key: info.key, code: info.code, keyCode: info.keyCode,
            which: info.keyCode, bubbles: true, cancelable: true, composed: true}));
    }

    function submitFrom(el) {
        const form = el.form || (el.closest && el.closest('form'));
        if (!form)
            return false;
        if (typeof form.requestSubmit === 'function')
            form.requestSubmit();
        else
            form.submit();
        return true;
    }

    window.__termios = {
        query: function (target, limit) {
            const els = resolve(target);
            if (els === 'stale')
                return stale(target);
            if (els === null)
                return failure('bad-selector', 'not a valid CSS selector: ' + target.selector);
            return {count: els.length, elements: els.slice(0, limit || 50).map(describe)};
        },

        click: function (target) {
            const found = one(target, true);
            return found.error ? found : activate(found.element);
        },

        clickAt: function (x, y) {
            const el = fromPoint.call(document, x, y);
            if (!el)
                return failure('no-such-element', 'nothing at ' + x + ',' + y);
            for (const type of ['pointerdown', 'mousedown', 'pointerup', 'mouseup'])
                mouse(el, type, x, y);
            el.click();
            return describe(el);
        },

        type: function (target, text, submit) {
            const found = one(target, true);
            if (found.error)
                return found;
            const el = found.element;
            if (text.length > TYPE_LIMIT)
                return failure('too-long', 'type takes at most ' + TYPE_LIMIT + ' characters; use fill for more');
            el.focus();
            for (const ch of Array.from(text)) {
                const info = {key: ch, code: '', keyCode: ch.charCodeAt(0)};
                key(el, info, 'keydown');
                // insertText fires beforeinput and input like real typing.
                if (!exec.call(document, 'insertText', false, ch)) {
                    setValue(el, (el.value || '') + ch);
                    el.dispatchEvent(new InputEvent('input', {bubbles: true, data: ch, inputType: 'insertText'}));
                }
                key(el, info, 'keyup');
            }
            el.dispatchEvent(new Event('change', {bubbles: true}));
            const result = describe(el);
            if (submit)
                result.submitted = submitFrom(el);
            return result;
        },

        fill: function (target, value) {
            const found = one(target, false);
            if (found.error)
                return found;
            const el = found.element;
            if (el.isContentEditable) {
                el.textContent = value;
            } else if ('value' in el) {
                setValue(el, value);
            } else {
                return failure('not-editable', 'the element has no value');
            }
            el.dispatchEvent(new Event('input', {bubbles: true}));
            el.dispatchEvent(new Event('change', {bubbles: true}));
            return describe(el);
        },

        select: function (target, values) {
            const found = one(target, false);
            if (found.error)
                return found;
            const el = found.element;
            if (!(el instanceof HTMLSelectElement))
                return failure('not-a-select', 'the element is not a <select>');
            const matched = [];
            for (const option of Array.from(el.options)) {
                const pick = values.includes(option.value) || values.includes(option.label) ||
                    values.includes((option.text || '').trim());
                if (pick) {
                    matched.push(option.value);
                    if (!el.multiple) {
                        el.value = option.value;
                        break;
                    }
                }
                if (el.multiple)
                    option.selected = pick;
            }
            if (matched.length === 0)
                return failure('no-such-option', 'no option matches ' + JSON.stringify(values));
            el.dispatchEvent(new Event('input', {bubbles: true}));
            el.dispatchEvent(new Event('change', {bubbles: true}));
            const result = describe(el);
            result.selected = matched;
            return result;
        },

        scroll: function (target, dx, dy) {
            if (target) {
                const found = one(target, false);
                if (found.error)
                    return found;
                found.element.scrollIntoView({block: 'center', inline: 'center'});
            } else {
                window.scrollBy(dx || 0, dy || 0);
            }
            return {scrollX: Math.round(window.scrollX), scrollY: Math.round(window.scrollY),
                width: root().scrollWidth, height: root().scrollHeight};
        },

        // Only Enter in an input has a default action here (submitting its
        // form, unless a keydown listener cancelled it); other keys are
        // events only.
        press: function (info) {
            const el = docActive.call(document) || body();
            const allowed = key(el, info, 'keydown');
            if (info.key.length === 1)
                key(el, info, 'keypress');
            let submitted = false;
            if (allowed && info.key === 'Enter' && el && el.tagName === 'INPUT')
                submitted = submitFrom(el);
            key(el, info, 'keyup');
            return {target: el === body() ? 'body' : describe(el), submitted: submitted, cancelled: !allowed};
        },

        text: function (target) {
            let text;
            if (!target) {
                text = body() ? body().innerText : '';
            } else {
                const found = one(target, false);
                if (found.error)
                    return found;
                text = found.element.innerText || found.element.textContent || '';
            }
            return text.length > TEXT_LIMIT ? {text: text.slice(0, TEXT_LIMIT), truncated: true} : {text: text};
        },

        html: function (target) {
            let html;
            if (!target) {
                html = root().outerHTML;
            } else {
                const found = one(target, false);
                if (found.error)
                    return found;
                html = found.element.outerHTML;
            }
            return html.length > TEXT_LIMIT ? {html: html.slice(0, TEXT_LIMIT), truncated: true} : {html: html};
        },

        // Resolves once a visible element matches, or after timeoutMs.
        waitFor: function (target, timeoutMs) {
            return new Promise(function (resolveWait) {
                const started = Date.now();
                (function poll() {
                    const els = resolve(target);
                    if (els === 'stale')
                        return resolveWait(stale(target));
                    if (els === null)
                        return resolveWait(failure('bad-selector', 'not a valid CSS selector: ' + target.selector));
                    const el = els.find(visible);
                    if (el)
                        return resolveWait({element: describe(el), waited_ms: Date.now() - started});
                    if (Date.now() - started >= timeoutMs)
                        return resolveWait(failure('timeout', 'no visible element matched within ' + timeoutMs +
                            ' ms'));
                    setTimeout(poll, 100);
                })();
            });
        },

        state: function () {
            const element = root();
            return {readyState: docReady.call(document), url: location.href, title: docTitle.call(document),
                width: element ? element.scrollWidth : 0, height: element ? element.scrollHeight : 0,
                viewportWidth: window.innerWidth, viewportHeight: window.innerHeight};
        },

        rect: function (target) {
            const found = one(target, true);
            if (found.error)
                return found;
            // In view before measuring; the app clips the rectangle to the
            // view.
            found.element.scrollIntoView({block: 'center', inline: 'center'});
            const rect = found.element.getBoundingClientRect();
            return {x: rect.left, y: rect.top, width: rect.width, height: rect.height};
        },

        storage: function (clear) {
            const dump = function (store) {
                const result = {};
                try {
                    for (let i = 0; i < store.length && i < 200; i++) {
                        const name = store.key(i);
                        result[name] = clip(store.getItem(name), 2000);
                    }
                } catch (e) {
                }
                return result;
            };
            if (clear) {
                try { localStorage.clear(); } catch (e) {}
                try { sessionStorage.clear(); } catch (e) {}
            }
            let local = {}, session = {};
            try { local = dump(localStorage); } catch (e) {}
            try { session = dump(sessionStorage); } catch (e) {}
            return {origin: location.origin, local: local, session: session};
        },
    };
})();
