// Unit test of the ssh-agent framing and its bus service with a fake key
// backend (no crypto). Prints "hostbus-agent-unit-ok" on success.
#include "tests/arm64/hostbus/harness.h"
#include "tests/arm64/hostbus/test-providers.h"
#include "tests/arm64/hostbus/agent-service.h"

static struct agent_key fake_keys[2];
static int signs;

static size_t f_count(void *ctx) { (void) ctx; return 2; }
static const struct agent_key *f_key(void *ctx, size_t i) { (void) ctx; return &fake_keys[i]; }
static int f_sign(void *ctx, size_t i, const uint8_t *data, size_t len, uint32_t flags,
        uint8_t *out, size_t cap, size_t *out_len) {
    (void) ctx;
    (void) flags;
    (void) cap;
    signs++;
    uint8_t sig[8] = {'s', 'i', 'g', (uint8_t) i, (uint8_t) len, data[0], 0, 0};
    size_t o = ssh_put_string(out, "fake", 4);
    o += ssh_put_string(out + o, sig, sizeof(sig));
    *out_len = o;
    return 0;
}
static const struct agent_backend fake = {.count = f_count, .key = f_key, .sign = f_sign};

static uint32_t be32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static size_t sign_request(uint8_t *msg, const struct agent_key *k, const char *data) {
    size_t o = 0;
    msg[o++] = AGENTC_SIGN_REQUEST;
    o += ssh_put_string(msg + o, k->blob, k->blob_len);
    o += ssh_put_string(msg + o, data, strlen(data));
    msg[o++] = 0; msg[o++] = 0; msg[o++] = 0; msg[o++] = 0;
    return o;
}

static void test_framing(void) {
    uint8_t out[4096], msg[512];
    // Identities: count, then (blob, comment) pairs.
    msg[0] = AGENTC_REQUEST_IDENTITIES;
    size_t n = agent_handle(&fake, msg, 1, out, sizeof(out));
    CHECK(out[0] == AGENT_IDENTITIES_ANSWER && be32(out + 1) == 2, "identities answer");
    CHECK(be32(out + 5) == fake_keys[0].blob_len, "first blob length");
    CHECK(memcmp(out + 9, fake_keys[0].blob, fake_keys[0].blob_len) == 0, "first blob");
    size_t o = 9 + fake_keys[0].blob_len;
    CHECK(be32(out + o) == strlen("key-a") && memcmp(out + o + 4, "key-a", 5) == 0, "comment");
    CHECK(n == 5 + 2 * 4 + fake_keys[0].blob_len + 5 + 2 * 4 + fake_keys[1].blob_len + 5, "length %zu", n);
    // Sign with the second key.
    n = agent_handle(&fake, msg, sign_request(msg, &fake_keys[1], "hello"), out, sizeof(out));
    CHECK(out[0] == AGENT_SIGN_RESPONSE && n == 1 + 4 + 4 + 4 + 4 + 8, "sign response %zu", n);
    CHECK(out[17] == 's' && out[20] == 1 && out[21] == 5 && out[22] == 'h', "signature bytes");
    // Unknown key, truncated request, unsupported types: FAILURE.
    struct agent_key other = {{0, 0, 0, 3, 'x', 'y', 'z'}, 7, "other"};
    n = agent_handle(&fake, msg, sign_request(msg, &other, "hello"), out, sizeof(out));
    CHECK(n == 1 && out[0] == AGENT_FAILURE, "unknown key");
    size_t full = sign_request(msg, &fake_keys[0], "hello");
    for (size_t cut = 1; cut < full; cut++) {
        n = agent_handle(&fake, msg, cut, out, sizeof(out));
        CHECK(n == 1 && out[0] == AGENT_FAILURE, "truncated at %zu", cut);
    }
    msg[0] = AGENTC_EXTENSION;
    CHECK(agent_handle(&fake, msg, 1, out, sizeof(out)) == 1 && out[0] == AGENT_FAILURE, "extension");
    msg[0] = 17; // add identity
    CHECK(agent_handle(&fake, msg, 1, out, sizeof(out)) == 1 && out[0] == AGENT_FAILURE, "add identity");
    // mpint encoding.
    uint8_t mp[16];
    const uint8_t high[] = {0x80, 1}, lead[] = {0, 0, 0x7f};
    CHECK(ssh_put_mpint(mp, high, 2) == 7 && mp[3] == 3 && mp[4] == 0 && mp[5] == 0x80, "mpint pad");
    CHECK(ssh_put_mpint(mp, lead, 3) == 5 && mp[3] == 1 && mp[4] == 0x7f, "mpint strip");
    CHECK(ssh_put_mpint(mp, lead, 2) == 4 && mp[3] == 0, "mpint zero");
}

