/*
 * libmemgov.h - minimal client library for memgov, header-only C.
 *
 *   memgov_client_t c;
 *   if (memgov_connect(&c, "nav-cache") == 0) {        // fails harmlessly if memgov is not running
 *       int level = memgov_wait(&c, 100);              // sleep up to 100 ms, wake on a warning
 *       if (level >= MEMGOV_LEVEL_LOW) { drop_caches(); memgov_report(&c, released, 0, NULL, NULL); }
 *   }
 *   memgov_disconnect(&c);
 *
 * Warnings arrive as pulses on a private channel, registered with MsgRegisterEvent() so memgov can
 * deliver them with MsgDeliverEvent(). The pulse value carries the new level.
 */
#ifndef LIBMEMGOV_H
#define LIBMEMGOV_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>

#include "../memgov/memgov_api.h"

#define MEMGOV_PULSE_CODE (_PULSE_CODE_MINAVAIL + 7)

typedef struct {
    int fd;                 /* /dev/memgov, -1 if not connected */
    int chid, coid;         /* private channel that receives warnings */
    struct sigevent event;
    int level;              /* last known level */
} memgov_client_t;

static inline void memgov_disconnect(memgov_client_t *c) {
    if (c->fd != -1) { MsgUnregisterEvent(&c->event); close(c->fd); }
    if (c->coid != -1) ConnectDetach(c->coid);
    if (c->chid != -1) ChannelDestroy(c->chid);
    c->fd = c->coid = c->chid = -1;
}

/* Current level from memgov, or -1. */
static inline int memgov_level(memgov_client_t *c) {
    if (c->fd == -1) return -1;
    memgov_status_t s;
    if (devctl(c->fd, DCMD_MEMGOV_STATUS, &s, sizeof s, NULL) != EOK) return -1;
    c->level = (int)s.level;
    return c->level;
}

/* Connects and subscribes. Returns 0, or -1 with errno (e.g. ENOENT when memgov is not running). */
static inline int memgov_connect(memgov_client_t *c, const char *name) {
    memset(c, 0, sizeof *c);
    c->fd = c->chid = c->coid = -1;
    c->level = MEMGOV_LEVEL_OK;
    c->chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (c->chid == -1) return -1;
    c->coid = ConnectAttach(0, 0, c->chid, _NTO_SIDE_CHANNEL, _NTO_COF_CLOEXEC);
    if (c->coid == -1) { int e = errno; memgov_disconnect(c); errno = e; return -1; }
    int fd = open(MEMGOV_PATH, O_RDWR);
    if (fd == -1) { int e = errno; memgov_disconnect(c); errno = e; return -1; }
    SIGEV_PULSE_INIT(&c->event, c->coid, SIGEV_PULSE_PRIO_INHERIT, MEMGOV_PULSE_CODE, 0);
    SIGEV_MAKE_UPDATEABLE(&c->event);
    if (MsgRegisterEvent(&c->event, fd) == -1) { int e = errno; close(fd); memgov_disconnect(c); errno = e; return -1; }
    c->fd = fd;
    memgov_subscribe_t sub;
    memset(&sub, 0, sizeof sub);
    sub.event = c->event;
    if (name) snprintf(sub.name, sizeof sub.name, "%s", name);
    int err = devctl(fd, DCMD_MEMGOV_SUBSCRIBE, &sub, sizeof sub, NULL);
    if (err != EOK) { memgov_disconnect(c); errno = err; return -1; }
    memgov_level(c);
    return 0;
}

/* Waits up to timeout_ms for a warning (0 = just check). Returns the new level if one arrived,
 * or -1 if none did. When not connected it simply sleeps. */
static inline int memgov_wait(memgov_client_t *c, unsigned timeout_ms) {
    /* returns MEMGOV_EVENT_RECLAIM (not a level) when memgov asks for memory back */
    if (c->fd == -1) {
        struct timespec ts = { timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L };
        if (timeout_ms) nanosleep(&ts, NULL);
        return -1;
    }
    uint64_t ns = (uint64_t)timeout_ms * 1000000ull;
    struct _pulse p;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
    if (MsgReceivePulse(c->chid, &p, sizeof p, NULL) == -1) return -1;
    if (p.code != MEMGOV_PULSE_CODE) return -1;
    if (p.value.sival_int == MEMGOV_EVENT_RECLAIM) return MEMGOV_EVENT_RECLAIM;
    c->level = p.value.sival_int;
    return c->level;
}

