/*
 * memgov_state.h - the journal of limits memgov has in force, shared by memgov and memgov-guard.
 * Portable C (no QNX calls), so the host tests check the format, the checksum and the restore rule.
 *
 * Why a journal: memgov changes other processes' soft limits. If it dies without undoing them
 * (SIGKILL, crash), memgov-guard or the next memgov must put back exactly what each process had,
 * and only on the process memgov changed, not on a new process that reuses the PID.
 *
 * Layout: two slots of MG_STATE_SLOT bytes in one file. Each save goes to the other slot than the
 * previous one, so a save torn by a crash leaves the previous record readable. A slot is
 *     MGSTATE <version> <seq> <body bytes> <crc32 of body>\n<body>
 * and each body line is one limit:
 *     <pid> <start_ns> <data|freemem> <applied> <original|inf> <name>
 * applied:  the soft limit memgov set.
 * original: the soft limit the process had before memgov first changed it ("inf" = unlimited).
 * start_ns: when the process started (0 if unknown), so a reused PID is never touched.
 *
 * Ordering rule (memgov.c): a new limit is journaled before it is applied, and a limit is restored
 * before it leaves the journal. A recovery restores an entry only if the process still has exactly
 * the journaled value, so an entry for a limit that was never applied, or that someone else changed
 * since, is left alone.
 */
#ifndef MEMGOV_STATE_H
#define MEMGOV_STATE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MG_STATE_VERSION 3
#define MG_STATE_SLOT    65536
#define MG_STATE_MAX     512                /* entries: 256 processes x 2 limits */
#define MG_STATE_NAME    48
#define MG_LIM_INF       UINT64_MAX         /* unlimited, whatever RLIM_INFINITY is on the target */

enum { MG_LIM_DATA = 0, MG_LIM_FREEMEM = 1 };
static const char *const mg_lim_names[2] __attribute__((unused)) = { "data", "freemem" };

typedef struct {
    int pid;
    uint64_t start_ns;
    int kind;                       /* MG_LIM_DATA or MG_LIM_FREEMEM */
    uint64_t applied;               /* soft limit memgov set */
    uint64_t orig;                  /* soft limit before memgov (MG_LIM_INF = unlimited) */
    char name[MG_STATE_NAME];
} mg_state_entry;