static ssize_t bus_call(struct fd *fd, uint32_t chan, const char *method, const uint8_t *msg,
        size_t len, struct h_frame *f) {
    uint8_t buf[600];
    size_t o = (size_t) snprintf((char *) buf, sizeof(buf), "ssh-agent%c%s%c", 0, method, 0);
    memcpy(buf + o, msg, len);
    if (h_frame(fd, TB_OPEN, TB_F_CALL | TB_F_BINARY, chan, 0, buf, o + len) <= 0)
        return -1;
    for (;;) {
        if (h_recv(fd, f, 3000) != 0)
            return -1;
        if (f->hdr.chan == chan && (f->hdr.flags & TB_F_END))
            return f->hdr.type;
    }
}

static void test_service(void) {
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    uint8_t msg[512];
    msg[0] = AGENTC_REQUEST_IDENTITIES;
    CHECK(bus_call(fd, 1, "request-identities", msg, 1, f) == TB_REPLY, "list over the bus");
    CHECK((f->hdr.flags & TB_F_BINARY) && f->payload[0] == AGENT_IDENTITIES_ANSWER, "binary answer");
    size_t len = sign_request(msg, &fake_keys[0], "data");
    int before = signs;
    CHECK(bus_call(fd, 2, "sign", msg, len, f) == TB_REPLY && f->payload[0] == AGENT_SIGN_RESPONSE, "sign");
    CHECK(signs == before + 1, "backend signed once");
    // A sign message sent under another method is refused without signing.
    CHECK(bus_call(fd, 3, "message", msg, len, f) == TB_REPLY && f->payload[0] == AGENT_FAILURE, "smuggled sign");
    CHECK(bus_call(fd, 4, "request-identities", msg, len, f) == TB_REPLY && f->payload[0] == AGENT_FAILURE, "mismatch");
    CHECK(signs == before + 1, "no extra signature");
    // Policy denial of "sign" is an ERROR the shim turns into FAILURE.
    setenv("HOSTBUS_TEST_DENY", "ssh-agent/sign", 1);
    CHECK(bus_call(fd, 5, "sign", msg, len, f) == TB_ERROR && strstr((char *) f->payload, "\"errno\":13"), "denied");
    unsetenv("HOSTBUS_TEST_DENY");
    CHECK(signs == before + 1, "denied request never reached the key");
    free(f);
    h_close(fd);
}

int main(void) {
    fake_keys[0].blob_len = ssh_put_string(fake_keys[0].blob, "fake-a", 6);
    fake_keys[0].blob_len += ssh_put_string(fake_keys[0].blob + fake_keys[0].blob_len, "AAAA", 4);
    strcpy(fake_keys[0].comment, "key-a");
    fake_keys[1].blob_len = ssh_put_string(fake_keys[1].blob, "fake-b", 6);
    strcpy(fake_keys[1].comment, "key-b");
    test_framing();
    CHECK(hostbus_init() == 0, "init");
    CHECK(agent_service_register("ssh-agent", &fake) == 0, "register");
    test_policy_install();
    test_service();
    printf("hostbus-agent-unit-ok signs=%d\n", signs);
    return 0;
}
