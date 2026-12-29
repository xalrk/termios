// Page-world instrumentation for `termios web`: reports console messages,
// uncaught errors and fetch/XMLHttpRequest traffic to the app. It runs in the
// page's own world because it has to wrap the page's console and network
// functions, so a page can also send fake reports; they are best-effort.
(function () {
    'use strict';
    if (window.__termiosPage)
        return;
    window.__termiosPage = true;
    const handler = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.termiosWeb;
    if (!handler)
        return;

    // Which document a message is from, and the host of the page it is in: a
    // message may arrive when the next page is already shown. A page that
    // comes back from the back-forward cache counts as a new document.
    let page = String(Math.random()).slice(2) + String(Math.random()).slice(2);
    window.addEventListener('pageshow', function (e) {
        if (e.persisted)
            page = String(Math.random()).slice(2) + String(Math.random()).slice(2);
    });
    let host = location.hostname;
    try {
        const above = location.ancestorOrigins;
        if (above && above.length > 0)
            host = above[above.length - 1] === 'null' ? '' : new URL(above[above.length - 1]).hostname;
    } catch (e) {
        host = '';
    }

    function post(message) {
        try {
            message.page = page;
            message.host = host;
            handler.postMessage(message);
        } catch (e) {
        }
    }

    // Large objects are not stringified in full: the replacer gives up once
    // the output would pass the 8 KiB that is kept anyway.
    function stringify(value) {
        let budget = 8192;
        try {
            return JSON.stringify(value, function (key, item) {
                budget -= String(key).length + (typeof item === 'string' ? item.length : 8);
                if (budget < 0)
                    throw new Error('too large');
                return item;
            });
        } catch (e) {
            try {
                return String(value);
            } catch (e2) {
                return '[object]';
            }
        }
    }

    function text(args) {
        return Array.prototype.map.call(args, function (a) {
            return typeof a === 'string' ? a.slice(0, 8192) : stringify(a);
        }).join(' ').slice(0, 8192);
    }

    // Never throws, so the wrappers below behave like the originals for URLs
    // they cannot resolve.
    function absolute(url) {
        try {
            return new URL(url, document.baseURI).href;
        } catch (e) {
            return String(url);
        }
    }

    ['log', 'info', 'warn', 'error', 'debug'].forEach(function (level) {
        const original = console[level];
        console[level] = function () {
            post({kind: 'console', level: level, message: text(arguments)});
            return original.apply(console, arguments);
        };
    });
    window.addEventListener('error', function (e) {
        post({kind: 'console', level: 'uncaught',
            message: (e.message + (e.filename ? ' at ' + e.filename + ':' + e.lineno + ':' + e.colno : '')).slice(0, 8192)});
    });
    window.addEventListener('unhandledrejection', function (e) {
        post({kind: 'console', level: 'unhandledrejection',
            message: String(e.reason && e.reason.stack ? e.reason.stack : e.reason).slice(0, 8192)});
    });

    let next = 0;
    function begin(type, method, url) {
        const id = 'r' + (++next) + '-' + Math.random().toString(36).slice(2, 8);
        post({kind: 'request', id: id, type: type, method: String(method || 'GET').toUpperCase(),
            url: String(url).slice(0, 2048)});
        return id;
    }
    function end(id, status, error) {
        post({kind: 'response', id: id, status: status || 0, error: error ? String(error).slice(0, 500) : null});
    }

    if (window.fetch) {
        const originalFetch = window.fetch;
        window.fetch = function (input, init) {
            let id = null;
            try {
                const url = typeof input === 'string' ? input : (input && input.url) || String(input);
                const method = (init && init.method) || (input && input.method) || 'GET';
                id = begin('fetch', method, absolute(url));
            } catch (e) {
            }
            if (id === null)
                return originalFetch.apply(this, arguments);
            return originalFetch.apply(this, arguments).then(function (response) {
                end(id, response.status, null);
                return response;
            }, function (error) {
                end(id, 0, error);
                throw error;
            });
        };
    }

    if (window.XMLHttpRequest) {
        const open = XMLHttpRequest.prototype.open;
        const send = XMLHttpRequest.prototype.send;
        XMLHttpRequest.prototype.open = function (method, url) {
            try {
                this.__termios = {method: String(method), url: absolute(url)};
            } catch (e) {
            }
            return open.apply(this, arguments);
        };
        XMLHttpRequest.prototype.send = function () {
            const info = this.__termios;
            if (info) {
                const id = begin('xhr', info.method, info.url);
                this.addEventListener('loadend', function () {
                    end(id, this.status, this.status === 0 ? 'network error or aborted' : null);
                });
            }
            return send.apply(this, arguments);
        };
    }

    // Other subresources (images, scripts, styles) from resource timing.
    if (window.PerformanceObserver) {
        try {
            new PerformanceObserver(function (list) {
                list.getEntries().forEach(function (entry) {
                    if (entry.initiatorType === 'fetch' || entry.initiatorType === 'xmlhttprequest')
                        return;
                    post({kind: 'resource', type: entry.initiatorType, url: String(entry.name).slice(0, 2048),
                        duration_ms: Math.round(entry.duration), size: entry.transferSize || 0,
                        status: entry.responseStatus || 0});
                });
            }).observe({type: 'resource', buffered: true});
        } catch (e) {
        }
    }
})();
