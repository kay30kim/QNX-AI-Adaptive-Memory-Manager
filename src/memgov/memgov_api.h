/*
 * memgov_api.h - the /dev/memgov interface, shared by memgov, memgovctl and libmemgov.
 *
 * Every message is a devctl() on a file descriptor opened on /dev/memgov.
 * Sizes are exact bytes. Tiers are RLIMIT_FREEMEM values in tenths of a percent of total RAM
 * (0 = unlimited).
 */
#ifndef MEMGOV_API_H
#define MEMGOV_API_H

#include <stdint.h>
#include <devctl.h>
#include <sys/siginfo.h>

#define MEMGOV_PATH        "/dev/memgov"
#define MEMGOV_API_VERSION 4

/* Pressure levels, in order of severity. */
enum memgov_level { MEMGOV_LEVEL_OK = 0, MEMGOV_LEVEL_LOW = 1, MEMGOV_LEVEL_CRITICAL = 2 };

/* Memory classes. UNMANAGED processes are observed but never changed. */
enum memgov_class {
    MEMGOV_CLASS_CRITICAL = 0,
    MEMGOV_CLASS_NORMAL = 1,
    MEMGOV_CLASS_BACKGROUND = 2,
    MEMGOV_CLASS_UNMANAGED = 3,
    MEMGOV_CLASS_COUNT = 4
};

/* DCMD_MEMGOV_SUBSCRIBE: be told when the pressure level changes.
 * Register the event first with MsgRegisterEvent(&event, fd). If the event is updateable
 * (SIGEV_MAKE_UPDATEABLE), its value carries the new level, or MEMGOV_EVENT_RECLAIM when memgov
 * asks this process to release memory it declared reclaimable (see DCMD_MEMGOV_RECLAIM_INFO). */
#define MEMGOV_EVENT_RECLAIM 16
typedef struct {
    struct sigevent event;
    char name[32];          /* shown in telemetry; defaults to the executable name */
    uint32_t flags;         /* reserved, 0 */
} memgov_subscribe_t;

/* DCMD_MEMGOV_STATUS */
typedef struct {
    uint32_t version;       /* MEMGOV_API_VERSION */
    uint32_t level;         /* enum memgov_level */
    uint64_t t_ns;          /* CLOCK_MONOTONIC */
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t seq;           /* sequence number of the next telemetry record */
    uint32_t tracked;       /* processes observed */
    uint32_t subscribers;
    uint32_t tier[MEMGOV_CLASS_COUNT];
    uint32_t dry_run;       /* 1: decisions are logged, never applied */
    uint32_t interval_ms;   /* sampling period */
    int32_t pid;            /* memgov's own pid */
    uint32_t lease_active;  /* a host controller holds the lease */
    char lease_holder[16];
    char lease_mode[16];    /* e.g. "advisor", "solver" */
    uint32_t lease_ms_left;
    uint32_t fallbacks;     /* leases lost or released so far */
} memgov_status_t;

/* DCMD_MEMGOV_REPORT: a subscriber reports what it did or how it is doing. An item with the key
 * "reclaimable" declares how many bytes it holds that it could release on request now (idle cache,
 * not its working set); memgov only asks processes that declared some. */
#define MEMGOV_REPORT_ITEMS 6
typedef struct {
    uint64_t released_bytes;            /* memory given back since the last report */
    uint32_t count;                     /* items used */
    struct { char key[16]; int64_t value; } item[MEMGOV_REPORT_ITEMS];
} memgov_report_t;

/* Result of a SET request. result is 0 when accepted (or would be, in dry-run), else an errno. */
typedef struct {
    int32_t result;
    uint32_t applied;       /* 1 if limits were changed */
    char message[120];
} memgov_result_t;

/* DCMD_MEMGOV_SET_PROC: change one process's class and/or data cap. */
#define MEMGOV_UNCHANGED (-1)
typedef struct {
    int32_t pid;
    int32_t cls;            /* enum memgov_class, or MEMGOV_UNCHANGED */
    int64_t cap_bytes;      /* RLIMIT_DATA cap; 0 removes it; MEMGOV_UNCHANGED keeps it */
    uint32_t dry_run;
    char source[16];        /* who asks: "manual", "optimizer", ... */
    char reason[120];
} memgov_set_proc_t;
typedef union { memgov_set_proc_t in; memgov_result_t out; } memgov_set_proc_msg_t;

/* DCMD_MEMGOV_SET_TIER: change a class's RLIMIT_FREEMEM tier (normal or background only). */
typedef struct {
    int32_t cls;
    uint32_t tier;
    uint32_t dry_run;
    char source[16];
    char reason[120];
} memgov_set_tier_t;
typedef union { memgov_set_tier_t in; memgov_result_t out; } memgov_set_tier_msg_t;

/* DCMD_MEMGOV_LEASE: a host controller says it is alive and in control (renew about every second).
 * While the lease is valid its tier and cap changes stand. When it expires (the controller hung,
 * crashed or lost the link) or is released (ms = 0), memgov falls back to its own rules: tiers go
 * back to the configured values and remote caps are removed. */
typedef struct {
    uint32_t ms;            /* lease length; 0 releases it */
    char holder[16];        /* e.g. "studio" */
    char mode[16];          /* what is in control: "advisor", "solver", ... */
} memgov_lease_t;
typedef union { memgov_lease_t in; memgov_result_t out; } memgov_lease_msg_t;

/* DCMD_MEMGOV_STREAM: switch this open file to telemetry mode. read() then blocks until new
 * NDJSON records exist. The value is how many past records to replay first (0 = only new ones). */
typedef struct { uint32_t backlog; } memgov_stream_t;

