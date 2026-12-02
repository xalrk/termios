// Portable C for termios jit-exec; see GuestJitCore.h. Compiled into the app
// and, unchanged, into tools/wasm-lane/tests/native/core_test.c.

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include "GuestJitCore.h"

// --- TLP1 container ---

bool jit_pack_parse(const uint8_t *data, size_t length, size_t *header_offset, size_t *header_length,
        size_t *region_offset) {
    if (data == NULL || length < 8 || memcmp(data, "TLP1", 4) != 0)
        return false;
    uint32_t n = (uint32_t) data[4] | (uint32_t) data[5] << 8 | (uint32_t) data[6] << 16 | (uint32_t) data[7] << 24;
    if (n > length - 8)
        return false;
    *header_offset = 8;
    *header_length = n;
    *region_offset = 8 + (size_t) n;
    return true;
}

bool jit_pack_blob_ok(uint64_t offset, uint64_t length, size_t region_length) {
    return offset <= region_length && length <= region_length - offset;
}

void jit_pack_prefix(uint8_t prefix[8], uint32_t header_length) {
    memcpy(prefix, "TLP1", 4);
    for (int i = 0; i < 4; i++)
        prefix[4 + i] = (uint8_t) (header_length >> (8 * i));
}

// --- URL scheme ---

const char jit_csp[] =
    "default-src 'none'; script-src 'self' blob: 'wasm-unsafe-eval'; worker-src blob:; connect-src 'self'; "
    "style-src 'none'; img-src 'none'; font-src 'none'; media-src 'none'; object-src 'none'; "
    "frame-src 'none'; manifest-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

static bool name_ok(const char *name, size_t length, const char *allowed_extra) {
    if (length == 0 || length > 64)
        return false;
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || strchr(allowed_extra, c) != NULL;
        if (!ok || c == '\0')
            return false;
    }
    return true;
}

static bool copy_out(const char *text, char *file, size_t file_size) {
    size_t n = strlen(text);
    if (n + 1 > file_size)
        return false;
    memcpy(file, text, n + 1);
    return true;
}

enum jit_resource jit_scheme_resolve(const char *path, char *file, size_t file_size, const char **mime) {
    *mime = NULL;
    if (path == NULL || path[0] != '/')
        return JIT_RESOURCE_NONE;
    path++;
    if (strcmp(path, "runner.html") == 0) {
        *mime = "text/html; charset=utf-8";
        return copy_out(path, file, file_size) ? JIT_RESOURCE_FILE : JIT_RESOURCE_NONE;
    }
    const char *slash = strchr(path, '/');
    if (slash == NULL || strchr(slash + 1, '/') != NULL)
        return JIT_RESOURCE_NONE;
    size_t dir = (size_t) (slash - path);
    const char *name = slash + 1;
    size_t length = strlen(name);
    if ((dir == 4 && strncmp(path, "lane", 4) == 0) || (dir == 8 && strncmp(path, "adapters", 8) == 0)) {
        if (length < 4 || strcmp(name + length - 3, ".js") != 0 || !name_ok(name, length - 3, "_-"))
            return JIT_RESOURCE_NONE;
        *mime = "text/javascript; charset=utf-8";
        return copy_out(path, file, file_size) ? JIT_RESOURCE_FILE : JIT_RESOURCE_NONE;
    }
    if (dir == 4 && strncmp(path, "jobs", 4) == 0) {
        if (length < 6 || strcmp(name + length - 5, ".pack") != 0 || !name_ok(name, length - 5, "abcdef"))
            return JIT_RESOURCE_NONE;
        for (size_t i = 0; i < length - 5; i++)
            if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f')))
                return JIT_RESOURCE_NONE;
        *mime = "application/octet-stream";
        return copy_out(name, file, file_size) ? JIT_RESOURCE_PACK : JIT_RESOURCE_NONE;
    }
    return JIT_RESOURCE_NONE;
}

bool jit_pack_slot_arm(struct jit_pack_slot *slot, const char *name) {
    jit_pack_slot_clear(slot);
    if (name == NULL || strlen(name) >= sizeof(slot->name))
        return false;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->armed = true;
    return true;
}

bool jit_pack_slot_take(struct jit_pack_slot *slot, const char *name) {
    if (!slot->armed || name == NULL || strcmp(slot->name, name) != 0)
        return false;
    jit_pack_slot_clear(slot);
    return true;
}

void jit_pack_slot_clear(struct jit_pack_slot *slot) {
    memset(slot, 0, sizeof(*slot));
}

