/* Unit tests for src/memgov/memgov_rules.h (learned rules) and the fenced lease in memgov_policy.h.
 * Builds on the host (gcc) and on QNX (qcc). */
#include "../src/memgov/memgov_rules.h"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define S (1000 * MG_MS)

static int parse_one(mgr_set *s, const char *line, mgr_rule *r) {
    char err[160];
    int ok = mgr_parse_rule(s, line, r, err, sizeof err);
    if (!ok && getenv("MGR_VERBOSE")) printf("  rejected: %s\n", err);
    return ok;
}

static void test_parse_and_format(void) {
    mgr_set s;
    mgr_set_init(&s);
    mgr_rule r;
    CHECK(parse_one(&s, "rule pre-map v1 shadow miner when started(map-updater,5000) then reclaim(media-*,300) cooldown 60", &r));
    CHECK(r.version == 1 && r.mode == MGR_SHADOW && r.origin == MGR_O_MINER && r.ncond == 1);
    CHECK(r.cond[0].kind == MGR_C_STARTED && r.cond[0].ms == 5000 && r.act.kind == MGR_A_RECLAIM && r.act.mib == 300 && r.cooldown_s == 60);
    char buf[MGR_LINE];
    mgr_format_rule(&s, &r, buf, sizeof buf, 1);
    CHECK(strcmp(buf, "rule pre-map v1 shadow miner when started(map-updater,5000) then reclaim(media-*,300) cooldown 60") == 0);
    /* every condition kind, default cooldown, extra spaces */
    CHECK(parse_one(&s, "rule all v3 active ai when running(cluster) and private(browser) > 200 and growth( hmi-* , 5000 ) > 32 and free_pct < 30 then freeze(hmi-*)", &r));
    CHECK(r.ncond == 4 && r.cooldown_s == 30 && r.act.kind == MGR_A_FREEZE);
    CHECK(parse_one(&s, "rule lv v1 shadow operator when level >= critical and free_pct > 5 then note", &r));
    CHECK(r.cond[0].kind == MGR_C_LEVEL && r.cond[0].value == MG_CRIT && r.cond[1].kind == MGR_C_FREE_GT);
    /* the mode is not part of the identity: promotion keeps the hash */
    mgr_rule a, b;
    CHECK(parse_one(&s, "rule x v1 shadow ai when running(a) then note", &a));
    CHECK(parse_one(&s, "rule x v1 active ai when running(a) then note", &b));
    CHECK(a.hash == b.hash);
    CHECK(parse_one(&s, "rule x v1 active ai when running(b) then note", &b));
    CHECK(a.hash != b.hash);
}

static void test_rejections(void) {
    mgr_set s;
    mgr_set_init(&s);
    mgr_rule r;
    const char *bad[] = {
        "rule x v1 shadow ai when running(a) then reclaim(*,100)",          /* target must name processes */
        "rule x v1 shadow ai when running(a) then freeze(?*)",
        "rule x v1 shadow ai when running(a) then reclaim(a,0)",            /* sizes are bounded */
        "rule x v1 shadow ai when running(a) then reclaim(a,70000)",
        "rule x v1 shadow ai when started(a,50) then note",                 /* window too short */
        "rule x v1 shadow ai when free_pct < 0 then note",
        "rule x v1 shadow ai when running(a) then note cooldown 1",         /* cooldown at least 5 s */
        "rule x v1 shadow ai when running(a) then kill(a)",                 /* no such action */
        "rule x v1 shadow ai when running(a) then system(rm)",
        "rule x v1 sometimes ai when running(a) then note",
        "rule x v1 shadow god when running(a) then note",
        "rule x v0 shadow ai when running(a) then note",
        "rule x shadow ai when running(a) then note",
        "rule x v1 shadow ai when running(a) and running(b) and running(c) and running(d) and running(e) then note",
        "rule x v1 shadow ai when running(a) then note; rm -rf /",
        "rule x v1 shadow ai when running(a;b) then note",
        "rule  v1 shadow ai when running(a) then note",
        "rule x v1 shadow ai when shell(a) then note",
        "rule x v1 shadow ai then note",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        int ok = parse_one(&s, bad[i], &r);
        if (ok) printf("  accepted but should not: %s\n", bad[i]);
        CHECK(!ok);
    }
    char longline[400];
    memset(longline, 'a', sizeof longline - 1);
    longline[sizeof longline - 1] = 0;
    CHECK(!parse_one(&s, longline, &r));
}

