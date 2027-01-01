#pragma once
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define eq(a, b) (strcmp((a), (b)) == 0)

static inline void fatal(const char *what) {
    perror(what);
    exit(1);
}

static inline void pause_ms(int ms) {
    struct timespec ts = {ms / 1000, ms % 1000 * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

static inline double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static inline bool read_text(const char *path, char *s, size_t cap) {
    FILE *f = fopen(path, "re");
    if (!f)
        return false;
    size_t n = fread(s, 1, cap - 1, f);
    bool ok = feof(f) && !ferror(f) && !memchr(s, 0, n);
    fclose(f);
    if (!ok)
        return false;
    s[n] = 0;
    const char *ws = " \r\n\t\v\f";
    while (n && strchr(ws, s[n - 1]))
        s[--n] = 0;
    size_t start = strspn(s, ws);
    memmove(s, s + start, n - start + 1);
    return true;
}

static inline bool integer(const char *s, long *v) {
    char *end;
    errno = 0;
    *v = strtol(s, &end, 10);
    return end != s && !*end && !errno;
}

static inline bool put_text(const char *path, const char *s) {
    FILE *f = fopen(path, "we");
    if (!f)
        return false;
    int r = fputs(s, f);
    return fclose(f) == 0 && r >= 0;
}

static inline bool put_num(const char *path, long v) {
    char s[48];
    snprintf(s, sizeof s, "%ld\n", v);
    return put_text(path, s);
}
