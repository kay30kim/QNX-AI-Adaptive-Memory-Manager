/*
 * mg_util.h - portable helpers for memgov-agent and memgov-supervisor (QNX and Windows/MinGW):
 * monotonic time, crash-safe file replacement, CRC-checked knowledge files, and a bounded line
 * splitter for NDJSON streams.
 */
#ifndef MG_UTIL_H
#define MG_UTIL_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../memgov/memgov_state.h"     /* mg_crc32 */

static inline uint64_t mgu_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static inline uint64_t mgu_now_ms(void) { return mgu_now_ns() / 1000000ull; }

/* Wall-clock time as ISO 8601 UTC (knowledge records, reports). */
static inline void mgu_wall_iso(char *out, size_t n) {
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

static inline void mgu_sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

/* Reads a whole (small) file. Returns its length (buf NUL-terminated) or -1. */
static inline long mgu_read_file(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    int more = fgetc(f) != EOF;
    fclose(f);
    if (more) return -1;                /* larger than the caller allows: treat as unreadable */
    buf[n] = 0;
    return (long)n;
}

/* Replaces path with data so that a crash leaves either the old or the new file, never a mix:
 * write a temporary file, flush it to disk, rename it over the old one. */
static inline int mgu_write_atomic(const char *path, const char *data, size_t len) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
#ifdef _WIN32
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = fwrite(data, 1, len, f) == len;
    ok = fflush(f) == 0 && ok;
    ok = _commit(_fileno(f)) == 0 && ok;
    fclose(f);
    if (!ok) { remove(tmp); return -1; }
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { remove(tmp); return -1; }
    return 0;
#else
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd == -1) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) { close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
#endif
}

/* Knowledge files: "<body>crc32 <hex>\n", the CRC over the body. Write appends it; read checks and
 * strips it. A damaged file reads as missing (-2), so it is never trusted. */
static inline int mgu_kb_write(const char *path, char *body, size_t len, size_t cap) {
    if (len + 20 >= cap) return -1;
    uint32_t crc = mg_crc32(body, len);
    int k = snprintf(body + len, cap - len, "crc32 %08x\n", crc);
    int r = mgu_write_atomic(path, body, len + (size_t)k);
    body[len] = 0;
    return r;
}

static inline long mgu_kb_read(const char *path, char *buf, size_t cap) {
    long n = mgu_read_file(path, buf, cap);
    if (n < 0) return -1;
    if (n < 15) return -2;
    char *line = buf + n - 1;           /* the last line, without its newline */
    if (*line != '\n') return -2;
    *line = 0;
    char *start = strrchr(buf, '\n');
    start = start ? start + 1 : buf;
    if (strncmp(start, "crc32 ", 6) != 0) return -2;
    uint32_t want = (uint32_t)strtoul(start + 6, NULL, 16);
    size_t body = (size_t)(start - buf);
    if (mg_crc32(buf, body) != want) return -2;
    buf[body] = 0;
    return (long)body;
}

/* Bounded line splitter: feed bytes, get whole lines through the callback. A line longer than the
 * buffer is dropped (counted), never split into fragments that could parse as something else. */
typedef struct {
    char *buf;
    size_t cap, len;
    int skipping;
    unsigned long dropped;
} mgu_lines;

static inline void mgu_lines_init(mgu_lines *l, char *buf, size_t cap) { l->buf = buf; l->cap = cap; l->len = 0; l->skipping = 0; l->dropped = 0; }

static inline void mgu_lines_feed(mgu_lines *l, const char *data, size_t n, void (*cb)(void *ctx, char *line, size_t len), void *ctx) {
    for (size_t i = 0; i < n; ++i) {
        char c = data[i];
        if (c == '\n') {
            if (!l->skipping && l->len) {
                if (l->buf[l->len - 1] == '\r') l->len--;
                l->buf[l->len] = 0;
                cb(ctx, l->buf, l->len);
            }
            l->len = 0;
            l->skipping = 0;
            continue;
        }
        if (l->skipping) continue;
        if (l->len + 1 >= l->cap) { l->skipping = 1; l->len = 0; l->dropped++; continue; }
        l->buf[l->len++] = c;
    }
}

static inline void mgu_hex64(uint64_t v, char out[17]) { snprintf(out, 17, "%016llx", (unsigned long long)v); }
static inline uint64_t mgu_parse_hex64(const char *s) { return (uint64_t)strtoull(s, NULL, 16); }

/* Wilson score interval lower bound for k successes in n trials at z (1.96 = 95%). */
static inline double mgu_wilson_lower(unsigned k, unsigned n, double z) {
    if (!n) return 0;
    double p = (double)k / n, z2 = z * z, den = 1 + z2 / n;
    double centre = p + z2 / (2 * n);
    double rad = z * __builtin_sqrt((p * (1 - p) + z2 / (4 * n)) / n);
    return (centre - rad) / den;
}

#endif
