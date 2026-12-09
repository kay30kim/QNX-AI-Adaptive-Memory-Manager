/*
 * Portable unit tests for the controller-side building blocks: the bounded JSON reader/writer
 * (mg_json.h), CRC-checked knowledge files and the line splitter (mg_util.h), and the deterministic
 * incident investigator (memgov_invest.h). Runs on the host (MinGW) and on QNX.
 * Prints MEMGOV_AGENT_TEST_PASS when every check holds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/common/mg_json.h"
#include "../src/common/mg_util.h"
#include "../src/agent/memgov_invest.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static int lines_seen;
static char last_line[64];
static void on_line(void *ctx, char *line, size_t len) {
    (void)ctx;
    lines_seen++;
    snprintf(last_line, sizeof last_line, "%.*s", (int)len, line);
}

static void test_json(void) {
    mj_tok t[64];
    mj_doc d;
    const char *js = "{\"v\":1,\"type\":\"lease\",\"op\":\"acquire\",\"ms\":3000,\"nested\":{\"a\":[1,2,{\"b\":\"x\\\"y\\n\"}]},\"big\":18446744073709551615,\"neg\":-5,\"t\":true}";
    CHECK(mj_parse(&d, js, strlen(js), t, 64) > 0);
    char s[32];
    CHECK(mj_str(&d, mj_get(&d, 0, "type"), s, sizeof s) && !strcmp(s, "lease"));
    CHECK(mj_int(&d, mj_get(&d, 0, "ms"), 0) == 3000);
    CHECK(mj_int(&d, mj_get(&d, 0, "neg"), 0) == -5);
    CHECK(mj_u64(&d, mj_get(&d, 0, "big"), 0) == 18446744073709551615ull);
    CHECK(mj_bool(&d, mj_get(&d, 0, "t"), 0) == 1);
    int nested = mj_get(&d, 0, "nested"), a = mj_get(&d, nested, "a");
    CHECK(mj_len(&d, a) == 3);
    CHECK(mj_int(&d, mj_at(&d, a, 1), 0) == 2);
    CHECK(mj_str(&d, mj_get(&d, mj_at(&d, a, 2), "b"), s, sizeof s) && !strcmp(s, "x\"y\n"));
    CHECK(mj_get(&d, 0, "missing") < 0);
    CHECK(mj_get(&d, 0, "b") < 0);                       /* keys of nested objects are not top-level keys */
    const char *good[] = { "{}", "[]", "{\"a\":[]}", " { \"a\" : [ 1 , { } , \"x\" ] } ", "[[[]]]", "\"s\"", "-1.5e3" };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; ++i) CHECK(mj_parse(&d, good[i], strlen(good[i]), t, 64) > 0);
    /* malformed and hostile input is refused, never half-parsed */
    const char *bad[] = { "{", "{\"a\":}", "{\"a\" 1}", "[1,2", "{\"a\":\"unterminated}", "{\"a\":1}}", "", "{\"a\":1,}", "[1,]",
                          "{1:2}", "{\"a\":1 \"b\":2}", "1 2", "{\"a\"::1}", "[,1]", "{\"a\":1]", ":", "{\"a\":[1}]" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) CHECK(mj_parse(&d, bad[i], strlen(bad[i]), t, 64) < 0);
    char deep[300];
    memset(deep, '[', 200);
    memset(deep + 200, ']', 99);
    deep[299] = 0;
    CHECK(mj_parse(&d, deep, strlen(deep), t, 64) < 0);   /* too deep / too many tokens */
    mj_tok few[4];
    CHECK(mj_parse(&d, js, strlen(js), few, 4) < 0);       /* token budget exceeded */
    /* a too-small output buffer truncates and reports it */
    CHECK(!mj_str(&(mj_doc){ js, t, 0 }, -1, s, sizeof s));
    /* writer: escaping and overflow */
    char buf[64];
    mw_buf w;
    mw_init(&w, buf, sizeof buf);
    mw(&w, "{\"m\":");
    mw_str(&w, "a\"b\\c\nd\x01");
    mw(&w, "}");
    CHECK(!w.overflow && !strcmp(buf, "{\"m\":\"a\\\"b\\\\c\\nd\\u0001\"}"));
    CHECK(mj_parse(&d, buf, w.len, t, 64) > 0);
    mw_init(&w, buf, 8);
    mw(&w, "0123456789");
    CHECK(w.overflow && w.len == 0);
}