bool jit_budget_output(struct jit_budget *budget, uint64_t bytes) {
    if (bytes > JIT_MAX_OUTPUT || budget->output > JIT_MAX_OUTPUT - bytes) {
        budget->output = JIT_MAX_OUTPUT + 1;
        return false;
    }
    budget->output += bytes;
    return true;
}

bool jit_budget_need(struct jit_budget *budget) {
    if (budget->needs >= JIT_MAX_NEEDS)
        return false;
    budget->needs++;
    return true;
}

static int compare_ids(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b;
    return x < y ? -1 : x > y;
}

void jit_caller_key(uint32_t uid, uint32_t gid, const uint32_t *groups, size_t count, char *out, size_t size) {
    uint32_t sorted[64];
    if (count > 64)
        count = 64;
    if (count > 0)
        memcpy(sorted, groups, count * sizeof(*sorted));
    qsort(sorted, count, sizeof(*sorted), compare_ids);
    size_t used = (size_t) snprintf(out, size, "%u:%u:", uid, gid);
    for (size_t i = 0; i < count && used < size; i++) {
        if (i > 0 && sorted[i] == sorted[i - 1])
            continue;
        used += (size_t) snprintf(out + used, size - used, "%u,", sorted[i]);
    }
}

bool jit_valid_id(const char *id) {
    if (id == NULL)
        return false;
    size_t n = strlen(id);
    if (n == 0 || n > 64)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool jit_valid_path(const char *path) {
    if (path == NULL || path[0] != '/' || strlen(path) >= 4096)
        return false;
    if (strcmp(path, "/") == 0)
        return true;
    const char *p = path + 1;
    while (true) {
        const char *end = strchr(p, '/');
        size_t n = end != NULL ? (size_t) (end - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        if (end == NULL)
            return true;
        p = end + 1;
    }
}

// --- Policy ---

static bool ends_with(const char *text, const char *suffix) {
    size_t n = strlen(text), m = strlen(suffix);
    return n >= m && memcmp(text + n - m, suffix, m) == 0;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

bool jit_policy_named(const char *name, enum jit_policy *policy) {
    if (name != NULL && strcmp(name, "tsc") == 0) {
        *policy = JIT_POLICY_TSC;
        return true;
    }
    if (name != NULL && strcmp(name, "esbuild") == 0) {
        *policy = JIT_POLICY_ESBUILD;
        return true;
    }
    return false;
}

// The same rules as tsc_policy and esbuild_policy in termios_jit.py.
bool jit_policy_supply(enum jit_policy policy, const char *path, uint64_t size) {
    const char *name = base_name(path);
    bool in_node_modules = strstr(path, "/node_modules/") != NULL;
    if (policy == JIT_POLICY_TSC) {
        if (in_node_modules)
            return strcmp(name, "package.json") == 0 || ends_with(name, ".d.ts") || ends_with(name, ".d.mts") ||
                    ends_with(name, ".d.cts");
        if (ends_with(name, ".ts") || ends_with(name, ".tsx") || ends_with(name, ".mts") || ends_with(name, ".cts"))
            return true;
        return ends_with(name, ".json") && size <= (1u << 20);
    }
    if (in_node_modules)
        return strcmp(name, "package.json") == 0;
    return size <= JIT_MAX_FILE;
}

// --- Manifest ---

static const char *const skip_dirs[] = {".git", ".hg", ".svn"};

void jit_manifest_init(struct jit_manifest *manifest, enum jit_policy policy) {
    memset(manifest, 0, sizeof(*manifest));
    manifest->policy = policy;
}

void jit_manifest_free(struct jit_manifest *manifest) {
    for (size_t i = 0; i < manifest->count; i++) {
        free(manifest->entries[i].path);
        free(manifest->entries[i].link);
    }
    free(manifest->entries);
    for (size_t i = 0; i < manifest->root_count; i++)
        free(manifest->roots[i]);
    free(manifest->roots);
    free(manifest->slots);
    memset(manifest, 0, sizeof(*manifest));
}

static void set_error(struct jit_manifest *manifest, int error, const char *path) {
    if (manifest->error != 0)
        return;
    manifest->error = error;
    snprintf(manifest->error_path, sizeof(manifest->error_path), "%s", path != NULL ? path : "");
}

static size_t path_hash(const char *path) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *) path; *p; p++)
        h = (h ^ *p) * 1099511628211ull;
    return (size_t) h;
}

