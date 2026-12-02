// Session-bind host signature checks (app/HostBusVerify.m with the Ed25519
// shim app/HostBusEd25519.swift) against real signatures made with OpenSSL
// (verify-vectors.h): each verifies, and each fails once a bit of the
// signature, the message or the key changes, or under another key's
// algorithm. macOS: Security and CryptoKit. Prints "hostbus-verify-ok".
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/HostBusVerify.h"
#include "tests/arm64/hostbus/verify-vectors.h"

static int checks;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        exit(1); \
    } \
} while (0)

int main(void) {
    const size_t count = sizeof(verify_vectors) / sizeof(verify_vectors[0]);
    const uint8_t *sid = vector_session_id;
    const size_t sid_len = sizeof(vector_session_id);
    for (size_t i = 0; i < count; i++) {
        const struct verify_vector *v = &verify_vectors[i];
        CHECK(hb_verify_host_signature(v->key, v->key_len, sid, sid_len, v->sig, v->sig_len), "%s verifies", v->name);
        uint8_t *bad = malloc(v->sig_len > sid_len ? v->sig_len : sid_len);
        // A flipped bit in the signature value (its last byte).
        memcpy(bad, v->sig, v->sig_len);
        bad[v->sig_len - 1] ^= 0x01;
        CHECK(!hb_verify_host_signature(v->key, v->key_len, sid, sid_len, bad, v->sig_len), "%s: signature", v->name);
        // Another session identifier.
        memcpy(bad, sid, sid_len);
        bad[0] ^= 0x80;
        CHECK(!hb_verify_host_signature(v->key, v->key_len, bad, sid_len, v->sig, v->sig_len), "%s: message", v->name);
        // Another key of the same length (its last byte changed).
        uint8_t *key = malloc(v->key_len);
        memcpy(key, v->key, v->key_len);
        key[v->key_len - 1] ^= 0x01;
        CHECK(!hb_verify_host_signature(key, v->key_len, sid, sid_len, v->sig, v->sig_len), "%s: key", v->name);
        free(key);
        // Truncated blobs.
        CHECK(!hb_verify_host_signature(v->key, v->key_len - 1, sid, sid_len, v->sig, v->sig_len), "%s: short key",
                v->name);
        CHECK(!hb_verify_host_signature(v->key, v->key_len, sid, sid_len, v->sig, v->sig_len - 1), "%s: short sig",
                v->name);
        free(bad);
        // Every signature made with another key fails against this one.
        for (size_t j = 0; j < count; j++) {
            bool same_key = verify_vectors[j].key_len == v->key_len &&
                    memcmp(verify_vectors[j].key, v->key, v->key_len) == 0;
            if (!same_key)
                CHECK(!hb_verify_host_signature(v->key, v->key_len, sid, sid_len, verify_vectors[j].sig,
                        verify_vectors[j].sig_len), "%s with %s's signature", v->name, verify_vectors[j].name);
        }
    }
    CHECK(!hb_verify_host_signature(NULL, 0, sid, sid_len, NULL, 0), "nothing");
    printf("hostbus-verify-ok checks=%d vectors=%zu\n", checks, count);
    return 0;
}
