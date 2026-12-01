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

    function post(message) {
        try {
            handler.postMessage(message);
        } catch (e) {
        }
    }

    function text(args) {
        return Array.prototype.map.call(args, function (a) {
            if (typeof a === 'string')
                return a;
            try {
                return JSON.stringify(a);
            } catch (e) {
                return String(a);
            }
        }).join(' ').slice(0, 8192);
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
            const url = typeof input === 'string' ? input : (input && input.url) || String(input);
            const method = (init && init.method) || (input && input.method) || 'GET';
            const id = begin('fetch', method, new URL(url, location.href).href);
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
            this.__termios = {method: method, url: new URL(url, location.href).href};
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