// Rebuilds the index with room for at least twice the entries.
static bool reindex(struct jit_manifest *manifest, size_t want) {
    size_t slots = 1024;
    while (slots < want * 2)
        slots *= 2;
    size_t *table = calloc(slots, sizeof(*table));
    if (table == NULL)
        return false;
    for (size_t i = 0; i < manifest->count; i++) {
        size_t at = path_hash(manifest->entries[i].path) & (slots - 1);
        while (table[at] != 0)
            at = (at + 1) & (slots - 1);
        table[at] = i + 1;
    }
    free(manifest->slots);
    manifest->slots = table;
    manifest->slot_count = slots;
    return true;
}

struct jit_entry *jit_manifest_find(struct jit_manifest *manifest, const char *path) {
    if (manifest->slot_count == 0)
        return NULL;
    size_t at = path_hash(path) & (manifest->slot_count - 1);
    while (manifest->slots[at] != 0) {
        struct jit_entry *entry = &manifest->entries[manifest->slots[at] - 1];
        if (strcmp(entry->path, path) == 0)
            return entry;
        at = (at + 1) & (manifest->slot_count - 1);
    }
    return NULL;
}

// Adds or replaces the entry for path (a later entry for the same path wins,
// as with the Python dictionary).
static struct jit_entry *put_entry(struct jit_manifest *manifest, const char *path, enum jit_kind kind) {
    struct jit_entry *entry = jit_manifest_find(manifest, path);
    if (entry != NULL) {
        free(entry->link);
        char *keep = entry->path;
        memset(entry, 0, sizeof(*entry));
        entry->path = keep;
        entry->kind = kind;
        return entry;
    }
    if (manifest->count >= JIT_MAX_ENTRIES + 1) {
        set_error(manifest, JIT_ERROR_TOO_MANY, path);
        return NULL;
    }
    if (manifest->count == manifest->capacity) {
        size_t capacity = manifest->capacity ? manifest->capacity * 2 : 256;
        struct jit_entry *grown = realloc(manifest->entries, capacity * sizeof(*grown));
        if (grown == NULL) {
            set_error(manifest, JIT_ERROR_MEMORY, path);
            return NULL;
        }
        manifest->entries = grown;
        manifest->capacity = capacity;
    }
    entry = &manifest->entries[manifest->count];
    memset(entry, 0, sizeof(*entry));
    entry->path = strdup(path);
    if (entry->path == NULL) {
        set_error(manifest, JIT_ERROR_MEMORY, path);
        return NULL;
    }
    entry->kind = kind;
    manifest->count++;
    if (manifest->count * 2 > manifest->slot_count) {
        if (!reindex(manifest, manifest->count)) {
            set_error(manifest, JIT_ERROR_MEMORY, path);
            return NULL;
        }
    } else {
        size_t at = path_hash(path) & (manifest->slot_count - 1);
        while (manifest->slots[at] != 0)
            at = (at + 1) & (manifest->slot_count - 1);
        manifest->slots[at] = manifest->count;
    }
    return entry;
}

static bool supply_entry(struct jit_manifest *manifest, const struct jit_fs_ops *ops, struct jit_entry *entry,
        uint64_t limit) {
    if (entry == NULL || entry->kind != JIT_FILE || entry->hashed)
        return false;
    char *path = entry->path;
    // stat follows links, as os.stat does; the entry is a regular file here.
    struct jit_stat stat;
    if (ops->lstat(ops->context, path, &stat) != 0 || stat.kind != JIT_FILE)
        return false;
    if (stat.size > limit || manifest->supplied + stat.size > JIT_MAX_SUPPLIED) {
        set_error(manifest, JIT_ERROR_TOO_LARGE, path);
        return false;
    }
    char hex[65];
    bool cached = ops->cached_hash != NULL && ops->cached_hash(ops->context, path, &stat, hex);
    if (!cached) {
        uint8_t *data = NULL;
        size_t length = 0;
        if (ops->read(ops->context, path, (size_t) limit, &data, &length) != 0)
            return false;
        if (length != stat.size) {
            free(data);
            set_error(manifest, JIT_ERROR_CHANGED, path);
            return false;
        }
        ops->sha256(ops->context, data, length, hex);
        free(data);
        if (ops->store_hash != NULL)
            ops->store_hash(ops->context, path, &stat, hex);
    }
    memcpy(entry->hash, hex, 65);
    entry->hashed = true;
    entry->size = stat.size;
    manifest->supplied += stat.size;
    return true;
}

bool jit_manifest_supply(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *path) {
    return supply_entry(manifest, ops, jit_manifest_find(manifest, path), JIT_MAX_FILE);
}

