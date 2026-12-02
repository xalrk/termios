#ifndef HOSTBUS_TEST_PROVIDERS_H
#define HOSTBUS_TEST_PROVIDERS_H

#include <stdatomic.h>
#include "kernel/hostbus.h"

struct test_provider_stats {
    atomic_int opened, closed, peer_gone, canceled, timeouts, eagain;
    atomic_int suspends, resumes, policy_calls, sync_decisions;
};
extern struct test_provider_stats test_stats;

int test_echo_register(void);
int test_policy(void *ctx, const struct hostbus_policy_request *r);
void test_policy_install(void);
void hostbus_test_providers_init(void);

#endif