static inline uint32_t mg_crc32(const void *data, size_t n) {
    const unsigned char *p = (const unsigned char *)data;
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* Formats one slot (header + body). Returns its length, or 0 if it does not fit in cap. */
static inline size_t mg_state_format(char *buf, size_t cap, uint64_t seq, const mg_state_entry *e, int n) {
    if (cap > MG_STATE_SLOT) cap = MG_STATE_SLOT;
    static char body[MG_STATE_SLOT];
    size_t len = 0;
    for (int i = 0; i < n; ++i) {
        char orig[24];
        if (e[i].orig == MG_LIM_INF) snprintf(orig, sizeof orig, "inf");
        else snprintf(orig, sizeof orig, "%llu", (unsigned long long)e[i].orig);
        int r = snprintf(body + len, sizeof body - len, "%d %llu %s %llu %s %s\n", e[i].pid, (unsigned long long)e[i].start_ns,
                         mg_lim_names[e[i].kind & 1], (unsigned long long)e[i].applied, orig, e[i].name[0] ? e[i].name : "?");
        if (r < 0 || (size_t)r >= sizeof body - len) return 0;
        len += (size_t)r;
    }
    int h = snprintf(buf, cap, "MGSTATE %d %llu %zu %08x\n", MG_STATE_VERSION, (unsigned long long)seq, len, mg_crc32(body, len));
    if (h < 0 || (size_t)h + len > cap) return 0;
    memcpy(buf + h, body, len);
    return (size_t)h + len;
}

/* Parses one slot. Returns the number of entries (>= 0) if the slot is valid, -1 if it is empty
 * (never written) and -2 if it is damaged (bad header, length or checksum: a torn write). */
static inline int mg_state_parse_slot(const char *slot, size_t len, uint64_t *seq, mg_state_entry *out, int max) {
    if (!len || slot[0] == 0) return -1;
    const char *nl = memchr(slot, '\n', len < 96 ? len : 96);
    if (!nl) return -2;
    char head[96];
    size_t hl = (size_t)(nl - slot);
    memcpy(head, slot, hl);
    head[hl] = 0;
    int version;
    unsigned long long s, blen;
    unsigned crc;
    if (sscanf(head, "MGSTATE %d %llu %llu %x", &version, &s, &blen, &crc) != 4 || version != MG_STATE_VERSION) return -2;
    const char *body = nl + 1;
    size_t avail = len - (hl + 1);
    if (blen > avail || mg_crc32(body, (size_t)blen) != crc) return -2;
    int n = 0;
    const char *p = body, *end = body + blen;
    while (p < end && n < max) {
        const char *le = memchr(p, '\n', (size_t)(end - p));
        if (!le) return -2;
        char line[256];
        size_t ll = (size_t)(le - p) < sizeof line - 1 ? (size_t)(le - p) : sizeof line - 1;
        memcpy(line, p, ll);
        line[ll] = 0;
        p = le + 1;
        int pid, used = 0;
        unsigned long long start, applied;
        char kind[16], orig[24];
        if (sscanf(line, "%d %llu %15s %llu %23s %n", &pid, &start, kind, &applied, orig, &used) != 5 || !used) return -2;
        mg_state_entry *e = &out[n];
        memset(e, 0, sizeof *e);
        e->pid = pid;
        e->start_ns = start;
        if (strcmp(kind, "data") == 0) e->kind = MG_LIM_DATA;
        else if (strcmp(kind, "freemem") == 0) e->kind = MG_LIM_FREEMEM;
        else return -2;
        e->applied = applied;
        if (strcmp(orig, "inf") == 0) e->orig = MG_LIM_INF;
        else { char *x; e->orig = strtoull(orig, &x, 10); if (*x) return -2; }
        snprintf(e->name, sizeof e->name, "%s", line + used);
        n++;
    }
    *seq = s;
    return n;
}

/* Reads a whole journal file (both slots). Returns the entries of the newest valid slot (>= 0),
 * 0 for an empty file, or -1 when no slot is valid although data is there (unreadable: a caller
 * must then touch nothing). *damaged gets the number of torn slots seen. */
static inline int mg_state_read(const char *data, size_t len, mg_state_entry *out, int max, uint64_t *seq, int *damaged) {
    static mg_state_entry tmp[MG_STATE_MAX];
    int best = -1, nonempty = 0;
    uint64_t best_seq = 0;
    *damaged = 0;
    for (int slot = 0; slot < 2; ++slot) {
        size_t off = (size_t)slot * MG_STATE_SLOT;
        if (off >= len) break;
        size_t n = len - off < MG_STATE_SLOT ? len - off : MG_STATE_SLOT;
        uint64_t s = 0;
        int lim = max < MG_STATE_MAX ? max : MG_STATE_MAX;
        int r = mg_state_parse_slot(data + off, n, &s, tmp, lim);
        if (r == -1) continue;
        nonempty++;
        if (r == -2) { (*damaged)++; continue; }
        if (best < 0 || s > best_seq) {
            best = r;
            best_seq = s;
            memcpy(out, tmp, (size_t)r * sizeof *out);
        }
    }
    if (best >= 0) { *seq = best_seq; return best; }
    *seq = 0;
    return nonempty ? -1 : 0;
}

/* What a recovery does with one entry. */
enum { MG_RESTORE_DO = 0, MG_RESTORE_GONE = 1, MG_RESTORE_CHANGED = 2 };
static const char *const mg_restore_names[3] __attribute__((unused)) = { "restored", "gone", "changed" };

/* same_identity: the PID still runs the journaled program and (if a start time was journaled) the
 * same process instance. cur/max: its soft and hard limits now (MG_LIM_INF = unlimited).
 * Restores only memgov's own value, to the original, never above the hard limit. */
static inline int mg_state_restore_target(const mg_state_entry *e, int same_identity, uint64_t cur, uint64_t max, uint64_t *target) {
    if (!same_identity) return MG_RESTORE_GONE;
    if (cur != e->applied) return MG_RESTORE_CHANGED;
    uint64_t t = e->orig;
    if (max != MG_LIM_INF && t > max) t = max;
    *target = t;
    return MG_RESTORE_DO;
}

#endif