static void test_util(void) {
    /* knowledge files: CRC trailer, damage detection, atomic replace */
    char body[256];
    const char *path = "memgov_agent_test.kb";
    snprintf(body, sizeof body, "memgov-kb test 1\nalpha\t1\n");
    CHECK(mgu_kb_write(path, body, strlen(body), sizeof body) == 0);
    char back[256];
    long n = mgu_kb_read(path, back, sizeof back);
    CHECK(n == (long)strlen("memgov-kb test 1\nalpha\t1\n") && !strncmp(back, "memgov-kb test 1\nalpha\t1\n", (size_t)n));
    FILE *f = fopen(path, "r+b");
    CHECK(f != NULL);
    if (f) { fseek(f, 18, SEEK_SET); fputc('X', f); fclose(f); }
    CHECK(mgu_kb_read(path, back, sizeof back) == -2);     /* one flipped byte: the file is not trusted */
    f = fopen(path, "wb");
    if (f) { fputs("memgov-kb test 1\nalpha\t1\n", f); fclose(f); }
    CHECK(mgu_kb_read(path, back, sizeof back) == -2);     /* no CRC line */
    remove(path);
    CHECK(mgu_kb_read(path, back, sizeof back) == -1);     /* missing */
    /* line splitter: whole lines only, an over-long line is dropped whole */
    char lb[16];
    mgu_lines l;
    mgu_lines_init(&l, lb, sizeof lb);
    lines_seen = 0;
    const char *in = "short\nthis line is far too long for the buffer\nok\r\npartial";
    mgu_lines_feed(&l, in, strlen(in), on_line, NULL);
    CHECK(lines_seen == 2 && !strcmp(last_line, "ok") && l.dropped == 1);
    mgu_lines_feed(&l, "-end\n", 5, on_line, NULL);
    CHECK(lines_seen == 3 && !strcmp(last_line, "partial-end"));
    /* Wilson lower bound: monotone in evidence, 0 without trials */
    CHECK(mgu_wilson_lower(0, 0, 1.96) == 0);
    double w1 = mgu_wilson_lower(1, 1, 1.96), w5 = mgu_wilson_lower(5, 5, 1.96), w20 = mgu_wilson_lower(20, 20, 1.96);
    CHECK(w1 > 0.15 && w1 < 0.25 && w5 > w1 && w20 > w5 && w20 < 1.0);
    CHECK(mgu_wilson_lower(5, 10, 1.96) < 0.5);
    char hex[17];
    mgu_hex64(0x0123456789abcdefull, hex);
    CHECK(!strcmp(hex, "0123456789abcdef") && mgu_parse_hex64(hex) == 0x0123456789abcdefull);
}

static mgi_input base_input(void) {
    mgi_input in;
    memset(&in, 0, sizeof in);
    in.trigger = MGI_T_LOW;
    in.total = 1024 * MGI_MIB;
    in.free_before = 600 * MGI_MIB;
    in.free_min = 200 * MGI_MIB;
    in.window_ms = 10000;
    in.shm_now = in.shm_before = 10 * MGI_MIB;
    in.orphan_bytes = 0;
    in.residual_now = in.residual_base = 100 * MGI_MIB;
    return in;
}

static mgi_proc proc(const char *name, uint64_t before_mib, uint64_t now_mib, uint64_t age_ms) {
    mgi_proc p;
    memset(&p, 0, sizeof p);
    snprintf(p.name, sizeof p.name, "%s", name);
    p.priv_before = before_mib * MGI_MIB;
    p.priv_now = now_mib * MGI_MIB;
    p.age_ms = age_ms;
    p.map_shared = p.heap_free = p.heap_arena = -1;
    return p;
}

static void test_investigator(void) {
    mgi_finding f;
    /* a program that just started and grew: demand burst, fingerprint without sizes or pids */
    mgi_input in = base_input();
    in.p[in.nprocs++] = proc("map-updater", 16, 400, 3000);
    in.p[in.nprocs++] = proc("hmi-app", 300, 300, UINT64_MAX);
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_BURST && !strcmp(f.suspects[0], "map-updater") && !strcmp(f.fingerprint, "demand_burst:map-updater:level_low"));
    CHECK(f.confidence >= 90 && f.unexplained == 16 * (int64_t)MGI_MIB);
    /* same growth by a long-lived process: a leak */
    in.p[0].age_ms = UINT64_MAX;
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_LEAK && !strcmp(f.suspects[0], "map-updater"));
    /* growth spread over many processes */
    in = base_input();
    for (int i = 0; i < 5; ++i) { char n[16]; snprintf(n, sizeof n, "svc-%d", i); in.p[in.nprocs++] = proc(n, 10, 90, UINT64_MAX); }
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_AGGREGATE && f.nsuspects == 3);
    /* shared memory grew and nobody maps the new objects */
    in = base_input();
    in.shm_now = 410 * MGI_MIB;
    in.orphan_bytes = 380 * MGI_MIB;
    in.orphan_count = 2;
    snprintf(in.orphan_name, sizeof in.orphan_name, "ipc-buf-7");
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_SHM_ORPHAN && !strcmp(f.suspects[0], "shm:ipc-buf-7"));
    /* the same growth, but the objects are mapped: shared memory, not orphaned */
    in.orphan_bytes = 0;
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_SHM);
    /* allocated RAM grew, nothing in private memory or /dev/shmem explains it */
    in = base_input();
    in.residual_now = 480 * MGI_MIB;
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_UNATTRIBUTED && f.confidence > 80);
    /* nothing explains it: reported as unexplained, never guessed */
    in = base_input();
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_UNKNOWN && f.confidence == 0 && f.unexplained == 400 * (int64_t)MGI_MIB);
    /* deterministic: the same input gives the same finding */
    mgi_finding g;
    mgi_investigate(&in, &g);
    CHECK(!memcmp(&f, &g, sizeof f));
    /* a heap with much free space it cannot return */
    in = base_input();
    in.p[in.nprocs] = proc("nav-cache", 200, 260, UINT64_MAX);
    in.p[in.nprocs].heap_free = 150 * (int64_t)MGI_MIB;
    in.nprocs++;
    in.free_min = 540 * MGI_MIB;
    mgi_investigate(&in, &f);
    CHECK(f.cause == MGI_FRAGMENTATION || f.nalt > 0);
}

int main(void) {
    test_json();
    test_util();
    test_investigator();
    if (failures) { printf("%d check(s) failed\n", failures); return 1; }
    printf("MEMGOV_AGENT_TEST_PASS\n");
    return 0;
}
