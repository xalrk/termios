// Fake host-bus providers and a recording policy. Linked only into test
// builds (tests/arm64/hostbus/run.sh); never into the app or the normal CLI.
//
// Service "test.echo":
//   ping   (call)   replies with its params unchanged
//   sleep  (call)   {"ms":N}: replies {"slept":N} after N ms from a timer thread
//   hang   (call)   never replies; ends by cancel, timeout or close
//   stats  (call)   provider counters as JSON
//   stream (stream) echoes DATA back with manual credit (end-to-end
//                   back-pressure); request "count" replies {"bytes":N};
//                   half-closes after the guest half-closes and all is echoed
//   tick   (events) {"interval_ms":I,"count":C}: C events {"seq":k}
//   flood  (events) {"count":C,"size":S}: C events as fast as credit allows;
//                   the last one carries {"seq":k,"eagain":n}
//
// Environment (host side), all optional:
//   HOSTBUS_TEST_POLICY_LOG  append one line per policy decision
//   HOSTBUS_TEST_AUDIT_LOG   append one line per audit record
//   HOSTBUS_TEST_DENY        comma list of service/method[/request] to deny
//   HOSTBUS_TEST_DEFER       same syntax; decided "allow" later, see below
//   HOSTBUS_TEST_DEFER_MS    when: "sync" (inside the policy callback, before
//                            it returns DEFER), N milliseconds from another
//                            thread (0 included), or "random" (default): any
//                            of those, 0 to 20 ms
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/hostbus.h"
#include "tests/arm64/hostbus/test-providers.h"

#define ECHO_BUF (1u << 20)

struct job {
    struct job *next;
    struct hostbus_chan *chan;
    int kind; // 0 sleep, 1 tick, 2 flood
    uint64_t due_ms;
    unsigned interval_ms, remaining, seq, size, eagain, slept;
    bool blocked; // waiting for writable
};

struct echo_state {
    uint8_t *buf;
    size_t len;
    bool guest_eof, sent_eof;
    uint64_t total;
};

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct job *jobs;
    bool started;
} P = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, false};

struct test_provider_stats test_stats;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

static unsigned json_uint(const void *params, size_t len, const char *key, unsigned def) {
    char buf[256];
    size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, params, n);
    buf[n] = 0;
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(buf, pat);
    return p ? (unsigned) strtoul(p + strlen(pat), NULL, 10) : def;
}

static void job_remove_chan(struct hostbus_chan *chan) {
    for (struct job **pp = &P.jobs; *pp;) {
        if ((*pp)->chan == chan) {
            struct job *j = *pp;
            *pp = j->next;
            free(j);
        } else {
            pp = &(*pp)->next;
        }
    }
}

// Emits events for a tick or flood job (P.lock held). Returns false when done.
static bool job_emit(struct job *j) {
    while (j->remaining > 0) {
        char buf[4096 + 64];
        int n;
        if (j->kind == 2 && j->remaining == 1)
            n = snprintf(buf, sizeof(buf), "{\"seq\":%u,\"eagain\":%u}", j->seq, j->eagain);
        else
            n = snprintf(buf, sizeof(buf), "{\"seq\":%u,\"pad\":\"%.*s\"}", j->seq,
                    j->kind == 2 ? (int) j->size : 0,
                    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
                    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        int r = hostbus_emit(j->chan, buf, (size_t) n);
        if (r == -EAGAIN) {
            j->eagain++;
            atomic_fetch_add(&test_stats.eagain, 1);
            j->blocked = true;
            return true;
        }
        if (r < 0)
            return false;
        j->seq++;
        j->remaining--;
        if (j->kind == 1) {
            j->due_ms = now_ms() + j->interval_ms;
            return j->remaining > 0;
        }
    }
    return false;
}

static void *timer_thread(void *arg) {
    (void) arg;
    pthread_mutex_lock(&P.lock);
    for (;;) {
        uint64_t now = now_ms(), next = UINT64_MAX;
        for (struct job **pp = &P.jobs; *pp;) {
            struct job *j = *pp;
            bool keep = true;
            if (!j->blocked && j->due_ms <= now) {
                if (j->kind == 0) {
                    char buf[64];
                    int n = snprintf(buf, sizeof(buf), "{\"slept\":%u}", j->slept);
                    hostbus_reply(j->chan, 0, buf, (size_t) n);
                    keep = false;
                } else {
                    keep = job_emit(j);
                }
            }
            if (!keep) {
                *pp = j->next;
                if (j->kind != 0)
                    hostbus_close(j->chan, 0);
                hostbus_chan_release(j->chan);
                free(j);
                continue;
            }
            if (!j->blocked && j->due_ms < next)
                next = j->due_ms;
            pp = &j->next;
        }
        if (next == UINT64_MAX) {
            pthread_cond_wait(&P.cond, &P.lock);
        } else if (next > now) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t d = next - now;
            ts.tv_sec += (time_t) (d / 1000);
            ts.tv_nsec += (long) (d % 1000) * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&P.cond, &P.lock, &ts);
        }
    }
    return NULL;
}