static char *join(const char *directory, const char *name) {
    size_t a = strlen(directory), b = strlen(name);
    bool root = a == 1 && directory[0] == '/';
    char *out = malloc(a + b + 2);
    if (out == NULL)
        return NULL;
    memcpy(out, directory, a);
    size_t at = a;
    if (!root)
        out[at++] = '/';
    memcpy(out + at, name, b + 1);
    return out;
}

static bool add_one(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *path,
        const struct jit_stat *stat, bool supply, uint64_t limit) {
    if (stat->kind == JIT_LINK) {
        char target[4096];
        long n = ops->readlink(ops->context, path, target, sizeof(target));
        if (n < 0)
            return false;
        struct jit_entry *entry = put_entry(manifest, path, JIT_LINK);
        if (entry == NULL)
            return false;
        entry->link = strdup(target);
        return entry->link != NULL;
    }
    if (stat->kind == JIT_DIR)
        return put_entry(manifest, path, JIT_DIR) != NULL;
    struct jit_entry *entry = put_entry(manifest, path, JIT_FILE);
    if (entry == NULL)
        return false;
    entry->size = stat->size;
    entry->mode = stat->mode & 0777;
    if (supply)
        supply_entry(manifest, ops, entry, limit);
    return manifest->error == 0;
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(char *const *) a, *(char *const *) b);
}

static void free_names(char **names, size_t count) {
    for (size_t i = 0; i < count; i++)
        free(names[i]);
    free(names);
}

static bool add_root(struct jit_manifest *manifest, const char *path) {
    char **grown = realloc(manifest->roots, (manifest->root_count + 1) * sizeof(*grown));
    if (grown == NULL)
        return false;
    manifest->roots = grown;
    manifest->roots[manifest->root_count] = strdup(path);
    return manifest->roots[manifest->root_count++] != NULL;
}

// Depth first with an explicit stack, like FileSet._walk.
static void walk(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *top) {
    if (put_entry(manifest, top, JIT_DIR) == NULL)
        return;
    size_t depth = 0, capacity = 16;
    char **stack = malloc(capacity * sizeof(*stack));
    if (stack == NULL || (stack[depth++] = strdup(top)) == NULL) {
        free(stack);
        set_error(manifest, JIT_ERROR_MEMORY, top);
        return;
    }
    while (depth > 0 && manifest->error == 0) {
        char *directory = stack[--depth];
        char **names = NULL;
        size_t count = 0;
        if (ops->list(ops->context, directory, &names, &count) == 0) {
            qsort(names, count, sizeof(*names), compare_names);
            for (size_t i = 0; i < count && manifest->error == 0; i++) {
                char *full = join(directory, names[i]);
                if (full == NULL) {
                    set_error(manifest, JIT_ERROR_MEMORY, directory);
                    break;
                }
                struct jit_stat stat;
                if (ops->lstat(ops->context, full, &stat) == 0 && !stat.other) {
                    if (stat.kind == JIT_DIR) {
                        bool skip = false;
                        for (size_t s = 0; s < sizeof(skip_dirs) / sizeof(skip_dirs[0]); s++)
                            skip = skip || strcmp(names[i], skip_dirs[s]) == 0;
                        if (!skip && put_entry(manifest, full, JIT_DIR) != NULL) {
                            if (depth == capacity) {
                                char **grown = realloc(stack, (capacity *= 2) * sizeof(*stack));
                                if (grown == NULL) {
                                    set_error(manifest, JIT_ERROR_MEMORY, full);
                                    free(full);
                                    break;
                                }
                                stack = grown;
                            }
                            stack[depth++] = full;
                            full = NULL;
                        }
                    } else {
                        bool supply = stat.kind == JIT_FILE && jit_policy_supply(manifest->policy, full, stat.size);
                        add_one(manifest, ops, full, &stat, supply, JIT_MAX_FILE);
                    }
                }
                free(full);
            }
            free_names(names, count);
        }
        free(directory);
        if (manifest->count > JIT_MAX_ENTRIES)
            set_error(manifest, JIT_ERROR_TOO_MANY, top);
    }
    while (depth > 0)
        free(stack[--depth]);
    free(stack);
}

bool jit_manifest_add_path(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *path) {
    struct jit_stat stat;
    if (manifest->error != 0 || ops->lstat(ops->context, path, &stat) != 0 || stat.other)
        return false;
    if (stat.kind == JIT_DIR) {
        if (!add_root(manifest, path)) {
            set_error(manifest, JIT_ERROR_MEMORY, path);
            return false;
        }
        walk(manifest, ops, path);
    } else {
        bool supply = stat.kind == JIT_FILE && jit_policy_supply(manifest->policy, path, stat.size);
        add_one(manifest, ops, path, &stat, supply, JIT_MAX_FILE);
    }
    if (manifest->count > JIT_MAX_ENTRIES)
        set_error(manifest, JIT_ERROR_TOO_MANY, path);
    return manifest->error == 0;
}

