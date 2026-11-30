/*
 * memgov_proc.h - process identity on QNX, shared by memgov and memgov-guard.
 *
 * A PID alone does not identify a process: after it exits the number can be given to a new one.
 * memgov keys every limit it sets on (PID, program name, start time) and checks all three before it
 * undoes anything.
 */
#ifndef MEMGOV_PROC_H
#define MEMGOV_PROC_H

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/procfs.h>
#include <sys/resource.h>

#include "memgov_state.h"

/* Program name (basename of /proc/<pid>/exefile). Returns 0, or -1. */
static inline int mg_read_name(int pid, char *out, size_t n) {
    char path[64], buf[PATH_MAX];
    snprintf(path, sizeof path, "/proc/%d/exefile", pid);
    int fd = open(path, O_RDONLY);
    if (fd == -1) return -1;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return -1;
    buf[r] = 0;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == 0)) buf[--r] = 0;
    const char *base = strrchr(buf, '/');
    snprintf(out, n, "%s", base ? base + 1 : buf);
    return out[0] ? 0 : -1;
}

/* Process start time in ns (procfs_info.start_time), or 0 if it cannot be read. */
static inline uint64_t mg_read_start_ns(int pid) {
    static const char *const paths[] = { "/proc/%d/ctl", "/proc/%d/as" };
    for (unsigned k = 0; k < sizeof paths / sizeof paths[0]; ++k) {
        char path[64];
        snprintf(path, sizeof path, paths[k], pid);
        int fd = open(path, O_RDONLY);
        if (fd == -1) continue;
        procfs_info info;
        memset(&info, 0, sizeof info);
        int err = devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL);
        close(fd);
        if (err == EOK && info.pid == pid && info.start_time) return info.start_time;
    }
    return 0;
}

/* The journaled process is still the same one: same program and, if a start time was journaled, the
 * same start time. Fails closed: a journaled start time that cannot be read now does not match. */
static inline int mg_same_process(const mg_state_entry *e) {
    char now_name[MG_STATE_NAME];
    if (mg_read_name(e->pid, now_name, sizeof now_name) != 0 || strcmp(now_name, e->name) != 0) return 0;
    if (!e->start_ns) return 1;
    return mg_read_start_ns(e->pid) == e->start_ns;
}

static inline int mg_lim_resource(int kind) { return kind == MG_LIM_DATA ? RLIMIT_DATA : RLIMIT_FREEMEM; }
static inline uint64_t mg_lim_from(rlim_t v) { return v == RLIM_INFINITY ? MG_LIM_INF : (uint64_t)v; }
static inline rlim_t mg_lim_to(uint64_t v) { return v == MG_LIM_INF ? RLIM_INFINITY : (rlim_t)v; }

typedef struct { int found, restored, gone, changed, failed, damaged, unreadable; } mg_recovery;

/* Restores every journaled limit that is still memgov's on the same process, then removes the
 * journal. An unreadable journal is kept and nothing is touched (fail closed). */
static inline mg_recovery mg_recover_journal(const char *path) {
    mg_recovery r;
    memset(&r, 0, sizeof r);
    static char data[2 * MG_STATE_SLOT];
    int fd = open(path, O_RDONLY);
    if (fd == -1) return r;
    size_t len = 0;
    for (;;) {
        ssize_t k = read(fd, data + len, sizeof data - len);
        if (k <= 0) break;
        len += (size_t)k;
        if (len == sizeof data) break;
    }
    close(fd);
    static mg_state_entry e[MG_STATE_MAX];
    uint64_t seq = 0;
    int n = mg_state_read(data, len, e, MG_STATE_MAX, &seq, &r.damaged);
    if (n < 0) { r.unreadable = 1; return r; }
    r.found = n;
    for (int i = 0; i < n; ++i) {
        int res = mg_lim_resource(e[i].kind);
        struct rlimit old;
        if (prlimit(e[i].pid, res, NULL, &old) == -1) { r.gone++; continue; }
        uint64_t target = 0;
        int what = mg_state_restore_target(&e[i], mg_same_process(&e[i]), mg_lim_from(old.rlim_cur), mg_lim_from(old.rlim_max), &target);
        if (what == MG_RESTORE_GONE) { r.gone++; continue; }
        if (what == MG_RESTORE_CHANGED) { r.changed++; continue; }
        struct rlimit nw = old;
        nw.rlim_cur = mg_lim_to(target);
        if (prlimit(e[i].pid, res, &nw, NULL) == 0) r.restored++; else r.failed++;
    }
    unlink(path);
    return r;
}

#endif