static void add_job(struct job *j) {
    hostbus_chan_retain(j->chan);
    j->next = P.jobs;
    P.jobs = j;
    if (!P.started) {
        pthread_t t;
        if (pthread_create(&t, NULL, timer_thread, NULL) == 0) {
            pthread_detach(t);
            P.started = true;
        }
    }
    pthread_cond_signal(&P.cond);
}

static void echo_flush(struct hostbus_chan *chan, struct echo_state *st) {
    while (st->len > 0) {
        long n = hostbus_send(chan, st->buf, st->len);
        if (n <= 0)
            break;
        memmove(st->buf, st->buf + n, st->len - (size_t) n);
        st->len -= (size_t) n;
        hostbus_ack(chan, (size_t) n);
    }
    if (st->len == 0 && st->guest_eof && !st->sent_eof) {
        st->sent_eof = true;
        hostbus_send_eof(chan);
    }
}

static int echo_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    atomic_fetch_add(&test_stats.opened, 1);
    if (strcmp(method, "ping") == 0) {
        hostbus_reply(chan, 0, params, len);
        return 0;
    }
    if (strcmp(method, "hang") == 0)
        return 0;
    if (strcmp(method, "stats") == 0) {
        char buf[256];
        int n = snprintf(buf, sizeof(buf),
                "{\"opened\":%d,\"closed\":%d,\"peer_gone\":%d,\"canceled\":%d,\"timeouts\":%d,\"eagain\":%d}",
                atomic_load(&test_stats.opened), atomic_load(&test_stats.closed),
                atomic_load(&test_stats.peer_gone), atomic_load(&test_stats.canceled),
                atomic_load(&test_stats.timeouts), atomic_load(&test_stats.eagain));
        hostbus_reply(chan, 0, buf, (size_t) n);
        return 0;
    }
    if (strcmp(method, "stream") == 0) {
        struct echo_state *st = calloc(1, sizeof(*st));
        if (st == NULL || (st->buf = malloc(ECHO_BUF)) == NULL) {
            free(st);
            return -ENOMEM;
        }
        hostbus_chan_set_data(chan, st);
        return 0;
    }
    struct job *j = calloc(1, sizeof(*j));
    if (j == NULL)
        return -ENOMEM;
    j->chan = chan;
    if (strcmp(method, "sleep") == 0) {
        j->kind = 0;
        j->slept = json_uint(params, len, "ms", 10);
        j->due_ms = now_ms() + j->slept;
    } else if (strcmp(method, "tick") == 0) {
        j->kind = 1;
        j->interval_ms = json_uint(params, len, "interval_ms", 10);
        j->remaining = json_uint(params, len, "count", 3);
        j->due_ms = now_ms();
    } else if (strcmp(method, "flood") == 0) {
        j->kind = 2;
        j->remaining = json_uint(params, len, "count", 1000);
        j->size = json_uint(params, len, "size", 64);
        if (j->size > 128)
            j->size = 128;
        j->due_ms = now_ms();
    } else {
        free(j);
        return -ENOSYS;
    }
    pthread_mutex_lock(&P.lock);
    add_job(j);
    pthread_mutex_unlock(&P.lock);
    return 0;
}

static void echo_request(void *ctx, struct hostbus_chan *chan, uint32_t id, const char *method,
        const void *params, size_t len) {
    (void) ctx;
    (void) params;
    (void) len;
    struct echo_state *st = hostbus_chan_data(chan);
    if (strcmp(method, "count") == 0 && st) {
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "{\"bytes\":%llu}", (unsigned long long) st->total);
        hostbus_reply(chan, id, buf, (size_t) n);
    } else {
        hostbus_fail(chan, id, ENOSYS, "no-service", "unknown request");
    }
}

