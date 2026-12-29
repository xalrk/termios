// /proc/PID/stat's vsize and /proc/PID/statm's size and data fields agree
// with VmSize, VmData and VmStk in /proc/PID/status (iSH printed 0 in stat
// and statm, so ps and top showed no virtual size), and status reports
// prctl(PR_SET_NO_NEW_PRIVS) in NoNewPrivs (always 0 before).
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static char *slurp(const char *path, char *buf, size_t size) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return NULL;
    size_t n = fread(buf, 1, size - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

// A "Name:\t<number>" line of status, or -1.
static long long status_field(const char *status, const char *name) {
    const char *p = strstr(status, name);
    if (p == NULL)
        return -1;
    return strtoll(p + strlen(name), NULL, 10);
}

int main(void) {
    static char status[8192], stat[2048], statm[256];
    // Everything is read once first, so that stdio's buffers exist before
    // the reads that are compared.
    slurp("/proc/self/stat", stat, sizeof(stat));
    if (!slurp("/proc/self/status", status, sizeof(status)) || !slurp("/proc/self/stat", stat, sizeof(stat)) ||
            !slurp("/proc/self/statm", statm, sizeof(statm))) {
        printf("cannot read /proc/self\n");
        return 1;
    }
    long long vm_size = status_field(status, "VmSize:"), vm_data = status_field(status, "VmData:"),
        vm_stk = status_field(status, "VmStk:");

    // vsize is field 23; fields after the ")" of the name start at 3.
    char *after = strrchr(stat, ')');
    unsigned long long vsize = 0;
    if (after != NULL) {
        char *field = after + 2;
        for (int i = 3; i < 23 && field != NULL; i++) {
            field = strchr(field, ' ');
            if (field != NULL)
                field++;
        }
        if (field != NULL)
            vsize = strtoull(field, NULL, 10);
    }
    unsigned long long m_size = 0, m_resident = 0, m_shared = 0, m_text = 0, m_lib = 0, m_data = 0;
    sscanf(statm, "%llu %llu %llu %llu %llu %llu", &m_size, &m_resident, &m_shared, &m_text, &m_lib, &m_data);
    long page_kb = sysconf(_SC_PAGESIZE) / 1024;

    // Allow for a few pages of difference: the reads above are separate.
    long long slack_kb = 1024;
    char what[200];
    snprintf(what, sizeof(what), "stat vsize %llu kB is VmSize %lld kB", vsize / 1024, vm_size);
    check(vm_size > 0 && llabs((long long) (vsize / 1024) - vm_size) <= slack_kb, what);
    snprintf(what, sizeof(what), "statm size %llu kB is VmSize %lld kB", m_size * page_kb, vm_size);
    check(vm_size > 0 && llabs((long long) (m_size * page_kb) - vm_size) <= slack_kb, what);
    snprintf(what, sizeof(what), "statm data %llu kB is VmData + VmStk %lld kB", m_data * page_kb, vm_data + vm_stk);
    check(vm_data > 0 && llabs((long long) (m_data * page_kb) - (vm_data + vm_stk)) <= slack_kb, what);

    long long before = status_field(status, "NoNewPrivs:");
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("prctl");
        failures++;
    }
    slurp("/proc/self/status", status, sizeof(status));
    long long nnp = status_field(status, "NoNewPrivs:");
    snprintf(what, sizeof(what), "NoNewPrivs goes from %lld to %lld after PR_SET_NO_NEW_PRIVS", before, nnp);
    check(before == 0 && nnp == 1, what);

    printf("proc-vm-fields: %d failure(s)\n", failures);
    return failures != 0;
}
