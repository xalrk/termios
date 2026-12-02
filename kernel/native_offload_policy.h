// Adapted from OpenMinis 72dd6aaa. Header-only so Meson and Xcode use the
// same policy without adding a platform-specific compilation unit.
#ifndef NATIVE_OFFLOAD_POLICY_H
#define NATIVE_OFFLOAD_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool native_offload_name_is_generic(const char *name) {
    return name != NULL && (!strcmp(name, "ffmpeg") || !strcmp(name, "ffprobe"));
}

// Do not replace arbitrary user binaries by basename. Exact paths only:
// relative paths, dot components and duplicate slashes safely fall through.
// Apple-only synthetic commands retain their existing path behaviour.
static inline bool native_offload_path_allowed(const char *name, const char *path) {
    if (name == NULL || path == NULL)
        return false;
    if (!native_offload_name_is_generic(name))
        return true;
    const char *const dirs[] = {"/bin/", "/usr/bin/", "/usr/local/bin/"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
        size_t n = strlen(dirs[i]);
        if (strlen(path) == n + strlen(name) && !strncmp(path, dirs[i], n) &&
                !strcmp(path + n, name))
            return true;
    }
    return false;
}

// Packed, double-NUL-terminated exec environment. Keep upstream's override
// for compatibility, and expose the neutral NO_OFFLOAD spelling as well.
static inline bool native_offload_env_disabled(const char *name, const char *envp) {
    if (!native_offload_name_is_generic(name) || envp == NULL)
        return false;
    for (const char *p = envp; *p; p += strlen(p) + 1)
        if (!strcmp(p, "MINIS_NO_FFMPEG_OFFLOAD=1") || !strcmp(p, "NO_OFFLOAD=1"))
            return true;
    return false;
}

// --- Guest paths handed to native programs ---
//
// A native program runs on the host with the app's rights and opens the
// paths in its arguments itself, following host links and "..". Every
// argument that is a guest path is therefore resolved by the guest walk and
// then by a host walk that follows no link (native_offload_host_path in
// native_offload.c); these are the pure rules around that walk.

enum native_arg_kind {
    NATIVE_ARG_KEEP,     // nothing to resolve: passed as it is (an option, a URL)
    NATIVE_ARG_WORD,     // one name, no "/": a file in the working directory if there is one, else text
    NATIVE_ARG_ABSOLUTE, // a guest path from the root
    NATIVE_ARG_RELATIVE, // a guest path from the working directory
    NATIVE_ARG_REFUSE,   // names a place no guest path can (file://host/...)
};

// A value with no "/" that is not "." or "..": text, or at most one name.
static inline bool native_offload_is_word(const char *s) {
    return strchr(s, '/') == NULL && strcmp(s, ".") != 0 && strcmp(s, "..") != 0;
}

static inline bool native_offload_starts(const char *s, const char *prefix) {
    for (; *prefix; s++, prefix++)
        if ((*s | 0x20) != (*prefix | 0x20) || *s == '\0')
            return false;
    return true;
}