static void echo_data(void *ctx, struct hostbus_chan *chan, const void *buf, size_t len, bool eof) {
    (void) ctx;
    struct echo_state *st = hostbus_chan_data(chan);
    if (st == NULL)
        return;
    if (len > ECHO_BUF - st->len) {
        hostbus_close(chan, EPROTO); // the guest exceeded its credit
        return;
    }
    memcpy(st->buf + st->len, buf, len);
    st->len += len;
    st->total += len;
    if (eof)
        st->guest_eof = true;
    echo_flush(chan, st);
}

static void echo_writable(void *ctx, struct hostbus_chan *chan) {
    (void) ctx;
    struct echo_state *st = hostbus_chan_data(chan);
    if (st) {
        echo_flush(chan, st);
        return;
    }
    pthread_mutex_lock(&P.lock);
    for (struct job *j = P.jobs; j; j = j->next) {
        if (j->chan == chan && j->blocked) {
            j->blocked = false;
            pthread_cond_signal(&P.cond);
        }
    }
    pthread_mutex_unlock(&P.lock);
}

static void echo_cancel(void *ctx, struct hostbus_chan *chan, uint32_t id) {
    (void) ctx;
    (void) chan;
    (void) id;
    atomic_fetch_add(&test_stats.canceled, 1);
}

static void echo_close(void *ctx, struct hostbus_chan *chan, int reason) {
    (void) ctx;
    atomic_fetch_add(&test_stats.closed, 1);
    if (reason == HOSTBUS_CLOSE_PEER_GONE)
        atomic_fetch_add(&test_stats.peer_gone, 1);
    if (reason == HOSTBUS_CLOSE_TIMEOUT)
        atomic_fetch_add(&test_stats.timeouts, 1);
    pthread_mutex_lock(&P.lock);
    for (struct job **pp = &P.jobs; *pp;) {
        if ((*pp)->chan == chan) {
            struct job *j = *pp;
            *pp = j->next;
            hostbus_chan_release(j->chan);
            free(j);
        } else {
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&P.lock);
    struct echo_state *st = hostbus_chan_data(chan);
    if (st) {
        free(st->buf);
        free(st);
        hostbus_chan_set_data(chan, NULL);
    }
}

static void echo_lifecycle(void *ctx, int event) {
    (void) ctx;
    if (event == HOSTBUS_SUSPEND)
        atomic_fetch_add(&test_stats.suspends, 1);
    else
        atomic_fetch_add(&test_stats.resumes, 1);
}

static const struct hostbus_method echo_methods[] = {
    {"ping", HOSTBUS_CALL},
    {"sleep", HOSTBUS_CALL},
    {"hang", HOSTBUS_CALL},
    {"stats", HOSTBUS_CALL},
    {"stream", HOSTBUS_STREAM},
    {"tick", HOSTBUS_EVENTS},
    {"flood", HOSTBUS_EVENTS},
};

static const struct hostbus_service_ops echo_ops = {
    .open = echo_open,
    .request = echo_request,
    .data = echo_data,
    .writable = echo_writable,
    .cancel = echo_cancel,
    .close = echo_close,
    .lifecycle = echo_lifecycle,
};

static const struct hostbus_service echo_service = {
    .name = "test.echo",
    .version = 1,
    .capabilities = "[\"echo\",\"tick\",\"flood\"]",
    .methods = echo_methods,
    .n_methods = sizeof(echo_methods) / sizeof(echo_methods[0]),
    .ops = &echo_ops,
    .flags = HOSTBUS_SVC_MANUAL_CREDIT,
};

int test_echo_register(void) {
    (void) job_remove_chan;
    return hostbus_register(&echo_service);
}

// ---- recording policy ----

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static bool rule_matches(const char *list, const struct hostbus_policy_request *r) {
    if (list == NULL || *list == 0)
        return false;
    char rule[256];
    if (r->request)
        snprintf(rule, sizeof(rule), "%s/%s/%s", r->service, r->method, r->request);
    else
        snprintf(rule, sizeof(rule), "%s/%s", r->service, r->method);
    size_t n = strlen(rule);
    for (const char *p = list; p && *p;) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t) (end - p) : strlen(p);
        if (len == n && strncmp(p, rule, n) == 0)
            return true;
        p = end ? end + 1 : NULL;
    }
    return false;
}

