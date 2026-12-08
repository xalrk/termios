// The resident size of /proc/self/statm, stat (field 24) and status
// (VmRSS) counts the pages written: a mapping only reserved adds nothing,
// and writing half of it adds that half. iSH gave 0 in each.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long statm_resident(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    long size = -1, resident = -1;
    if (f == NULL || fscanf(f, "%ld %ld", &size, &resident) != 2)
        resident = -1;
    if (f)
        fclose(f);
    return resident;
}

static long stat_rss(void) {
    FILE *f = fopen("/proc/self/stat", "r");
    char buf[1024] = "";
    if (f == NULL)
        return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    // Fields after the command name, from field 3 on.
    char *p = strrchr(buf, ')');
    if (p == NULL)
        return -1;
    p += 2;
    for (int field = 3; field < 24; field++) {
        p = strchr(p, ' ');
        if (p == NULL)
            return -1;
        p++;
    }
    return atol(p);
}

static long status_rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long kb = -1;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "VmRSS:", 6) == 0)
            kb = atol(line + 6);
    }
    if (f)
        fclose(f);
    return kb;
}

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    const long pages = 256;
    char what[160];

    long before = statm_resident();
    snprintf(what, sizeof(what), "statm gives a resident size (%ld pages)", before);
    check(before > 0, what);
    long rss = stat_rss();
    // Linux's stat may lag behind statm, down to 0 for a small process: its
    // counts are kept per CPU and summed only roughly there.
    snprintf(what, sizeof(what), "and stat one no larger (%ld pages)", rss);
    check(rss >= 0 && rss <= before + 8, what);
    long kb = status_rss_kb();
    snprintf(what, sizeof(what), "and status as VmRSS (%ld kB)", kb);
    check(kb > 0 && labs(kb - before * page / 1024) <= 8 * page / 1024, what);

    char *map = mmap(NULL, pages * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED)
        return 1;
    long mapped = statm_resident();
    snprintf(what, sizeof(what), "a mapping not written adds nothing (%+ld pages)", mapped - before);
    check(mapped - before < 8, what);
    for (long i = 0; i < pages / 2; i++)
        map[i * page] = 1;
    long written = statm_resident();
    snprintf(what, sizeof(what), "writing %ld of its pages adds them (%+ld pages)", pages / 2, written - mapped);
    check(written - mapped >= pages / 2 && written - mapped < pages / 2 + 8, what);
    munmap(map, pages * page);
    long unmapped = statm_resident();
    snprintf(what, sizeof(what), "unmapping it takes them away (%+ld pages)", unmapped - written);
    check(written - unmapped >= pages / 2 && written - unmapped < pages / 2 + 8, what);

    printf("proc-rss: %d failure(s)\n", failures);
    return failures != 0;
}