// Where the path in an argument starts, and what kind it is. *prefix is the
// length of the text kept as it is before it: "--out=" or "-k=" (the value
// is classified the same way), "-o" before an absolute path glued to a short
// option, "file:", "file://" or "file://localhost" before a file URL's path.
// Other URLs and options without a path are kept whole.
static inline enum native_arg_kind native_offload_split_arg(const char *arg, size_t *prefix) {
    *prefix = 0;
    if (arg == NULL || arg[0] == '\0')
        return NATIVE_ARG_KEEP;
    if (arg[0] == '-') {
        const char *eq = strchr(arg, '=');
        if (eq != NULL) {
            size_t inner;
            enum native_arg_kind kind = native_offload_split_arg(eq + 1, &inner);
            *prefix = (size_t) (eq + 1 - arg) + inner;
            return kind;
        }
        // -X<value>: a value that could be a path ("/" in it, or "." or
        // "..") is treated as the value of --k=v; -v, -vvv and -o4 stay.
        if (arg[1] != '-') {
            size_t i = 1;
            while ((arg[i] >= 'a' && arg[i] <= 'z') || (arg[i] >= 'A' && arg[i] <= 'Z'))
                i++;
            if (i > 1 && arg[i] != '\0' && !native_offload_is_word(arg + i)) {
                size_t inner;
                enum native_arg_kind kind = native_offload_split_arg(arg + i, &inner);
                *prefix = i + inner;
                return kind;
            }
        }
        return NATIVE_ARG_KEEP;
    }
    if (native_offload_starts(arg, "file:")) {
        const char *rest = arg + 5;
        if (rest[0] == '/' && rest[1] == '/') {
            if (native_offload_starts(rest + 2, "localhost/"))
                rest += 2 + 9;
            else if (rest[2] == '/')
                rest += 2;
            else
                return NATIVE_ARG_REFUSE;
        }
        *prefix = (size_t) (rest - arg);
        if (rest[0] == '\0')
            return NATIVE_ARG_REFUSE;
        return rest[0] == '/' ? NATIVE_ARG_ABSOLUTE : NATIVE_ARG_RELATIVE;
    }
    // scheme://... (RFC 3986 scheme characters) is another kind of URL.
    const char *colon = strstr(arg, "://");
    if (colon != NULL && colon > arg) {
        const char *c = arg;
        bool scheme = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z');
        for (c++; scheme && c < colon; c++)
            scheme = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
                *c == '+' || *c == '-' || *c == '.';
        if (scheme)
            return NATIVE_ARG_KEEP;
    }
    if (native_offload_is_word(arg))
        return NATIVE_ARG_WORD;
    return arg[0] == '/' ? NATIVE_ARG_ABSOLUTE : NATIVE_ARG_RELATIVE;
}

// Whether a path has a ".." component.
static inline bool native_offload_has_dot_dot(const char *path) {
    for (const char *p = path; (p = strstr(p, "..")) != NULL; p += 2)
        if ((p == path || p[-1] == '/') && (p[2] == '\0' || p[2] == '/'))
            return true;
    return false;
}

// What a program gets, once a path is resolved (error is 0 or the
// resolver's negative errno): its host path when it resolves. Only a word
// (no "/") that names nothing may stay text: an option value such as "4"
// or a pattern. Anything else with a "/" that does not resolve inside the
// guest's tree refuses the run: programs such as ffmpeg take paths apart
// inside strings ("movie=../x", "concat:/x", "subtitles=/x").
enum native_arg_action { NATIVE_ARG_PASS, NATIVE_ARG_HOST_PATH, NATIVE_ARG_REFUSE_RUN };

static inline enum native_arg_action native_offload_path_action(enum native_arg_kind kind, int error) {
    if (error == 0)
        return NATIVE_ARG_HOST_PATH;
    return kind == NATIVE_ARG_WORD ? NATIVE_ARG_PASS : NATIVE_ARG_REFUSE_RUN;
}

// --- Programs that declare their path arguments (struct native_path_args) ---

// Whether argv[i] is a declared path: at a declared position (from 1, or
// negative from the end), the argument after a declared option, or the text
// after "=" of a declared "--name". *prefix is the length of "--name=".
static inline bool native_offload_arg_declared(const char *const *options, const int *positions,
        unsigned position_count, int argc, const char *const *argv, int i, size_t *prefix) {
    *prefix = 0;
    for (unsigned k = 0; k < position_count; k++) {
        int at = positions[k] > 0 ? positions[k] : argc + positions[k];
        if (positions[k] != 0 && at == i)
            return true;
    }
    for (const char *const *o = options; o != NULL && *o != NULL; o++) {
        if (i > 1 && strcmp(argv[i - 1], *o) == 0)
            return true;
        size_t n = strlen(*o);
        if (n > 2 && (*o)[0] == '-' && (*o)[1] == '-' && strncmp(argv[i], *o, n) == 0 && argv[i][n] == '=') {
            *prefix = n + 1;
            return true;
        }
    }
    return false;
}

