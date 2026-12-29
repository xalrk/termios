#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void) {
    char n[64]; struct stat s;
    mkdir("/tmp/b", 0755); mkdir("/tmp/b/c", 0755);
    for (int round = 0; round < 3; round++) {
        double t = now();
        for (int i = 0; i < 2000; i++) { sprintf(n, "/tmp/b/c/f%d", i); close(open(n, O_CREAT | O_WRONLY, 0644)); }
        double a = now();
        for (int k = 0; k < 10; k++) for (int i = 0; i < 2000; i++) { sprintf(n, "/tmp/b/c/f%d", i); close(open(n, O_RDONLY)); }
        double b = now();
        for (int k = 0; k < 10; k++) for (int i = 0; i < 2000; i++) { sprintf(n, "/tmp/b/c/f%d", i); stat(n, &s); }
        double c = now();
        for (int i = 0; i < 2000; i++) { sprintf(n, "/tmp/b/c/f%d", i); unlink(n); }
        double d = now();
        printf("create %.1f us a file, open %.1f us a call, stat %.1f us a call, unlink %.1f us a file\n", (a - t) / 2000 * 1e6, (b - a) / 20000 * 1e6, (c - b) / 20000 * 1e6, (d - c) / 2000 * 1e6);
    }
    return 0;
}
