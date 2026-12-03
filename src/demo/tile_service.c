/*
 * tile-service - an elastic, cooperative service for the minimum-RAM experiment.
 *
 * It answers requests that each read --per-req tiles out of a working set of --tiles tiles
 * (--tile-kib each, deterministic content). A cached tile costs a read; a missing tile is computed
 * again (--miss-us of CPU work on top of generating it) and cached if the cache has room. The answer
 * never depends on the cache: the checksum of all answers is the same whatever memory the service
 * had. Only the latency changes, and that is what its service contract judges.
 *
 * It works in cycles of --period-s seconds starting at --phase-s: --lead-s of preparation, then
 * --busy-s of requests (--rate per second, open loop: latency counts from the scheduled time), then
 * idle. Two times are reported per request: service time (from picking the request up to the
 * answer: the CPU a cache miss costs) and end-to-end latency (from its scheduled time, which also
 * carries the platform's timer wake-up jitter). Memory policies (--policy):
 *   static    the cache is whatever fits in the budget memgov gives it (DCMD_MEMGOV_POLICY), fixed
 *   adaptive  at the start of each lead it asks memgov for the rest of its working set
 *             (DCMD_MEMGOV_REQUEST, at least --min-tiles) and fills the cache; at the end of the busy
 *             phase it gives the grant back, keeps the cache and declares it reclaimable; when
 *             memgov asks (MEMGOV_EVENT_RECLAIM) it releases idle tiles with munmap and says how much
 *   greedy    no memgov at all: it caches the whole working set (plain QNX)
 * Every policy fills its cache during the lead, so no policy starts a busy phase cold by design.
 *
 * Usage: tile-service --phase-s N [--period-s 8] [--lead-s 1] [--busy-s 3] [--cycles 6] [--tiles 192]
 *                     [--tile-kib 1024] [--per-req 8] [--rate 25] [--miss-us 2000] [--deadline-ms 5]
 *                     [--min-tiles 16] [--policy static|adaptive|greedy] [--seed N]
 * Prints "@@S key=value ..." once per second and, at the end, one JSON line with the contract
 * numbers (requests, on time, latency percentiles, checksum) and the memory it used.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#include "../libmemgov/libmemgov.h"

#define MAX_TILES 2048
#define MAX_LAT   200000

static volatile sig_atomic_t running = 1;
static void on_stop(int sig) { (void)sig; running = 0; }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static size_t tile_bytes;
static unsigned ntiles, capacity;
static unsigned char *cache[MAX_TILES];
static unsigned held, peak_held;
static unsigned char *scratch;              /* a tile computed without caching it */
static uint64_t hits, misses, alloc_fails;
static uint32_t lat_us[MAX_LAT], svc_us[MAX_LAT];
static unsigned nlat;
static uint64_t warm_ns_max, warm_short, service_ns_total;

static uint64_t xs(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}

/* Reads one word per 4 KiB page: every page of the tile is touched. */
static uint64_t digest(const unsigned char *t) {
    const uint64_t *w = (const uint64_t *)t;
    uint64_t h = 1469598103934665603ull;
    for (size_t k = 0; k < tile_bytes / 8; k += 512) { h ^= w[k]; h *= 1099511628211ull; }
    return h;
}

static uint64_t make_tile(unsigned char *dst, unsigned id) {
    uint64_t s = 0x9e3779b97f4a7c15ull * (id + 1), *w = (uint64_t *)dst;
    for (size_t k = 0; k < tile_bytes / 8; ++k) w[k] = xs(&s);
    return digest(dst);
}

static void spin_us(unsigned us) {
    uint64_t end = now_ns() + (uint64_t)us * 1000ull;
    while (now_ns() < end) { }
}