// Characters around which programs such as ffmpeg take a string apart.
static inline bool native_offload_text_separator(char c) {
    return c != '\0' && strchr("=:,;'\"[]()|<> \t\\@", c) != NULL;
}

// Calls fn(token, length, data) for each piece of text between separators
// (native_offload_text_separator), stopping when it returns false. Returns
// whether every call returned true.
static inline bool native_offload_text_tokens(const char *text,
        bool (*fn)(const char *token, size_t length, void *data), void *data) {
    size_t start = 0;
    for (size_t k = 0;; k++) {
        char c = text[k];
        if (c == '\0' || native_offload_text_separator(c)) {
            if (k > start && !fn(text + start, k - start, data))
                return false;
            start = k + 1;
        }
        if (c == '\0')
            return true;
    }
}

// --- URLs in arguments and the device-service network policy ---
//
// A native program opens its own sockets, outside the guest socket layer and
// its policy (fs/net_policy.h). Until the device-services switch is on, an
// argument may not hold a URL that names the phone itself (loopback, the
// unspecified address, "localhost"), a link-local address, an address in a
// loopback VPN subnet, or a device-service port on any host. A host name
// that resolves to the phone is not caught here.
#include "fs/net_policy.h"
#include <arpa/inet.h>

// Checks the URL whose "://" starts at colon (scheme before it).
// locals: the phone's interface addresses (n of them); a literal host equal
// to one of them is the phone too.
static inline bool native_offload_url_refused(const char *colon, const struct net_policy_addr *locals, size_t n_locals) {
    const char *host = colon + 3;
    const char *end = host;
    while (*end != '\0' && strchr("/?#|,;\"'\\<>", *end) == NULL)
        end++;
    // userinfo@ is part of the authority: take what follows the last '@'
    // before the end of the authority.
    for (const char *p = host; p < end; p++)
        if (*p == '@')
            host = p + 1;
    char authority[300];
    size_t length = (size_t) (end - host);
    if (length >= sizeof(authority))
        return true; // no host of that length is needed
    memcpy(authority, host, length);
    authority[length] = '\0';
    char *name = authority, *port = NULL;
    if (name[0] == '[') {
        char *close = strchr(name, ']');
        if (close == NULL)
            return true;
        *close = '\0';
        name++;
        if (close[1] == ':')
            port = close + 2;
        char *zone = strchr(name, '%');
        if (zone != NULL)
            *zone = '\0';
    } else {
        port = strrchr(name, ':');
        if (port != NULL)
            *port++ = '\0';
    }
    if (port != NULL && *port != '\0') {
        // As programs read it (atoi: spaces, a sign, digits, anything after),
        // and as the socket layer keeps it (the low 16 bits, so 127614 and
        // -3458 are 62078 too).
        const char *d = port;
        while (*d == ' ' || *d == '\t' || *d == '\n' || *d == '\r' || *d == '\v' || *d == '\f')
            d++;
        bool negative = *d == '-';
        if (*d == '+' || *d == '-')
            d++;
        uint64_t value = 0;
        for (; *d >= '0' && *d <= '9'; d++)
            value = value * 10 + (uint64_t) (*d - '0');
        uint16_t low = (uint16_t) (negative ? 0 - value : value);
        if (net_policy_device_port(low))
            return true;
    }
    for (char *c = name; *c; c++)
        if (*c >= 'A' && *c <= 'Z')
            *c = (char) (*c - 'A' + 'a');
    size_t n = strlen(name);
    while (n > 0 && name[n - 1] == '.')
        name[--n] = '\0';
    if (!strcmp(name, "localhost") || !strcmp(name, "ip6-localhost") ||
            (n > 10 && !strcmp(name + n - 10, ".localhost")))
        return true;
    // inet_aton, as resolvers do, also takes "127.1" and "0x7f000001".
    struct net_policy_addr addr = {0};
    struct in_addr v4;
    if (inet_aton(name, &v4) == 1) {
        addr.family = AF_INET;
        memcpy(addr.bytes, &v4, 4);
    } else if (inet_pton(AF_INET6, name, addr.bytes) == 1)
        addr.family = AF_INET6;
    else
        return false;
    addr = net_policy_normalize(addr);
    if (net_policy_self(&addr) || net_policy_link_local(&addr) || net_policy_vpn_subnet(&addr) >= 0)
        return true;
    for (size_t i = 0; i < n_locals; i++) {
        struct net_policy_addr local = net_policy_normalize(locals[i]);
        if (net_policy_same(&addr, &local))
            return true;
    }
    return false;
}

