#ifndef GUEST_JIT_CORE_H
#define GUEST_JIT_CORE_H

// Portable C for termios jit-exec: the TLP1 container header, the runner's
// URL scheme paths, and the job manifest (listing and hashing a project tree
// with the same rules as the guest front end, termios_jit.py). No Foundation,
// UIKit or kernel state: the filesystem and the hash come in as callbacks,
// so tools/wasm-lane/tests/native builds and tests it on Linux and macOS.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define JIT_MAX_ENTRIES 200000
#define JIT_MAX_FILE (8u << 20)
#define JIT_MAX_TOOL_FILE (32u << 20)
#define JIT_MAX_SUPPLIED (512ull << 20)
#define JIT_MAX_REQUEST (600ull << 20)

// --- TLP1 container ---

// Checks the magic and header length. On success sets the header's offset
// and length and the blob region's offset; returns false otherwise.
bool jit_pack_parse(const uint8_t *data, size_t length, size_t *header_offset, size_t *header_length,
        size_t *region_offset);
// True when a blob at offset/length lies inside a region of region_length.
bool jit_pack_blob_ok(uint64_t offset, uint64_t length, size_t region_length);
// Writes the 8-byte prefix ("TLP1" and the little-endian header length).
void jit_pack_prefix(uint8_t prefix[8], uint32_t header_length);

// --- URL scheme ---

enum jit_resource {
    JIT_RESOURCE_NONE,  // not served
    JIT_RESOURCE_FILE,  // a file of the runner bundle; *file is its relative path
    JIT_RESOURCE_PACK,  // the current job's pack; *file is its name ("ID.pack")
};
// Maps a request's URL path (e.g. "/lane/runner.js") to what is served. Only
// runner.html, lane/NAME.js and adapters/NAME.js (NAME of [a-z0-9_-]) and
// jobs/ID.pack (ID of 1 to 64 hex digits) exist. *mime is set for both kinds.
enum jit_resource jit_scheme_resolve(const char *path, char *file, size_t file_size, const char **mime);
// The Content-Security-Policy every response carries (runner.html has it too).
extern const char jit_csp[];

// The current job's pack: armed with its name when the app has one to send,
// and served once, to the first request for exactly that name.
struct jit_pack_slot {
    char name[80];
    bool armed;
};
// Arms the slot for name ("ID.pack" as jit_scheme_resolve returns it); false
// when the name does not fit.
bool jit_pack_slot_arm(struct jit_pack_slot *slot, const char *name);
// True once for the armed name, which disarms the slot; false otherwise.
bool jit_pack_slot_take(struct jit_pack_slot *slot, const char *name);
void jit_pack_slot_clear(struct jit_pack_slot *slot);

// --- Per-job limits on what the page sends back ---

// The app counts these itself, whatever the page reports: output contents
// (distinct files, summed) and requests for contents.
#define JIT_MAX_OUTPUT (64ull << 20)
#define JIT_MAX_NEEDS 64

struct jit_budget {
    uint64_t output;
    unsigned needs;
};
// Adds bytes of output; false once the job's outputs pass JIT_MAX_OUTPUT.
bool jit_budget_output(struct jit_budget *budget, uint64_t bytes);
// Counts a request for contents; false past JIT_MAX_NEEDS.
bool jit_budget_need(struct jit_budget *budget);

// --- The caller ---

// A key for the guest credentials a job runs with (effective user, group
// and supplementary groups, in any order): hashes and contents kept from one
// job are offered to the next only when its key is the same.
void jit_caller_key(uint32_t uid, uint32_t gid, const uint32_t *groups, size_t count, char *out, size_t size);

// --- Message ids ---

// A job id as the native side makes them and accepts them back: 1 to 64
// characters of [A-Za-z0-9_-].
bool jit_valid_id(const char *id);
// An absolute, normalized path without "." or ".." components or NUL, shorter
// than 4096 bytes: the rule the runner page applies too.
bool jit_valid_path(const char *path);