// Collects the regular files under directory whose relative path matches a
// pattern, recursing into subdirectories.
static void match_tool(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *top,
        const char *directory, const char *const *patterns, size_t pattern_count, int depth) {
    char **names = NULL;
    size_t count = 0;
    if (depth > 16 || ops->list(ops->context, directory, &names, &count) != 0)
        return;
    qsort(names, count, sizeof(*names), compare_names);
    size_t top_length = strlen(top);
    for (size_t i = 0; i < count && manifest->error == 0; i++) {
        char *full = join(directory, names[i]);
        struct jit_stat stat;
        if (full != NULL && ops->lstat(ops->context, full, &stat) == 0) {
            const char *relative = full + top_length + 1;
            if (stat.kind == JIT_DIR && !stat.other) {
                match_tool(manifest, ops, top, full, patterns, pattern_count, depth + 1);
            } else if (stat.kind == JIT_FILE && !stat.other) {
                bool matched = false;
                for (size_t p = 0; p < pattern_count && !matched; p++)
                    matched = fnmatch(patterns[p], relative, FNM_PATHNAME | FNM_PERIOD) == 0;
                if (matched) {
                    // Directories between the tool's directory and the file.
                    char *parent = strdup(full);
                    char *slash;
                    while (parent != NULL && (slash = strrchr(parent, '/')) != NULL && (size_t) (slash - parent) > top_length) {
                        *slash = '\0';
                        if (jit_manifest_find(manifest, parent) != NULL)
                            break;
                        put_entry(manifest, parent, JIT_DIR);
                    }
                    free(parent);
                    add_one(manifest, ops, full, &stat, true, JIT_MAX_TOOL_FILE);
                }
            }
        }
        free(full);
    }
    free_names(names, count);
}

bool jit_manifest_add_tool(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *directory,
        const char *const *patterns, size_t pattern_count) {
    char *package = join(directory, "package.json");
    struct jit_stat stat;
    bool present = package != NULL && ops->lstat(ops->context, package, &stat) == 0 && stat.kind == JIT_FILE;
    free(package);
    if (!present) {
        set_error(manifest, JIT_ERROR_NO_TOOL, directory);
        return false;
    }
    if (!add_root(manifest, directory) || put_entry(manifest, directory, JIT_DIR) == NULL) {
        set_error(manifest, JIT_ERROR_MEMORY, directory);
        return false;
    }
    match_tool(manifest, ops, directory, directory, patterns, pattern_count, 0);
    return manifest->error == 0;
}

static int compare_entries(const void *a, const void *b) {
    return strcmp(((const struct jit_entry *) a)->path, ((const struct jit_entry *) b)->path);
}

void jit_manifest_sort(struct jit_manifest *manifest) {
    qsort(manifest->entries, manifest->count, sizeof(*manifest->entries), compare_entries);
    if (!reindex(manifest, manifest->count))
        set_error(manifest, JIT_ERROR_MEMORY, "");
}

static void write_string(FILE *out, const char *text) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *) text; *p; p++) {
        if (*p == '"' || *p == '\\')
            fprintf(out, "\\%c", *p);
        else if (*p < 0x20)
            fprintf(out, "\\u%04x", *p);
        else
            fputc(*p, out);
    }
    fputc('"', out);
}

void jit_manifest_write_json(const struct jit_manifest *manifest, FILE *out) {
    fputs("{\"files\":[", out);
    bool first = true;
    for (size_t i = 0; i < manifest->count; i++) {
        const struct jit_entry *e = &manifest->entries[i];
        if (strcmp(e->path, "/") == 0)
            continue;
        fputs(first ? "{\"p\":" : ",{\"p\":", out);
        first = false;
        write_string(out, e->path);
        if (e->kind == JIT_DIR) {
            fputs(",\"d\":true", out);
        } else if (e->kind == JIT_LINK) {
            fputs(",\"l\":", out);
            write_string(out, e->link);
        } else {
            fprintf(out, ",\"s\":%llu,\"m\":%u", (unsigned long long) e->size, (unsigned) e->mode);
            if (e->hashed)
                fprintf(out, ",\"h\":\"%s\"", e->hash);
        }
        fputc('}', out);
    }
    fputs("],\"roots\":[", out);
    for (size_t i = 0; i < manifest->root_count; i++) {
        if (i > 0)
            fputc(',', out);
        write_string(out, manifest->roots[i]);
    }
    fputs("]}", out);
}