static int cache_tile(unsigned id) {
    void *p = mmap(NULL, tile_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (p == MAP_FAILED) { alloc_fails++; return -1; }
    cache[id] = p;
    if (++held > peak_held) peak_held = held;
    return 0;
}

static void drop_tile(unsigned id) {
    munmap(cache[id], tile_bytes);
    cache[id] = NULL;
    held--;
}

/* Releases idle tiles (highest ids first) until `bytes` are freed. Returns the bytes freed. */
static uint64_t release(uint64_t bytes) {
    uint64_t freed = 0;
    for (int id = (int)ntiles - 1; id >= 0 && freed < bytes; --id)
        if (cache[id]) { drop_tile((unsigned)id); freed += tile_bytes; }
    if (capacity > held) capacity = held;
    return freed;
}

/* Computes a missing tile: cached if there is room, else into the scratch buffer. */
static uint64_t compute(unsigned id, unsigned miss_us) {
    unsigned char *dst = scratch;
    if (held < capacity && cache_tile(id) == 0) dst = cache[id];
    uint64_t d = make_tile(dst, id);
    spin_us(miss_us);
    return d;
}

static uint64_t serve(uint64_t *rng, unsigned per_req, unsigned miss_us) {
    uint64_t sum = 0;
    for (unsigned k = 0; k < per_req; ++k) {
        unsigned id = (unsigned)(xs(rng) % ntiles);
        if (cache[id]) { hits++; sum ^= digest(cache[id]); }
        else { misses++; sum ^= compute(id, miss_us); }
    }
    return sum;
}

/* Fills the cache up to its capacity before the busy phase. Reports how long that took and
 * counts the leads that ended before the cache was full. */
static void warm(unsigned miss_us, uint64_t until) {
    uint64_t t = now_ns();
    for (unsigned id = 0; id < ntiles && held < capacity && running && now_ns() < until; ++id)
        if (!cache[id]) compute(id, miss_us);
    uint64_t d = now_ns() - t;
    if (d > warm_ns_max) warm_ns_max = d;
    if (held < capacity) warm_short++;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static uint32_t pct(const uint32_t *sorted, unsigned n, double p) {
    if (!n) return 0;
    unsigned k = (unsigned)(p * (n - 1) + 0.5);
    return sorted[k < n ? k : n - 1];
}

int main(int argc, char **argv) {
    unsigned phase_s = 0, period_s = 8, lead_s = 1, busy_s = 3, cycles = 6, tile_kib = 1024, per_req = 8, rate = 25,
             miss_us = 2000, deadline_ms = 5, min_tiles = 16;
    unsigned long long seed = 1;
    const char *policy = "static";
    ntiles = 192;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (!strcmp(k, "--phase-s")) phase_s = (unsigned)atoi(v);
        else if (!strcmp(k, "--period-s")) period_s = (unsigned)atoi(v);
        else if (!strcmp(k, "--lead-s")) lead_s = (unsigned)atoi(v);
        else if (!strcmp(k, "--busy-s")) busy_s = (unsigned)atoi(v);
        else if (!strcmp(k, "--cycles")) cycles = (unsigned)atoi(v);
        else if (!strcmp(k, "--tiles")) ntiles = (unsigned)atoi(v);
        else if (!strcmp(k, "--tile-kib")) tile_kib = (unsigned)atoi(v);
        else if (!strcmp(k, "--per-req")) per_req = (unsigned)atoi(v);
        else if (!strcmp(k, "--rate")) rate = (unsigned)atoi(v);
        else if (!strcmp(k, "--miss-us")) miss_us = (unsigned)atoi(v);
        else if (!strcmp(k, "--deadline-ms")) deadline_ms = (unsigned)atoi(v);
        else if (!strcmp(k, "--min-tiles")) min_tiles = (unsigned)atoi(v);
        else if (!strcmp(k, "--policy")) policy = v;
        else if (!strcmp(k, "--seed")) seed = strtoull(v, NULL, 10);
        else { fprintf(stderr, "tile-service: unknown option %s\n", k); return 2; }
    }
    int adaptive = !strcmp(policy, "adaptive"), greedy = !strcmp(policy, "greedy"), stat = !strcmp(policy, "static");
    if (!(adaptive || greedy || stat) || !ntiles || ntiles > MAX_TILES || !tile_kib || tile_kib > 16384 || !rate || !per_req ||
        !period_s || lead_s + busy_s > period_s || !busy_s || !cycles || min_tiles > ntiles) {
        fprintf(stderr, "tile-service: invalid arguments\n");
        return 2;
    }
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    tile_bytes = (size_t)tile_kib * 1024;
    scratch = malloc(tile_bytes);
    if (!scratch) { perror("tile-service: scratch"); return 1; }
    memset(scratch, 0, tile_bytes);
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];

    memgov_client_t mg;
    memset(&mg, 0, sizeof mg);
    mg.fd = mg.chid = mg.coid = -1;
    int connected = 0;
    const char *memgov_state = "absent";
    uint64_t limit = 0;
    if (!greedy) {
        connected = memgov_connect(&mg, name) == 0;
        memgov_policy_t pol;
        if (memgov_my_policy(&pol) == 0) {
            memgov_state = pol.enforced ? "enforcing" : "dry-run";
            if (pol.enforced) limit = pol.cap_bytes ? pol.cap_bytes : pol.budget_bytes;
            if (stat && limit) {
                /* the cache is what fits in the budget, after what the process already holds and a
                 * 2 MiB margin for mappings and stack */
                uint64_t used = pol.private_bytes + 2 * 1024 * 1024;
                uint64_t c = limit > used ? (limit - used) / tile_bytes : 0;
                capacity = c < ntiles ? (unsigned)c : ntiles;
            }
        }
    }
    if (greedy || (stat && !limit)) capacity = ntiles;
    if (adaptive) capacity = 0;
    printf("tile-service %s: policy %s, %u tiles of %u KiB, phase %u s, memgov %s, limit %llu, capacity %u\n", name, policy, ntiles, tile_kib,
           phase_s, memgov_state, (unsigned long long)limit, capacity);
    fflush(stdout);

    uint64_t rng = seed * 0x2545f4914f6cdd1dull + 1;
    uint64_t start = now_ns(), t0 = start + (uint64_t)phase_s * 1000000000ull, report_at = start + 1000000000ull;
    uint64_t checksum = 0, requests = 0, on_time = 0, late = 0, worst = 0;
    uint64_t grants = 0, denied = 0, granted_total = 0, credited_for_me = 0, reclaims = 0, released_total = 0, refused = 0;
    uint64_t wait_ms_total = 0, wait_ms_max = 0, limit_now = limit;
    unsigned cycle_done = 0;
    int in_cycle = -1;               /* cycle whose lead was prepared */
    int gave_back = 1;
    const uint64_t period = (uint64_t)period_s * 1000000000ull, lead = (uint64_t)lead_s * 1000000000ull, busy = (uint64_t)busy_s * 1000000000ull;
    const uint64_t req_gap = 1000000000ull / rate;
    uint64_t next_req = 0, served_in_cycle = 0;
    const uint64_t per_cycle = (uint64_t)busy_s * rate;

    while (running && cycle_done < cycles) {
        uint64_t now = now_ns();
        int phase = 0;                                   /* 0 before the start or idle, 1 lead, 2 busy */
        unsigned cyc = 0;
        if (now >= t0) {
            cyc = (unsigned)((now - t0) / period);
            uint64_t u = (now - t0) % period;
            phase = u < lead ? 1 : u < lead + busy ? 2 : 0;
        }
        int cycle_open = in_cycle >= 0 && served_in_cycle < per_cycle;
        if (phase >= 1 && cyc < cycles && in_cycle != (int)cyc && !cycle_open) {
            /* start of a cycle: prepare the cache for the busy phase */
            in_cycle = (int)cyc;
            served_in_cycle = 0;
            next_req = t0 + cyc * period + lead;
            if (adaptive && connected) {
                memgov_set_reclaimable(&mg, 0);
                unsigned want = ntiles - held;
                if (want) {
                    memgov_grant_t g;
                    memset(&g, 0, sizeof g);
                    unsigned min = min_tiles > held ? min_tiles - held : 1;
                    if (memgov_request((uint64_t)want * tile_bytes, (uint64_t)min * tile_bytes, lead_s * 500, (lead_s + busy_s + 1) * 1000, &g) == 0) {
                        grants++;
                        granted_total += g.granted_bytes;
                        credited_for_me += g.reclaimed_bytes;
                        limit_now = g.limit_bytes;
                        capacity = held + (unsigned)(g.granted_bytes / tile_bytes);
                        gave_back = 0;
                    } else {
                        denied++;
                        capacity = held;
                    }
                    wait_ms_total += g.wait_ms;
                    if (g.wait_ms > wait_ms_max) wait_ms_max = g.wait_ms;
                } else capacity = held;
            } else if (adaptive) capacity = ntiles;          /* memgov is not running: plain behaviour */
            warm(miss_us, t0 + cyc * period + lead);
            cycle_open = 1;
        }
        /* every scheduled request is served, late ones too: the work is the same whatever the memory */
        while (cycle_open && served_in_cycle < per_cycle && now_ns() >= next_req && running) {
            uint64_t begin = now_ns();
            checksum += serve(&rng, per_req, miss_us);
            uint64_t done = now_ns(), l = done - next_req;
            service_ns_total += done - begin;
            if (nlat < MAX_LAT) {
                svc_us[nlat] = (uint32_t)((done - begin) / 1000);
                lat_us[nlat++] = (uint32_t)(l / 1000 > 0xffffffffull ? 0xffffffffull : l / 1000);
            }
            if (l > worst) worst = l;
            if (l <= (uint64_t)deadline_ms * 1000000ull) on_time++; else late++;
            requests++;
            served_in_cycle++;
            next_req += req_gap;
        }
        int idle = in_cycle >= 0 && served_in_cycle >= per_cycle;
        if (idle && !gave_back) {
            /* busy phase over: give the grant back, keep the cache and declare it reclaimable */
            memgov_grant_t g;
            if (connected) memgov_request(0, 0, 10, 0, &g);
            gave_back = 1;
            memgov_policy_t pol;
            if (memgov_my_policy(&pol) == 0) limit_now = pol.cap_bytes;
            if (connected) memgov_set_reclaimable(&mg, (uint64_t)held * tile_bytes);
        }
        if (idle) cycle_done = (unsigned)in_cycle + 1;

        now = now_ns();
        if (now >= report_at) {
            printf("@@S t_ns=%llu policy=%s cycle=%d phase=%d cache_bytes=%llu capacity=%u requests=%llu on_time=%llu late=%llu hits=%llu "
                   "misses=%llu alloc_fails=%llu grants=%llu denied=%llu reclaims=%llu released_bytes=%llu limit=%llu\n",
                   (unsigned long long)now, policy, in_cycle, phase, (unsigned long long)((uint64_t)held * tile_bytes), capacity,
                   (unsigned long long)requests, (unsigned long long)on_time, (unsigned long long)late, (unsigned long long)hits,
                   (unsigned long long)misses, (unsigned long long)alloc_fails, (unsigned long long)grants, (unsigned long long)denied,
                   (unsigned long long)reclaims, (unsigned long long)released_total, (unsigned long long)limit_now);
            fflush(stdout);
            if (connected) {
                const char *keys[] = { "requests", "on_time", "cache_bytes", "misses", "reclaimable" };
                int64_t vals[] = { (int64_t)requests, (int64_t)on_time, (int64_t)((uint64_t)held * tile_bytes), (int64_t)misses,
                                   (int64_t)(adaptive && idle && gave_back ? (uint64_t)held * tile_bytes : 0) };
                memgov_report(&mg, 0, 5, keys, vals);
            }
            report_at += 1000000000ull;
        }
        if (cycle_done >= cycles) break;
        /* wait for the next request or for memgov, at most 20 ms */
        unsigned wait_ms = 20;
        if (cycle_open && served_in_cycle < per_cycle) {
            uint64_t n2 = now_ns();
            wait_ms = next_req > n2 ? (unsigned)((next_req - n2) / 1000000ull) : 0;
            if (wait_ms > 20) wait_ms = 20;
        }
        int ev = connected ? memgov_wait(&mg, wait_ms) : (memgov_wait(&mg, wait_ms), -1);
        if (ev == MEMGOV_EVENT_RECLAIM) {
            memgov_reclaim_t rq;
            if (memgov_reclaim_info(&mg, &rq) == 0 && rq.id) {
                idle = in_cycle >= 0 && served_in_cycle >= per_cycle;
                if (adaptive && idle && gave_back) {
                    uint64_t freed = release(rq.bytes);
                    reclaims++;
                    released_total += freed;
                    memgov_reclaim_ack(&mg, rq.id, freed, 0);
                    memgov_set_reclaimable(&mg, (uint64_t)held * tile_bytes);
                } else {
                    refused++;
                    memgov_reclaim_ack(&mg, rq.id, 0, 1);    /* the cache is the working set now */
                }
            }
        }
    }
    unsigned n = nlat;
    qsort(lat_us, n, sizeof lat_us[0], cmp_u32);
    qsort(svc_us, n, sizeof svc_us[0], cmp_u32);
    printf("{\"service\":\"%s\",\"policy\":\"%s\",\"memgov\":\"%s\",\"cycles\":%u,\"requests\":%llu,\"expected_requests\":%llu,\"on_time\":%llu,"
           "\"late\":%llu,\"on_time_percent\":%.3f,\"deadline_ms\":%u,\"p50_us\":%u,\"p95_us\":%u,\"p99_us\":%u,\"max_us\":%llu,\"checksum\":%llu,"
           "\"hits\":%llu,\"misses\":%llu,\"alloc_fails\":%llu,\"peak_cache_bytes\":%llu,\"working_set_bytes\":%llu,\"grants\":%llu,"
           "\"denied\":%llu,\"granted_bytes\":%llu,\"credited_for_me_bytes\":%llu,\"wait_ms_total\":%llu,\"wait_ms_max\":%llu,"
           "\"reclaims\":%llu,\"refused\":%llu,\"released_bytes\":%llu,\"service_mean_us\":%.1f,\"service_p50_us\":%u,\"service_p99_us\":%u,"
           "\"warm_ms_max\":%llu,\"warm_short\":%llu}\n",
           name, policy, memgov_state, cycle_done, (unsigned long long)requests, (unsigned long long)per_cycle * cycles,
           (unsigned long long)on_time, (unsigned long long)late, requests ? 100.0 * (double)on_time / (double)requests : 0.0, deadline_ms,
           pct(lat_us, n, 0.50), pct(lat_us, n, 0.95), pct(lat_us, n, 0.99), (unsigned long long)(worst / 1000), (unsigned long long)checksum,
           (unsigned long long)hits, (unsigned long long)misses, (unsigned long long)alloc_fails, (unsigned long long)((uint64_t)peak_held * tile_bytes),
           (unsigned long long)((uint64_t)ntiles * tile_bytes), (unsigned long long)grants, (unsigned long long)denied,
           (unsigned long long)granted_total, (unsigned long long)credited_for_me, (unsigned long long)wait_ms_total,
           (unsigned long long)wait_ms_max, (unsigned long long)reclaims, (unsigned long long)refused, (unsigned long long)released_total,
           requests ? (double)service_ns_total / (double)requests / 1000.0 : 0.0, pct(svc_us, n, 0.50), pct(svc_us, n, 0.99),
           (unsigned long long)(warm_ns_max / 1000000ull), (unsigned long long)warm_short);
    fflush(stdout);
    for (unsigned id = 0; id < ntiles; ++id) if (cache[id]) drop_tile(id);
    free(scratch);
    if (connected) memgov_disconnect(&mg);
    return 0;
}