// --- Manifest ---

enum jit_kind { JIT_DIR, JIT_FILE, JIT_LINK };

struct jit_stat {
    enum jit_kind kind;
    bool other;          // neither directory, file nor link: skipped
    uint64_t size;
    uint32_t mode;       // permission bits
    int64_t mtime_ns;
    uint64_t inode;
};

struct jit_fs_ops {
    void *context;
    // lstat: 0 or a negative errno.
    int (*lstat)(void *context, const char *path, struct jit_stat *stat);
    // Directory names, without "." and "..", in any order; the caller frees
    // each name and the array with free(). 0 or a negative errno.
    int (*list)(void *context, const char *path, char ***names, size_t *count);
    // The link's target, NUL-terminated, into buffer; its length or a negative errno.
    long (*readlink)(void *context, const char *path, char *buffer, size_t size);
    // The whole file, at most limit + 1 bytes (malloc'd); 0 or a negative errno.
    int (*read)(void *context, const char *path, size_t limit, uint8_t **data, size_t *length);
    // SHA-256 of data as 64 lowercase hex digits and a NUL.
    void (*sha256)(void *context, const uint8_t *data, size_t length, char hex[65]);
    // Optional: a cached hash for this path and stat (true when found), and
    // storing one.
    bool (*cached_hash)(void *context, const char *path, const struct jit_stat *stat, char hex[65]);
    void (*store_hash)(void *context, const char *path, const struct jit_stat *stat, const char hex[65]);
};

struct jit_entry {
    char *path;
    enum jit_kind kind;
    uint64_t size;
    uint32_t mode;
    char *link;
    bool hashed;
    char hash[65];
};

enum jit_policy { JIT_POLICY_TSC, JIT_POLICY_ESBUILD };

struct jit_manifest {
    enum jit_policy policy;
    struct jit_entry *entries;
    size_t count, capacity;
    char **roots;
    size_t root_count;
    uint64_t supplied;
    size_t *slots;       // open-addressing index of entries by path (index + 1)
    size_t slot_count;
    int error;           // first error: one of the JIT_ERROR_* values, 0 if none
    char error_path[512];
};

#define JIT_ERROR_TOO_MANY 1
#define JIT_ERROR_TOO_LARGE 2
#define JIT_ERROR_CHANGED 3
#define JIT_ERROR_MEMORY 4
#define JIT_ERROR_NO_TOOL 5

// Policy by tool name ("tsc", "esbuild"); false for an unknown tool.
bool jit_policy_named(const char *name, enum jit_policy *policy);
// Whether a file's contents are sent up front (the rest are listed only).
bool jit_policy_supply(enum jit_policy policy, const char *path, uint64_t size);

void jit_manifest_init(struct jit_manifest *manifest, enum jit_policy policy);
void jit_manifest_free(struct jit_manifest *manifest);
// A directory tree (a new root), a file or a link, as termios_jit.py's
// FileSet.add_path. Returns false when path does not exist or is another kind
// of file, or on error (manifest->error set).
bool jit_manifest_add_path(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *path);
// The tool's own files: those under directory matching the patterns
// (relative, glob syntax: '*' and '?' do not cross '/' or match a leading
// '.'), as FileSet.add_tool. False when directory has no package.json.
bool jit_manifest_add_tool(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *directory,
        const char *const *patterns, size_t pattern_count);
// Hashes a listed file that was not supplied (after a miss). True when hashed.
bool jit_manifest_supply(struct jit_manifest *manifest, const struct jit_fs_ops *ops, const char *path);
// The entry for path, or NULL.
struct jit_entry *jit_manifest_find(struct jit_manifest *manifest, const char *path);
// Sorts entries by path (byte order, as Python sorts these strings).
void jit_manifest_sort(struct jit_manifest *manifest);
// Writes {"files": [...], "roots": [...]} in the request's manifest format.
void jit_manifest_write_json(const struct jit_manifest *manifest, FILE *out);

#endif