// Whether any URL in an argument names a device-service destination.
static inline bool native_offload_arg_names_device(const char *arg, const struct net_policy_addr *locals,
        size_t n_locals) {
    for (const char *p = arg; (p = strstr(p, "://")) != NULL; p += 3)
        if (p > arg && native_offload_url_refused(p, locals, n_locals))
            return true;
    return false;
}

// No "/" at the start of the text or after a separator, and no ".."
// between separators or slashes.
static inline bool native_offload_text_parts_allowed(const char *text) {
    size_t start = 0;
    for (size_t k = 0;; k++) {
        char c = text[k];
        if (c == '/' && (k == 0 || native_offload_text_separator(text[k - 1])))
            return false;
        if (c == '\0' || c == '/' || native_offload_text_separator(c)) {
            if (k - start == 2 && text[start] == '.' && text[start + 1] == '.')
                return false;
            start = k + 1;
        }
        if (c == '\0')
            return true;
    }
}

// Whether an argument that is not a declared path may reach the program as
// text: not an absolute path (also glued to a short option, or after a
// separator, as in "movie=/x" or "concat:/x"), not a file: URL, and no ".."
// component anywhere. Other URLs, "30000/1001" and "scale=iw/2:ih/2" are text.
static inline bool native_offload_text_allowed(const char *arg) {
    size_t prefix;
    enum native_arg_kind kind = native_offload_split_arg(arg, &prefix);
    if (kind == NATIVE_ARG_ABSOLUTE || kind == NATIVE_ARG_REFUSE)
        return false;
    if (native_offload_starts(arg, "file:"))
        return false;
    if (kind == NATIVE_ARG_KEEP && arg[0] != '-')
        return true; // scheme://...
    // The whole text, and the value glued to an option ("-o../x").
    return native_offload_text_parts_allowed(arg) &&
        (prefix == 0 || native_offload_text_parts_allowed(arg + prefix));
}

// Splits an absolute guest path into its directory and last name. False for
// a path whose last name is empty, "." or "..", or a directory too long.
static inline bool native_offload_split_leaf(const char *path, char *parent, size_t size, const char **leaf) {
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    if (slash == NULL)
        return false;
    const char *name = slash + 1;
    if (name[0] == '\0' || !strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    size_t length = slash == path ? 1 : (size_t) (slash - path);
    if (length >= size)
        return false;
    memcpy(parent, path, length);
    parent[length] = '\0';
    *leaf = name;
    return true;
}

// dir + "/" + leaf into out. False when it does not fit.
static inline bool native_offload_join(char *out, size_t size, const char *dir, const char *leaf) {
    size_t d = strlen(dir), l = strlen(leaf);
    bool slash = d == 0 || dir[d - 1] != '/';
    if (d + slash + l + 1 > size)
        return false;
    memmove(out, dir, d);
    if (slash)
        out[d++] = '/';
    memcpy(out + d, leaf, l + 1);
    return true;
}
#endif