#define DCMD_MEMGOV_SUBSCRIBE __DIOT(_DCMD_MISC, 0x40, memgov_subscribe_t)
#define DCMD_MEMGOV_STATUS    __DIOF(_DCMD_MISC, 0x41, memgov_status_t)
#define DCMD_MEMGOV_REPORT    __DIOT(_DCMD_MISC, 0x42, memgov_report_t)
#define DCMD_MEMGOV_SET_PROC  __DIOTF(_DCMD_MISC, 0x43, memgov_set_proc_msg_t)
#define DCMD_MEMGOV_SET_TIER  __DIOTF(_DCMD_MISC, 0x44, memgov_set_tier_msg_t)
#define DCMD_MEMGOV_STREAM    __DIOT(_DCMD_MISC, 0x45, memgov_stream_t)
#define DCMD_MEMGOV_LEASE     __DIOTF(_DCMD_MISC, 0x46, memgov_lease_msg_t)

/* DCMD_MEMGOV_POLICY: the caller's own memory policy, refreshed for this request (memgov re-reads
 * the caller's program name and applies its rules first, so a process that asks right after exec
 * gets its real class). A budget-aware process sizes its working set to fit cap_bytes (or
 * budget_bytes). In dry-run nothing is enforced: enforced is 0 and budget/cap read 0. */
typedef struct {
    int32_t cls;            /* enum memgov_class */
    uint32_t level;         /* enum memgov_level */
    uint32_t tier;          /* RLIMIT_FREEMEM in force, tenths of a percent (0 = none) */
    uint32_t enforced;      /* 0 in dry-run */
    uint64_t budget_bytes;  /* the rule's budget (0 = none) */
    uint64_t cap_bytes;     /* RLIMIT_DATA cap in force now (0 = none); may be tighter than the budget */
    uint64_t private_bytes; /* the caller's private memory as memgov reads it now */
    uint64_t grant_bytes;   /* granted on top of the budget, still in force (0 = none) */
} memgov_policy_t;
#define DCMD_MEMGOV_POLICY    __DIOF(_DCMD_MISC, 0x47, memgov_policy_t)

/* DCMD_MEMGOV_REQUEST: admission before a large allocation. The caller asks for `bytes` more than it
 * holds now and says the least that is still useful. memgov replies when it can:
 *   - at once if free RAM above the reserve (grant.reserve_pct), minus what earlier grants promised
 *     and is not used yet, covers the request;
 *   - otherwise after asking cooperative processes to release memory they declared reclaimable;
 *     their release counts only as far as their private memory really dropped (verified credit);
 *   - at timeout_ms with whatever fits, if that is at least min_bytes.
 * A process with a budget gets it raised by the grant for hold_ms, then back. A process without
 * one is not capped by it: the grant is permission, the memory was made free for it.
 * bytes = 0 gives back a grant held. One request per process at a time. */
typedef struct {
    uint64_t bytes;             /* wanted, beyond what the process holds now */
    uint64_t min_bytes;         /* useful minimum: less than this is a refusal */
    uint32_t timeout_ms;        /* 10..10000 */
    uint32_t hold_ms;           /* how long a grant lasts, 0 = 60000; at most 600000 */
} memgov_request_t;
typedef struct {
    int32_t result;             /* 0 granted (granted_bytes may be less than asked), else an errno */
    uint32_t id;
    uint64_t granted_bytes;
    uint64_t limit_bytes;       /* RLIMIT_DATA in force after it (0 = none) */
    uint64_t reclaimed_bytes;   /* verified release by other processes credited to this request */
    uint32_t wait_ms;
    uint32_t donors;            /* processes asked to release memory */
    char message[96];
} memgov_grant_t;
typedef union { memgov_request_t in; memgov_grant_t out; } memgov_request_msg_t;
#define DCMD_MEMGOV_REQUEST   __DIOTF(_DCMD_MISC, 0x48, memgov_request_msg_t)

/* DCMD_MEMGOV_RECLAIM_INFO: after a MEMGOV_EVENT_RECLAIM, what memgov asks the caller to release.
 * id 0: nothing is pending. */
typedef struct {
    uint32_t id;
    uint32_t deadline_ms;       /* time left to acknowledge */
    uint64_t bytes;
} memgov_reclaim_t;
#define DCMD_MEMGOV_RECLAIM_INFO __DIOF(_DCMD_MISC, 0x49, memgov_reclaim_t)

/* DCMD_MEMGOV_RECLAIM_ACK: what the caller released for request id (0 if it could not: it may
 * refuse or release less). memgov then reads its private memory: only the drop is credited. */
typedef struct {
    uint32_t id;
    uint32_t refused;           /* 1: nothing released on purpose (e.g. the memory is in use) */
    uint64_t released_bytes;
} memgov_ack_t;
#define DCMD_MEMGOV_RECLAIM_ACK  __DIOT(_DCMD_MISC, 0x4a, memgov_ack_t)

/* Guarded live-controller batch. Preflight uses current identities and a fresh
 * guest monotonic timestamp. Four cap changes bound a single transaction. */
#define MEMGOV_LIVE_CAPS 4
typedef struct {
    uint64_t sample_ns, governor_start_ns, free_floor;
    uint32_t expected_normal, expected_background, normal, background, count;
    struct { int32_t pid, cls; uint64_t start_ns, expected_cap, cap; } caps[MEMGOV_LIVE_CAPS];
} memgov_live_plan_t;
typedef union { memgov_live_plan_t in; memgov_result_t out; } memgov_live_plan_msg_t;
#define DCMD_MEMGOV_LIVE_PLAN __DIOTF(_DCMD_MISC, 0x4b, memgov_live_plan_msg_t)

#endif