/* Reports released bytes and up to MEMGOV_REPORT_ITEMS named counters. */
/* The calling process's own policy (class, tier, budget, cap in force, level). No subscription is
 * needed. Returns 0, or -1 if memgov is not running. A budget-aware process sizes its working set
 * from cap_bytes (or budget_bytes) minus private_bytes. */
static inline int memgov_my_policy(memgov_policy_t *out) {
    int fd = open(MEMGOV_PATH, O_RDONLY);
    if (fd == -1) return -1;
    int err = devctl(fd, DCMD_MEMGOV_POLICY, out, sizeof *out, NULL);
    close(fd);
    if (err != EOK) { errno = err; return -1; }
    return 0;
}

static inline int memgov_report(memgov_client_t *c, uint64_t released, int count, const char *const *keys, const int64_t *values) {
    if (c->fd == -1) return -1;
    memgov_report_t r;
    memset(&r, 0, sizeof r);
    r.released_bytes = released;
    if (count > MEMGOV_REPORT_ITEMS) count = MEMGOV_REPORT_ITEMS;
    for (int i = 0; i < count; ++i) {
        snprintf(r.item[i].key, sizeof r.item[i].key, "%s", keys[i]);
        r.item[i].value = values[i];
    }
    r.count = (uint32_t)(count < 0 ? 0 : count);
    int err = devctl(c->fd, DCMD_MEMGOV_REPORT, &r, sizeof r, NULL);
    if (err != EOK) { errno = err; return -1; }
    return 0;
}

/* Admission: ask for `bytes` more than held now, at least min_bytes useful (DCMD_MEMGOV_REQUEST).
 * Blocks until memgov answers (at most about timeout_ms). Returns 0 with *out filled when granted
 * (out->granted_bytes may be less than asked), or -1 with errno (EAGAIN: not enough RAM could be
 * made free in time; ENOENT: memgov is not running). bytes = 0 gives back a grant. */
static inline int memgov_request(uint64_t bytes, uint64_t min_bytes, unsigned timeout_ms, unsigned hold_ms, memgov_grant_t *out) {
    int fd = open(MEMGOV_PATH, O_RDWR);
    if (fd == -1) return -1;
    memgov_request_msg_t m;
    memset(&m, 0, sizeof m);
    m.in.bytes = bytes;
    m.in.min_bytes = min_bytes;
    m.in.timeout_ms = timeout_ms;
    m.in.hold_ms = hold_ms;
    int err = devctl(fd, DCMD_MEMGOV_REQUEST, &m, sizeof m, NULL);
    close(fd);
    if (err != EOK) { errno = err; return -1; }
    if (out) *out = m.out;
    if (m.out.result != 0) { errno = m.out.result; return -1; }
    return 0;
}

/* Declares how many bytes this process could release on request now (idle cache). */
static inline int memgov_set_reclaimable(memgov_client_t *c, uint64_t bytes) {
    const char *keys[] = { "reclaimable" };
    int64_t vals[] = { (int64_t)bytes };
    return memgov_report(c, 0, 1, keys, vals);
}

/* After MEMGOV_EVENT_RECLAIM: what memgov asks for (id 0 = nothing pending). */
static inline int memgov_reclaim_info(memgov_client_t *c, memgov_reclaim_t *out) {
    if (c->fd == -1) return -1;
    memset(out, 0, sizeof *out);
    int err = devctl(c->fd, DCMD_MEMGOV_RECLAIM_INFO, out, sizeof *out, NULL);
    if (err != EOK) { errno = err; return -1; }
    return 0;
}

/* Tells memgov what was released for request id (refused = 1: nothing, on purpose). */
static inline int memgov_reclaim_ack(memgov_client_t *c, uint32_t id, uint64_t released, int refused) {
    if (c->fd == -1) return -1;
    memgov_ack_t a;
    memset(&a, 0, sizeof a);
    a.id = id;
    a.released_bytes = released;
    a.refused = (uint32_t)(refused != 0);
    int err = devctl(c->fd, DCMD_MEMGOV_RECLAIM_ACK, &a, sizeof a, NULL);
    if (err != EOK) { errno = err; return -1; }
    return 0;
}

#endif
