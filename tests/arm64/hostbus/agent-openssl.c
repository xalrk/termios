// Test key store for the ssh-agent service: one P-256 (ECDSA) and one
// Ed25519 key generated in host memory with the distribution's libcrypto.
// The private keys never reach the guest. With HOSTBUS_TEST_AGENT_PUBKEYS
// set, the public keys are written there in authorized_keys format so the
// test can configure an sshd on the host.
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include "tests/arm64/hostbus/agent-service.h"
#include "app/HostBusCore.h"

struct soft_key {
    struct agent_key pub;
    EVP_PKEY *pkey;
    bool ecdsa;
};

static struct soft_key keys[2];
static size_t n_keys;

static size_t key_count(void *ctx) {
    (void) ctx;
    return n_keys;
}

static const struct agent_key *key_at(void *ctx, size_t i) {
    (void) ctx;
    return &keys[i].pub;
}

static int key_sign(void *ctx, size_t i, const uint8_t *data, size_t len, uint32_t flags,
        uint8_t *out, size_t cap, size_t *out_len) {
    (void) ctx;
    (void) flags; // RSA-only flags; ECDSA and Ed25519 have one algorithm each
    struct soft_key *k = &keys[i];
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    if (md == NULL)
        return -ENOMEM;
    int err = -EIO;
    uint8_t der[160];
    size_t der_len = sizeof(der);
    if (EVP_DigestSignInit(md, NULL, k->ecdsa ? EVP_sha256() : NULL, NULL, k->pkey) != 1 ||
            EVP_DigestSign(md, der, &der_len, data, len) != 1)
        goto out;
    if (k->ecdsa) {
        // The app's conversion (app/HostBusCore.c), so the login test covers it.
        if (hb_ecdsa_der_to_ssh(der, der_len, "ecdsa-sha2-nistp256", out, cap, out_len) < 0)
            goto out;
    } else {
        if (der_len != 64 || cap < 4 + 11 + 4 + 64)
            goto out;
        size_t o = ssh_put_string(out, "ssh-ed25519", 11);
        o += ssh_put_string(out + o, der, 64);
        *out_len = o;
    }
    err = 0;
out:
    EVP_MD_CTX_free(md);
    return err;
}

// Ed25519 host keys only: the CI sshd uses one.
static int verify_host(void *ctx, const struct agent_session_bind *sb) {
    (void) ctx;
    struct hb_ssh_pubkey k;
    char alg[40];
    const uint8_t *sig;
    size_t sig_len;
    if (hb_ssh_parse_pubkey(sb->host_key, sb->host_key_len, &k) < 0 ||
            hb_ssh_parse_signature(sb->signature, sb->signature_len, alg, sizeof(alg), &sig, &sig_len) < 0)
        return 0;
    if (strcmp(k.type, "ssh-ed25519") != 0 || strcmp(alg, "ssh-ed25519") != 0)
        return -1;
    EVP_PKEY *pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, k.a, k.a_len);
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    int ok = pkey && md && EVP_DigestVerifyInit(md, NULL, NULL, NULL, pkey) == 1 &&
            EVP_DigestVerify(md, sig, sig_len, sb->session_id, sb->session_id_len) == 1;
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pkey);
    return ok ? 1 : 0;
}

static const struct agent_backend backend = {
    .count = key_count,
    .key = key_at,
    .sign = key_sign,
    .verify_host = verify_host,
};

static int make_keys(void) {
    EVP_PKEY *ec = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
    EVP_PKEY *ed = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
    if (ec == NULL || ed == NULL)
        return -EIO;
    uint8_t point[80];
    size_t point_len = 0;
    if (EVP_PKEY_get_octet_string_param(ec, OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, point,
            sizeof(point), &point_len) != 1 || point_len != 65)
        return -EIO;
    struct agent_key *p = &keys[0].pub;
    p->blob_len = hb_p256_blob(point, point_len, p->blob);
    if (p->blob_len == 0)
        return -EIO;
    snprintf(p->comment, sizeof(p->comment), "termios-test-p256");
    keys[0].pkey = ec;
    keys[0].ecdsa = true;

    uint8_t raw[32];
    size_t raw_len = sizeof(raw);
    if (EVP_PKEY_get_raw_public_key(ed, raw, &raw_len) != 1 || raw_len != 32)
        return -EIO;
    p = &keys[1].pub;
    p->blob_len = ssh_put_string(p->blob, "ssh-ed25519", 11);
    p->blob_len += ssh_put_string(p->blob + p->blob_len, raw, 32);
    snprintf(p->comment, sizeof(p->comment), "termios-test-ed25519");
    keys[1].pkey = ed;
    keys[1].ecdsa = false;
    n_keys = 2;
    return 0;
}

static void write_pubkeys(const char *path) {
    FILE *f = fopen(path, "w");
    if (f == NULL)
        return;
    for (size_t i = 0; i < n_keys; i++) {
        unsigned char b64[256];
        EVP_EncodeBlock(b64, keys[i].pub.blob, (int) keys[i].pub.blob_len);
        fprintf(f, "%s %s %s\n", keys[i].ecdsa ? "ecdsa-sha2-nistp256" : "ssh-ed25519",
                b64, keys[i].pub.comment);
    }
    fclose(f);
}

int test_agent_register(void) {
    int err = make_keys();
    if (err < 0)
        return err;
    const char *path = getenv("HOSTBUS_TEST_AGENT_PUBKEYS");
    if (path && *path)
        write_pubkeys(path);
    return agent_service_register("ssh-agent", &backend);
}
