/* Exercise the actual ACK handler at deterministic deadline/read-failure boundaries.
 * Built/run on QNX; no replacement policy implementation or timing race in the test. */
#define main memgov_server_main
#include "../src/memgov/memgov.c"
#undef main

static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } ++checks; } while (0)

static void fixture(void) {
    memset(grants, 0, sizeof grants);
    memset(procs, 0, sizeof procs);
    memset(qs, 0, sizeof qs);
    nprocs = 1;
    procs[0].pid = 123;
    procs[0].cls = MG_NORMAL;
    procs[0].priv = 20 * MG_MIB; /* Old sample appears to show a release. */
    qs[0].read_id = -1;          /* Fresh measurement fails. */
    qs[0].rc_id = 7;
    qs[0].rc_bytes = 16 * MG_MIB;
    qs[0].reclaimable = 32 * MG_MIB;
    grant_t *g = &grants[0];
    g->used = g->waiting = g->proactive = 1;
    g->id = 7; g->rule = -1;
    g->t_req = 100 * MG_MS; g->deadline = 200 * MG_MS;
    g->ndonors = 2; /* Keep a second donor pending to inspect the first ACK. */
    g->d[0].pid = 123; g->d[0].asked = 16 * MG_MIB; g->d[0].before = 64 * MG_MIB;
    g->d[1].pid = 456;
    reclaim_credited_bytes = 0;
}

int main(void) {
    memgov_ack_t a = { .id = 7, .released_bytes = 16 * MG_MIB };
    fixture();
    grant_ack(123, &a, 199 * MG_MS);
    CHECK(grants[0].d[0].done);
    CHECK(grants[0].d[0].credited == 0);
    CHECK(grants[0].d[0].observed == 0);
    CHECK(reclaim_credited_bytes == 0);
    CHECK(qs[0].reclaimable == 32 * MG_MIB);
    CHECK(procs[0].priv == 20 * MG_MIB);
    grant_ack(123, &a, 199 * MG_MS); /* Duplicate: cannot complete the second donor. */
    CHECK(grants[0].waiting && !grants[0].d[1].done);
    for (unsigned delta = 0; delta < 2; ++delta) {
        fixture();
        grant_ack(123, &a, (200 + delta) * MG_MS); /* No tick before ACK. */
        CHECK(!grants[0].used);
        CHECK(qs[0].rc_id == 0 && qs[0].rc_bytes == 0);
        CHECK(reclaim_credited_bytes == 0);
    }
    fixture();
    qs[0].rc_id = 8; qs[0].rc_bytes = 99; /* Old ACK must not clear a newer request. */
    grants[0].id = 8;
    grant_ack(123, &a, 150 * MG_MS);
    CHECK(qs[0].rc_id == 8 && qs[0].rc_bytes == 99);
    CHECK(!grants[0].d[0].done);
    printf("RECLAIM_BOUNDARY_PASS checks=%u\n", checks);
    return 0;
}
