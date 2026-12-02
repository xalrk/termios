// Tests for app/GuestJitCore.c on the build machine (Linux or macOS), with
// POSIX file access standing in for the guest filesystem.
//
//   cc -std=c11 -Wall -Wextra -Werror -Iapp app/GuestJitCore.c tools/wasm-lane/tests/native/core_test.c -o core_test
//   core_test unit
//   core_test manifest POLICY ROOT TOOL_DIR PATTERN...   (prints the manifest as JSON)

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "GuestJitCore.h"

// --- SHA-256 (CommonCrypto on Apple platforms; here a small portable one) ---

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t) p[4 * i] << 24 | (uint32_t) p[4 * i + 1] << 16 | (uint32_t) p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
                (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

static void sha256(void *context, const uint8_t *data, size_t length, char hex[65]) {
    (void) context;
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    size_t full = length - length % 64;
    for (size_t i = 0; i < full; i += 64)
        block(h, data + i);
    uint8_t tail[128] = {0};
    size_t rest = length - full;
    memcpy(tail, data + full, rest);
    tail[rest] = 0x80;
    size_t n = rest < 56 ? 64 : 128;
    uint64_t bits = (uint64_t) length * 8;
    for (int i = 0; i < 8; i++)
        tail[n - 1 - i] = (uint8_t) (bits >> (8 * i));
    for (size_t i = 0; i < n; i += 64)
        block(h, tail + i);
    for (int i = 0; i < 8; i++)
        snprintf(hex + 8 * i, 9, "%08x", h[i]);
}

// --- POSIX filesystem operations ---

static int posix_lstat(void *context, const char *path, struct jit_stat *out) {
    (void) context;
    struct stat st;
    if (lstat(path, &st) != 0)
        return -errno;
    memset(out, 0, sizeof(*out));
    if (S_ISDIR(st.st_mode)) out->kind = JIT_DIR;
    else if (S_ISREG(st.st_mode)) out->kind = JIT_FILE;
    else if (S_ISLNK(st.st_mode)) out->kind = JIT_LINK;
    else out->other = true;
    out->size = (uint64_t) st.st_size;
    out->mode = st.st_mode & 07777;
    out->inode = st.st_ino;
    return 0;
}

static int posix_list(void *context, const char *path, char ***names, size_t *count) {
    (void) context;
    DIR *dir = opendir(path);
    if (dir == NULL)
        return -errno;
    size_t n = 0, capacity = 16;
    char **list = malloc(capacity * sizeof(*list));
    struct dirent *entry;
    while (list != NULL && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (n == capacity)
            list = realloc(list, (capacity *= 2) * sizeof(*list));
        if (list != NULL)
            list[n++] = strdup(entry->d_name);
    }
    closedir(dir);
    if (list == NULL)
        return -ENOMEM;
    *names = list;
    *count = n;
    return 0;
}

static long posix_readlink(void *context, const char *path, char *buffer, size_t size) {
    (void) context;
    ssize_t n = readlink(path, buffer, size - 1);
    if (n < 0)
        return -errno;
    buffer[n] = '\0';
    return (long) n;
}

static int posix_read(void *context, const char *path, size_t limit, uint8_t **data, size_t *length) {
    (void) context;
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return -errno;
    uint8_t *buffer = malloc(limit + 1);
    size_t n = buffer != NULL ? fread(buffer, 1, limit + 1, f) : 0;
    fclose(f);
    if (buffer == NULL)
        return -ENOMEM;
    *data = buffer;
    *length = n;
    return 0;
}

static const struct jit_fs_ops posix_ops = {
    .lstat = posix_lstat, .list = posix_list, .readlink = posix_readlink, .read = posix_read, .sha256 = sha256,
};

// --- Unit checks ---

static int failures;
#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); failures++; } } while (0)

static void unit(void) {
    char file[128];
    const char *mime;
    CHECK(jit_scheme_resolve("/runner.html", file, sizeof(file), &mime) == JIT_RESOURCE_FILE && strcmp(file, "runner.html") == 0);
    CHECK(jit_scheme_resolve("/lane/runner.js", file, sizeof(file), &mime) == JIT_RESOURCE_FILE && strstr(mime, "javascript"));
    CHECK(jit_scheme_resolve("/adapters/tsc.js", file, sizeof(file), &mime) == JIT_RESOURCE_FILE);
    CHECK(jit_scheme_resolve("/jobs/0123abcd.pack", file, sizeof(file), &mime) == JIT_RESOURCE_PACK && strcmp(file, "0123abcd.pack") == 0);
    const char *refused[] = {"", "/", "runner.html", "/lane/../runner.html", "/lane/x/y.js", "/lane/.js", "/lane/A.js",
            "/lane/x.json", "/vendor/index.json", "/jobs/xyz.pack", "/jobs/.pack", "/jobs/ABC.pack", "/adapters/tsc.js/",
            "/lane//x.js", "/lane/x.js?y", "/Runner.html", "/jobs/0123456789012345678901234567890123456789012345678901234567890123456789.pack"};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        if (jit_scheme_resolve(refused[i], file, sizeof(file), &mime) != JIT_RESOURCE_NONE) {
            fprintf(stderr, "FAIL served %s\n", refused[i]);
            failures++;
        }
    }
    CHECK(jit_scheme_resolve(NULL, file, sizeof(file), &mime) == JIT_RESOURCE_NONE);
    CHECK(strstr(jit_csp, "connect-src 'self'") && strstr(jit_csp, "default-src 'none'"));

    CHECK(jit_valid_id("a1_B-") && !jit_valid_id("") && !jit_valid_id("a b") && !jit_valid_id("a/b") && !jit_valid_id(NULL));
    CHECK(jit_valid_path("/a/b") && jit_valid_path("/") && !jit_valid_path("a") && !jit_valid_path("/a/../b") &&
            !jit_valid_path("/a/./b") && !jit_valid_path("/a//b") && !jit_valid_path("/a/") && !jit_valid_path(NULL));

    uint8_t pack[32] = "TLP1";
    jit_pack_prefix(pack, 3);
    memcpy(pack + 8, "{}x", 3);
    size_t offset, length, region;
    CHECK(jit_pack_parse(pack, 11, &offset, &length, &region) && offset == 8 && length == 3 && region == 11);
    CHECK(!jit_pack_parse(pack, 10, &offset, &length, &region));
    CHECK(!jit_pack_parse((const uint8_t *) "TLP2\0\0\0\0", 8, &offset, &length, &region));
    CHECK(jit_pack_blob_ok(0, 5, 5) && jit_pack_blob_ok(5, 0, 5) && !jit_pack_blob_ok(4, 2, 5) &&
            !jit_pack_blob_ok(UINT64_MAX, 2, 5) && !jit_pack_blob_ok(1, UINT64_MAX, 5));

    CHECK(jit_policy_supply(JIT_POLICY_TSC, "/p/src/a.ts", 10));
    CHECK(jit_policy_supply(JIT_POLICY_TSC, "/p/src/a.tsx", 10));
    CHECK(!jit_policy_supply(JIT_POLICY_TSC, "/p/src/a.js", 10));
    CHECK(jit_policy_supply(JIT_POLICY_TSC, "/p/tsconfig.json", 10) && !jit_policy_supply(JIT_POLICY_TSC, "/p/big.json", 2u << 20));
    CHECK(jit_policy_supply(JIT_POLICY_TSC, "/p/node_modules/x/index.d.ts", 10));
    CHECK(!jit_policy_supply(JIT_POLICY_TSC, "/p/node_modules/x/index.ts", 10));
    CHECK(jit_policy_supply(JIT_POLICY_TSC, "/p/node_modules/x/package.json", 10));
    CHECK(jit_policy_supply(JIT_POLICY_ESBUILD, "/p/src/a.css", 10) && !jit_policy_supply(JIT_POLICY_ESBUILD, "/p/huge.bin", 9u << 20));
    CHECK(!jit_policy_supply(JIT_POLICY_ESBUILD, "/p/node_modules/x/index.js", 10));

    // The job's pack is served once, only under its own name, and never
    // after the slot is cleared (the job ended).
    struct jit_pack_slot slot = {{0}, false};
    CHECK(!jit_pack_slot_take(&slot, "0123abcd.pack"));
    CHECK(jit_pack_slot_arm(&slot, "0123abcd.pack"));
    CHECK(!jit_pack_slot_take(&slot, "0123abce.pack") && !jit_pack_slot_take(&slot, NULL));
    CHECK(jit_pack_slot_take(&slot, "0123abcd.pack") && !jit_pack_slot_take(&slot, "0123abcd.pack"));
    CHECK(jit_pack_slot_arm(&slot, "0123abcd.pack"));
    jit_pack_slot_clear(&slot);
    CHECK(!jit_pack_slot_take(&slot, "0123abcd.pack"));
    char long_name[200];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    CHECK(!jit_pack_slot_arm(&slot, long_name) && !jit_pack_slot_take(&slot, long_name));

    // What the page sends back is counted by the app: distinct output bytes
    // up to JIT_MAX_OUTPUT, and at most JIT_MAX_NEEDS requests for contents.
    struct jit_budget budget = {0, 0};
    CHECK(jit_budget_output(&budget, JIT_MAX_OUTPUT - 1) && jit_budget_output(&budget, 1));
    CHECK(!jit_budget_output(&budget, 1) && !jit_budget_output(&budget, 0));
    budget = (struct jit_budget) {0, 0};
    CHECK(!jit_budget_output(&budget, UINT64_MAX) && !jit_budget_output(&budget, 1));
    budget = (struct jit_budget) {0, 0};
    for (int i = 0; i < JIT_MAX_NEEDS; i++)
        CHECK(jit_budget_need(&budget));
    CHECK(!jit_budget_need(&budget));

    // Credentials: the same users and groups in any order give the same key;
    // another user, group or group list does not.
    char key_a[256], key_b[256];
    const uint32_t groups_a[] = {10, 3, 3}, groups_b[] = {3, 10}, groups_c[] = {3};
    jit_caller_key(1000, 1000, groups_a, 3, key_a, sizeof(key_a));
    jit_caller_key(1000, 1000, groups_b, 2, key_b, sizeof(key_b));
    CHECK(strcmp(key_a, key_b) == 0);
    jit_caller_key(1000, 1000, groups_c, 1, key_b, sizeof(key_b));
    CHECK(strcmp(key_a, key_b) != 0);
    jit_caller_key(0, 1000, groups_b, 2, key_b, sizeof(key_b));
    CHECK(strcmp(key_a, key_b) != 0);
    jit_caller_key(1000, 0, groups_b, 2, key_b, sizeof(key_b));
    CHECK(strcmp(key_a, key_b) != 0);
    jit_caller_key(1000, 1000, NULL, 0, key_b, sizeof(key_b));
    CHECK(strcmp(key_b, "1000:1000:") == 0);

    char hex[65];
    sha256(NULL, (const uint8_t *) "abc", 3, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "unit") == 0) {
        unit();
        printf("%s\n", failures ? "core unit checks FAILED" : "core unit checks passed");
        return failures ? 1 : 0;
    }
    if (argc >= 5 && strcmp(argv[1], "manifest") == 0) {
        enum jit_policy policy;
        if (!jit_policy_named(argv[2], &policy))
            return 2;
        struct jit_manifest manifest;
        jit_manifest_init(&manifest, policy);
        jit_manifest_add_path(&manifest, &posix_ops, argv[3]);
        jit_manifest_add_tool(&manifest, &posix_ops, argv[4], (const char *const *) argv + 5, (size_t) (argc - 5));
        if (manifest.error) {
            fprintf(stderr, "manifest error %d at %s\n", manifest.error, manifest.error_path);
            return 1;
        }
        jit_manifest_sort(&manifest);
        jit_manifest_write_json(&manifest, stdout);
        putchar('\n');
        jit_manifest_free(&manifest);
        return 0;
    }
    fprintf(stderr, "usage: core_test unit | core_test manifest POLICY ROOT TOOL_DIR PATTERN...\n");
    return 2;
}