static void test_sets(void) {
    mgr_set s, t;
    char err[160], text[MGR_TEXT_MAX];
    CHECK(mgr_parse_set(&s, "set 7\nrule a v1 shadow miner when started(x,1000) then reclaim(y,10)\n# c\nrule b v2 active operator when level >= low then note\n", 0, err, sizeof err));
    CHECK(s.version == 7 && s.nrules == 2 && s.nglobs == 2);
    size_t n = mgr_format_set(&s, text, sizeof text);
    CHECK(n > 0);
    CHECK(mgr_parse_set(&t, text, 1, err, sizeof err));
    CHECK(t.nrules == 2 && t.version == 7 && t.r[0].hash == s.r[0].hash && t.r[1].mode == MGR_ACTIVE);
    /* corruption is detected */
    char *p = strstr(text, "reclaim(y,10)");
    CHECK(p != NULL);
    if (p) p[10] = '9';
    CHECK(!mgr_parse_set(&t, text, 1, err, sizeof err) && t.nrules == 0);
    CHECK(!mgr_parse_set(&t, "set 1\nrule a v1 shadow ai when running(x) then note\n", 1, err, sizeof err));       /* crc required */
    CHECK(!mgr_parse_set(&t, "set 1\nrule a v1 shadow ai when running(x) then note\nrule a v2 shadow ai when running(x) then note\n", 0, err, sizeof err));
    CHECK(!mgr_parse_set(&t, "set 1\nbogus line\n", 0, err, sizeof err));
}

static mg_proc mkproc(int pid, const char *name, int cls, uint64_t priv) {
    mg_proc p;
    memset(&p, 0, sizeof p);
    p.pid = pid;
    snprintf(p.name, MG_NAME, "%s", name);
    p.cls = cls;
    p.priv = priv;
    return p;
}

static void test_eval(void) {
    mgr_set s;
    char err[160];
    CHECK(mgr_parse_set(&s, "set 1\n"
                            "rule start v1 active miner when started(map-updater,3000) then reclaim(media-thumbs,200) cooldown 10\n"
                            "rule grow v1 shadow ai when growth(hmi-*,5000) > 30 and free_pct < 50 then freeze(hmi-*)\n"
                            "rule big v1 active operator when private(browser) > 100 then note\n"
                            "rule lvl v1 disabled operator when level >= low then note\n", 0, err, sizeof err));
    mg_state st = { .level = MG_OK, .total = 1024 * MG_MIB, .free = 400 * MG_MIB };
    mg_proc p[3] = { mkproc(10, "map-updater", MG_BACKGROUND, 8 * MG_MIB), mkproc(11, "hmi-app", MG_NORMAL, 100 * MG_MIB),
                     mkproc(12, "browser", MG_BACKGROUND, 50 * MG_MIB) };
    mg_hist_push(&p[1], 1 * S, 60 * MG_MIB);
    mg_hist_push(&p[1], 4 * S, 100 * MG_MIB);
    mgr_procx x[3];
    for (int i = 0; i < 3; ++i) { x[i].mask = mgr_mask_for(&s, p[i].name); x[i].named_ns = 0; }
    x[0].named_ns = 3 * S;                          /* map-updater got its name at t = 3 s */
    mgr_fire f[8];
    int n = mgr_eval(&s, &st, p, x, 3, 5 * S, f, 8);
    /* start: started 2 s ago -> fires; grow: +40 MiB in 5 s and 39% free -> would fire (shadow) */
    CHECK(n == 2 && f[0].rule == 0 && !f[0].shadow && f[1].rule == 1 && f[1].shadow);
    CHECK(s.r[0].fires == 1 && s.r[1].shadow_fires == 1 && s.r[3].evals == 0);
    /* cooldown holds the next firing back */
    n = mgr_eval(&s, &st, p, x, 3, 5 * S + 500 * MG_MS, f, 8);
    CHECK(n == 0);
    /* the started window is over after 3 s; no samples inside the growth window means no growth */
    n = mgr_eval(&s, &st, p, x, 3, 20 * S, f, 8);
    CHECK(n == 0);
    /* private() sums the matches */
    p[2].priv = 150 * MG_MIB;
    n = mgr_eval(&s, &st, p, x, 3, 21 * S, f, 8);
    CHECK(n == 1 && f[0].rule == 2);
    /* a process that is not a valid target */
    mg_proc crit = mkproc(1, "cluster", MG_CRITICAL, 10 * MG_MIB);
    CHECK(!mgr_target_ok(&crit) && mgr_target_ok(&p[0]));
    crit.cls = MG_NORMAL; crit.protected_ = 1;
    CHECK(!mgr_target_ok(&crit));
}

static void test_promotion_guard(void) {
    mgr_set old, next;
    char err[200];
    CHECK(mgr_parse_set(&old, "set 1\nrule a v1 shadow miner when running(x) then note\n", 0, err, sizeof err));
    CHECK(mgr_parse_set(&next, "set 2\nrule a v1 active miner when running(x) then note\n", 0, err, sizeof err));
    CHECK(!mgr_activation_ok(&next, &old, err, sizeof err));            /* never fired in shadow here */
    old.r[0].shadow_fires = 1;
    CHECK(mgr_activation_ok(&next, &old, err, sizeof err));
    CHECK(mgr_parse_set(&next, "set 2\nrule a v1 active miner when running(y) then note\n", 0, err, sizeof err));
    CHECK(!mgr_activation_ok(&next, &old, err, sizeof err));            /* same id, different text */
    CHECK(mgr_parse_set(&next, "set 2\nrule b v1 active ai when running(x) then note\n", 0, err, sizeof err));
    CHECK(!mgr_activation_ok(&next, &old, err, sizeof err));            /* brand-new rule straight to active */
    CHECK(mgr_parse_set(&next, "set 2\nrule a v1 shadow miner when running(x) then note\n", 0, err, sizeof err));
    mgr_adopt_counters(&next, &old);
    CHECK(next.r[0].shadow_fires == 1);
}

