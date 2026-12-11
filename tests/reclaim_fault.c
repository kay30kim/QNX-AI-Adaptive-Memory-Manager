/* Fault-injection donor/requester. Only used in the isolated 256 MiB QNX guest. */
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "../src/libmemgov/libmemgov.h"
#include "../src/common/mg_util.h"
extern char **environ;
#define MIB 1048576ull
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)

static int requester(void) {
    memgov_grant_t g = {0};
    uint64_t start = mgu_now_ms();
    int result = memgov_request(128 * MIB, MIB, 400, 2000, &g);
    uint64_t elapsed = mgu_now_ms() - start;
    printf("REQUEST result=%d elapsed_ms=%llu granted=%llu credited=%llu donors=%u\n", result,
           (unsigned long long)elapsed, (unsigned long long)g.granted_bytes,
           (unsigned long long)g.reclaimed_bytes, g.donors);
    fflush(stdout);
    REQUIRE(g.donors == 1 && elapsed < 2500);
    if (!result) REQUIRE(memgov_request(0, 0, 100, 0, NULL) == 0);
    return 0;
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    if (!strcmp(argv[1], "requester")) return requester();
    const char *mode = argv[1];
    size_t held = 64 * MIB;
    void *buffer = mmap(NULL, held, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(buffer != MAP_FAILED);
    memset(buffer, 0x5a, held);
    memgov_client_t c;
    REQUIRE(memgov_connect(&c, "reclaim-fault") == 0);
    REQUIRE(memgov_set_reclaimable(&c, held) == 0);
    mgu_sleep_ms(600);
    char *args[] = {"/proc/boot/reclaim-fault", "requester", NULL};
    pid_t child;
    REQUIRE(posix_spawn(&child, args[0], NULL, NULL, args, environ) == 0);
    memgov_reclaim_t rq = {0};
    uint64_t until = mgu_now_ms() + 2000;
    do {
        REQUIRE(memgov_reclaim_info(&c, &rq) == 0);
        if (rq.id) break;
        mgu_sleep_ms(5);
    } while (mgu_now_ms() < until);
    REQUIRE(rq.id != 0);
    /* A separate status RPC must remain responsive while the requester is held. */
    memgov_status_t status;
    uint64_t start = mgu_now_ms(), ns = 500000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    REQUIRE(devctl(c.fd, DCMD_MEMGOV_STATUS, &status, sizeof status, NULL) == EOK);
    printf("PROBE elapsed_ms=%llu\n", (unsigned long long)(mgu_now_ms() - start));
    size_t released = 0;
    if (!strcmp(mode, "silent")) {
        mgu_sleep_ms(1000);
    } else {
        if (!strcmp(mode, "delay")) mgu_sleep_ms(100);
        if (!strcmp(mode, "late")) mgu_sleep_ms(700);
        if (strcmp(mode, "lie") && strcmp(mode, "refuse")) {
            released = !strcmp(mode, "partial") ? 4 * MIB : 16 * MIB;
            REQUIRE(munmap(buffer, released) == 0);
        }
        uint64_t claimed = !strcmp(mode, "lie") ? 16 * MIB : released;
        REQUIRE(memgov_reclaim_ack(&c, rq.id, claimed, !strcmp(mode, "refuse")) == 0);
        REQUIRE(memgov_reclaim_ack(&c, rq.id, claimed, 0) == 0); /* Duplicate. */
    }
    int ws = 0, done = 0;
    until = mgu_now_ms() + 3000;
    do {
        if (waitpid(child, &ws, WNOHANG) == child) { done = 1; break; }
        mgu_sleep_ms(10);
    } while (mgu_now_ms() < until);
    if (!done) { kill(child, SIGKILL); waitpid(child, &ws, 0); }
    REQUIRE(done && WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
    memgov_reclaim_t pending;
    REQUIRE(memgov_reclaim_info(&c, &pending) == 0 && pending.id == 0);
    REQUIRE(munmap((char *)buffer + released, held - released) == 0);
    memgov_disconnect(&c);
    printf("FAULT_PASS mode=%s\n", mode);
    return 0;
}