struct defer_job {
    uint64_t token;
    unsigned ms;
};

static void *defer_thread(void *arg) {
    struct defer_job *job = arg;
    if (job->ms) {
        struct timespec ts = {job->ms / 1000, (long) (job->ms % 1000) * 1000000};
        nanosleep(&ts, NULL);
    }
    hostbus_policy_complete(job->token, HOSTBUS_ALLOW);
    free(job);
    return NULL;
}

static unsigned defer_rng = 12345;

// -1: complete synchronously; otherwise a delay in ms for a thread.
static int defer_delay(void) {
    const char *mode = getenv("HOSTBUS_TEST_DEFER_MS");
    if (mode != NULL && strcmp(mode, "sync") == 0)
        return -1;
    if (mode != NULL && *mode && strcmp(mode, "random") != 0)
        return atoi(mode);
    defer_rng = defer_rng * 1103515245u + 12345u;
    unsigned r = (defer_rng >> 16) % 24;
    return r < 3 ? -1 : (int) (r - 3); // sync, or 0 to 20 ms
}

static void log_line(const char *env, const char *line) {
    const char *path = getenv(env);
    if (path == NULL || *path == 0)
        return;
    pthread_mutex_lock(&log_lock);
    FILE *f = fopen(path, "a");
    if (f) {
        fputs(line, f);
        fclose(f);
    }
    pthread_mutex_unlock(&log_lock);
}

int test_policy(void *ctx, const struct hostbus_policy_request *r) {
    (void) ctx;
    atomic_fetch_add(&test_stats.policy_calls, 1);
    int d = HOSTBUS_ALLOW;
    if (rule_matches(getenv("HOSTBUS_TEST_DENY"), r))
        d = HOSTBUS_DENY;
    else if (rule_matches(getenv("HOSTBUS_TEST_DEFER"), r))
        d = HOSTBUS_DEFER;
    char line[512];
    snprintf(line, sizeof(line), "policy %s %s %s %s %s pid=%d uid=%u exe=%s\n",
            d == HOSTBUS_ALLOW ? "allow" : d == HOSTBUS_DENY ? "deny" : "defer",
            r->service, r->method, r->operation, r->request ? r->request : "-",
            r->caller->pid, r->caller->uid, r->caller->exe[0] ? r->caller->exe : "-");
    log_line("HOSTBUS_TEST_POLICY_LOG", line);
    if (d == HOSTBUS_DEFER) {
        int delay = defer_delay();
        if (delay < 0) {
            // Decided before DEFER is returned: the bus must not lose it.
            atomic_fetch_add(&test_stats.sync_decisions, 1);
            hostbus_policy_complete(r->token, HOSTBUS_ALLOW);
            return HOSTBUS_DEFER;
        }
        struct defer_job *job = malloc(sizeof(*job));
        if (job == NULL)
            return HOSTBUS_DENY;
        job->token = r->token;
        job->ms = (unsigned) delay;
        pthread_t t;
        if (pthread_create(&t, NULL, defer_thread, job) != 0) {
            free(job);
            return HOSTBUS_DENY;
        }
        pthread_detach(t);
    }
    return d;
}

static void test_audit(void *ctx, const struct hostbus_audit_record *a) {
    (void) ctx;
    char line[512];
    snprintf(line, sizeof(line), "audit %s %s %s %s decision=%d err=%d in=%llu out=%llu pid=%d\n",
            a->service, a->method, a->operation, a->request ? a->request : "-", a->decision,
            a->err, (unsigned long long) a->bytes_in, (unsigned long long) a->bytes_out,
            a->caller->pid);
    log_line("HOSTBUS_TEST_AUDIT_LOG", line);
}

void test_policy_install(void) {
    hostbus_set_policy(test_policy, NULL);
    hostbus_set_audit(test_audit, NULL);
}

#ifdef HOSTBUS_TEST_AGENT
int test_agent_register(void);
#endif

void hostbus_test_providers_init(void) {
    hostbus_init();
    test_echo_register();
#ifdef HOSTBUS_TEST_AGENT
    if (test_agent_register() != 0)
        fprintf(stderr, "hostbus test: ssh-agent provider failed to start\n");
#endif
    test_policy_install();
}
