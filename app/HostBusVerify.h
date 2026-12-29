#ifndef HOSTBUS_VERIFY_H
#define HOSTBUS_VERIFY_H

// Verifies the host signature of an SSH session-bind (the server's signature
// over the session identifier) with the system's own crypto: the Security
// framework for ECDSA (nistp256, nistp384, nistp521) and RSA (rsa-sha2-256,
// rsa-sha2-512), CryptoKit for Ed25519 (HostBusEd25519.swift). Foundation and
// Security only, so it also builds for the macOS tests
// (tests/arm64/hostbus/verify-unit.m).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// host_key and signature are SSH wire blobs. True only for a signature that
// verifies, made with an algorithm that fits the key; every other key type
// (DSA, security keys, certificates) is false.
bool hb_verify_host_signature(const uint8_t *host_key, size_t host_key_len, const uint8_t *message,
        size_t message_len, const uint8_t *signature, size_t signature_len);

// HostBusEd25519.swift: a 32-byte public key, a 64-byte signature.
bool hb_ed25519_verify(const uint8_t *key, size_t key_len, const uint8_t *signature, size_t signature_len,
        const uint8_t *message, size_t message_len);

#endif