static void test_runtime_demotion(void) {
    mgr_set s;
    char err[160], why[96];
    CHECK(mgr_parse_set(&s, "set 1\nrule a v1 active miner when running(x) then reclaim(y,10) cooldown 5\n", 0, err, sizeof err));
    mgr_rule *r = &s.r[0];
    CHECK(!mgr_note_fire(r, 10 * S, why, sizeof why));
    CHECK(!mgr_note_fire(r, 20 * S, why, sizeof why));
    CHECK(!mgr_note_fire(r, 30 * S, why, sizeof why));
    CHECK(mgr_note_fire(r, 40 * S, why, sizeof why) && r->mode == MGR_SHADOW && r->demotions == 1);
    r->mode = MGR_ACTIVE;
    CHECK(!mgr_note_credit(r, 0, why, sizeof why));
    CHECK(!mgr_note_credit(r, 5, why, sizeof why));
    CHECK(!mgr_note_credit(r, 0, why, sizeof why) && !mgr_note_credit(r, 0, why, sizeof why));
    CHECK(mgr_note_credit(r, 0, why, sizeof why) && r->mode == MGR_SHADOW);
}

static void test_fenced_lease(void) {
    mg_lease l;
    memset(&l, 0, sizeof l);
    /* standby (priority 1) takes a free lease */
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, 0, 0, 111, 1 * S) == MG_L2_GRANTED);
    uint64_t e1 = l.epoch, n1 = l.nonce;
    CHECK(mg_lease_token_ok(&l, e1, n1, 2 * S));
    /* another standby cannot take it; a legacy request cannot either */
    CHECK(mg_lease2_update(&l, "other", "standby", 1, 3000, 0, 0, 222, 2 * S) == MG_L2_BUSY);
    CHECK(mg_lease_update(&l, "studio", "solver", 3000, 2 * S) == MG_LEASE_NONE && l.epoch == e1);
    /* renew with the token, not with a guessed one */
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, e1, n1, 0, 3 * S) == MG_L2_RENEWED);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, e1, n1 + 1, 0, 3 * S) == MG_L2_STALE);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, e1 + 1, n1, 0, 3 * S) == MG_L2_STALE);
    /* the primary (priority 2) preempts; the old token is fenced off for good */
    CHECK(mg_lease2_update(&l, "remote", "primary", 2, 3000, 0, 0, 333, 4 * S) == MG_L2_PREEMPTED);
    CHECK(!mg_lease_token_ok(&l, e1, n1, 4 * S) && mg_lease_token_ok(&l, l.epoch, 333, 4 * S) && l.epoch == e1 + 1);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, e1, n1, 0, 4 * S) == MG_L2_STALE);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, 0, 0, 444, 4 * S) == MG_L2_BUSY);
    /* expiry: the token stops working at once, and a standby can take over */
    uint64_t e2 = l.epoch;
    CHECK(!mg_lease_token_ok(&l, e2, 333, 8 * S));
    CHECK(mg_lease2_update(&l, "remote", "primary", 2, 3000, e2, 333, 0, 8 * S) == MG_L2_STALE);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, 0, 0, 555, 8 * S) == MG_L2_GRANTED && l.epoch == e2 + 1);
    /* release needs the token */
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 0, 0, 0, 0, 9 * S) == MG_L2_STALE);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 0, l.epoch, 555, 0, 9 * S) == MG_L2_RELEASED && !l.active);
    /* after a fenced lease, a legacy controller can hold an unfenced one; a fenced request preempts it */
    CHECK(mg_lease_update(&l, "studio", "solver", 3000, 10 * S) == MG_LEASE_GRANTED && !l.fenced);
    CHECK(mg_lease_update(&l, "studio", "solver", 3000, 11 * S) == MG_LEASE_RENEWED);
    CHECK(mg_lease2_update(&l, "local", "standby", 1, 3000, 0, 0, 666, 11 * S) == MG_L2_PREEMPTED && l.fenced);
}

int main(void) {
    test_parse_and_format();
    test_rejections();
    test_sets();
    test_eval();
    test_promotion_guard();
    test_runtime_demotion();
    test_fenced_lease();
    if (failures) { printf("MEMGOV_RULES_TEST_FAIL %d\n", failures); return 1; }
    printf("MEMGOV_RULES_TEST_PASS\n");
    return 0;
}
