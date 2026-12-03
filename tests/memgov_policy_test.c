/* Unit tests for src/memgov/memgov_policy.h. Builds on the host (gcc) and on QNX (qcc). */
#include "../src/memgov/memgov_policy.h"
#include "../src/memgov/memgov_state.h"

static int failures = 0;
static int crc32_known(void) { return mg_crc32("123456789", 9) == 0xcbf43926u; }   /* the standard check value */
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define S (1000 * MG_MS)
static const uint64_t TOTAL = 1024 * MG_MIB;

static mg_config config_with_rules(void) {
    mg_config c;
    char err[128];
    mg_config_default(&c);
    CHECK(mg_config_line(&c, "rule=cluster:critical", err, sizeof err));
    CHECK(mg_config_line(&c, "rule=nav-*:normal", err, sizeof err));
    CHECK(mg_config_line(&c, "rule=media-indexer:background:killable", err, sizeof err));
    CHECK(mg_config_line(&c, "rule=ota-*:background", err, sizeof err));
    return c;
}

static int count_kind(const mg_action *a, int n, int kind, int pid) {
    int k = 0;
    for (int i = 0; i < n; ++i) if (a[i].kind == kind && (pid < 0 || a[i].pid == pid)) k++;
    return k;
}

static const mg_action *find(const mg_action *a, int n, int kind, int pid) {
    for (int i = 0; i < n; ++i) if (a[i].kind == kind && a[i].pid == pid) return &a[i];
    return NULL;
}

static void test_config(void) {
    mg_config c;
    char err[128];
    mg_config_default(&c);
    CHECK(mg_config_validate(&c, err, sizeof err));
    CHECK(mg_config_line(&c, "  # comment only", err, sizeof err));
    CHECK(mg_config_line(&c, "", err, sizeof err));
    CHECK(mg_config_line(&c, "tier.background=700 # trailing comment", err, sizeof err));
    CHECK(c.tier[MG_BACKGROUND] == 700);
    CHECK(mg_config_line(&c, "leak.growth_mib=16", err, sizeof err));
    CHECK(c.leak_growth == 16 * MG_MIB);
    CHECK(mg_config_line(&c, "leak.window_ms=4000", err, sizeof err));
    CHECK(c.leak_window_ns == 4000 * MG_MS);
    CHECK(mg_config_line(&c, "protect=foo*, bar", err, sizeof err));
    CHECK(mg_is_protected(&c, "foobar") && mg_is_protected(&c, "bar") && !mg_is_protected(&c, "baz"));
    CHECK(mg_config_line(&c, "default=normal", err, sizeof err) && c.default_class == MG_NORMAL);
    CHECK(!mg_config_line(&c, "default=critical", err, sizeof err));
    CHECK(!mg_config_line(&c, "rule=x:superuser", err, sizeof err));
    CHECK(!mg_config_line(&c, "rule=x:normal:sometimes", err, sizeof err));
    CHECK(!mg_config_line(&c, "tier.normal=abc", err, sizeof err));
    CHECK(!mg_config_line(&c, "no_such_key=1", err, sizeof err));
    CHECK(!mg_config_line(&c, "missing equals", err, sizeof err));
    CHECK(mg_config_line(&c, "tier.normal=990", err, sizeof err));
    CHECK(!mg_config_validate(&c, err, sizeof err));     /* above tier_max 950 */
    mg_config_default(&c);
    CHECK(mg_config_line(&c, "level.low=10", err, sizeof err));
    CHECK(!mg_config_validate(&c, err, sizeof err));     /* low below critical_exit */
}

static void test_glob_and_classes(void) {
    CHECK(mg_glob("*", "anything"));
    CHECK(mg_glob("nav-*", "nav-cache"));
    CHECK(!mg_glob("nav-*", "navcache"));
    CHECK(mg_glob("io-sock*", "io-sock"));
    CHECK(mg_glob("d?vc-*", "devc-ser8250"));
    CHECK(mg_glob("*indexer", "media-indexer"));
    CHECK(!mg_glob("*indexer", "media-indexer2"));
    mg_config c = config_with_rules();
    mg_proc p;
    mg_proc_init(&c, &p, 10, "cluster");
    CHECK(p.cls == MG_CRITICAL && p.src == MG_SRC_RULE && !p.protected_);
    mg_proc_init(&c, &p, 11, "media-indexer");
    CHECK(p.cls == MG_BACKGROUND && p.killable);
    mg_proc_init(&c, &p, 12, "sshd");
    CHECK(p.protected_ && p.cls == MG_UNMANAGED);
    mg_proc_init(&c, &p, 13, "some-app");
    CHECK(!p.protected_ && p.cls == MG_UNMANAGED && p.src == MG_SRC_DEFAULT);
    char err[64];
    CHECK(mg_config_line(&c, "rule=sh:background", err, sizeof err));
    mg_proc_init(&c, &p, 14, "sh");
    CHECK(!p.protected_ && p.cls == MG_BACKGROUND);   /* an explicit rule beats the protect list */
}

static void test_levels(void) {
    mg_config c;
    mg_config_default(&c);
    uint64_t pct = TOTAL / 100;
    CHECK(mg_level_next(&c, MG_OK, 40 * pct, TOTAL) == MG_OK);
    CHECK(mg_level_next(&c, MG_OK, 24 * pct, TOTAL) == MG_LOW);
    CHECK(mg_level_next(&c, MG_LOW, 27 * pct, TOTAL) == MG_LOW);     /* hysteresis */
    CHECK(mg_level_next(&c, MG_OK, 27 * pct, TOTAL) == MG_OK);
    CHECK(mg_level_next(&c, MG_LOW, 31 * pct, TOTAL) == MG_OK);
    CHECK(mg_level_next(&c, MG_LOW, 11 * pct, TOTAL) == MG_CRIT);
    CHECK(mg_level_next(&c, MG_CRIT, 13 * pct, TOTAL) == MG_CRIT);
    CHECK(mg_level_next(&c, MG_CRIT, 16 * pct, TOTAL) == MG_LOW);
    CHECK(mg_level_next(&c, MG_CRIT, 40 * pct, TOTAL) == MG_OK);
}

static void test_tiers_on_discovery(void) {
    mg_config c = config_with_rules();
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_proc procs[4];
    mg_proc_init(&c, &procs[0], 1, "cluster");
    mg_proc_init(&c, &procs[1], 2, "nav-cache");
    mg_proc_init(&c, &procs[2], 3, "media-indexer");
    mg_proc_init(&c, &procs[3], 4, "sshd");
    mg_action a[16];
    int n = mg_decide(&c, &st, procs, 4, 1 * S, a, 16);
    CHECK(n == 3);
    CHECK(find(a, n, MG_ACT_TIER, 1) && find(a, n, MG_ACT_TIER, 1)->new_value == 0);
    CHECK(find(a, n, MG_ACT_TIER, 2) && find(a, n, MG_ACT_TIER, 2)->new_value == 900);
    CHECK(find(a, n, MG_ACT_TIER, 3) && find(a, n, MG_ACT_TIER, 3)->new_value == 750);
    CHECK(!find(a, n, MG_ACT_TIER, 4));                        /* protected: never touched */
    n = mg_decide(&c, &st, procs, 4, 2 * S, a, 16);
    CHECK(n == 0);                                              /* nothing changes twice */
    c.tier[MG_BACKGROUND] = 650;
    n = mg_decide(&c, &st, procs, 4, 3 * S, a, 16);
    CHECK(n == 1 && a[0].kind == MG_ACT_TIER && a[0].pid == 3 && a[0].old_value == 750 && a[0].new_value == 650);
}

/* Feeds a process a series: value(t) for t = 0, 0.5 s, ... up to `seconds`, deciding at each step. */
static int run_series(mg_config *c, mg_state *st, mg_proc *p, uint64_t (*value)(uint64_t), uint64_t seconds_x2, int *first_cap_step) {
    mg_action a[16];
    int caps = 0;
    *first_cap_step = -1;
    for (uint64_t i = 0; i <= seconds_x2; ++i) {
        uint64_t t = i * S / 2;
        mg_hist_push(p, t + S, value(t));
        int n = mg_decide(c, st, p, 1, t + S, a, 16);
        int k = count_kind(a, n, MG_ACT_CAP, p->pid);
        if (k && *first_cap_step < 0) *first_cap_step = (int)i;
        caps += k;
    }
    return caps;
}

static uint64_t leak_20mib_s(uint64_t t) { return 8 * MG_MIB + t / MG_MS * 20 * MG_MIB / 1000; }
static uint64_t spike_hold(uint64_t t) { return t < 1 * S ? 8 * MG_MIB + t / MG_MS * 160 * MG_MIB / 1000 : 168 * MG_MIB; }
static uint64_t flat(uint64_t t) { (void)t; return 64 * MG_MIB; }
static uint64_t slow_leak(uint64_t t) { return 8 * MG_MIB + t / MG_MS * 2 * MG_MIB / 1000; }   /* 2 MiB/s */
/* Seen on the target: flat for 4 s, then a 160 MiB route cache filled in under a second. */
static uint64_t late_step(uint64_t t) { return t < 4 * S ? 1 * MG_MIB : t < 5 * S ? 1 * MG_MIB + (t - 4 * S) / MG_MS * 160 * MG_MIB / 1000 : 161 * MG_MIB; }
/* Seen on the target: an OTA buffer that jumps by 32 MiB at once after a long idle period. */
static uint64_t sudden_jump(uint64_t t) { return t < 5 * S ? 1 * MG_MIB : 33 * MG_MIB; }

static void test_leak_detection(void) {
    mg_config c = config_with_rules();
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_proc p;
    int step;
    mg_proc_init(&c, &p, 3, "media-indexer");
    CHECK(run_series(&c, &st, &p, leak_20mib_s, 20, &step) == 1);  /* 10 s */
    CHECK(p.leak && p.cap_reason == MG_CAP_LEAK);
    CHECK(step >= 8 && step <= 11);                                 /* ~4-5.5 s: one window */
    CHECK(p.cap > 0 && p.cap <= p.priv + c.cap_headroom);           /* frozen near usage at detection */

    mg_proc_init(&c, &p, 2, "nav-cache");
    CHECK(run_series(&c, &st, &p, spike_hold, 20, &step) == 0);     /* rise then hold is a spike */
    CHECK(!p.leak);

    mg_proc_init(&c, &p, 2, "nav-cache");
    CHECK(run_series(&c, &st, &p, flat, 20, &step) == 0);

    mg_proc_init(&c, &p, 3, "media-indexer");
    CHECK(run_series(&c, &st, &p, slow_leak, 20, &step) == 0);      /* 10 MiB per 5 s < 32 MiB */

    mg_proc_init(&c, &p, 2, "nav-cache");
    CHECK(run_series(&c, &st, &p, late_step, 20, &step) == 0);      /* a step is not a leak */
    CHECK(!p.leak);

    mg_proc_init(&c, &p, 4, "ota-update");
    CHECK(run_series(&c, &st, &p, sudden_jump, 20, &step) == 0);
    CHECK(!p.leak);

    mg_proc_init(&c, &p, 1, "cluster");
    CHECK(run_series(&c, &st, &p, leak_20mib_s, 20, &step) == 0);   /* critical is never capped */
}

static void test_pressure_freeze_and_release(void) {
    mg_config c = config_with_rules();
    mg_proc procs[3];
    mg_proc_init(&c, &procs[0], 1, "cluster");
    mg_proc_init(&c, &procs[1], 2, "nav-cache");
    mg_proc_init(&c, &procs[2], 3, "ota-update");
    for (int i = 0; i < 3; ++i) mg_hist_push(&procs[i], 0, (uint64_t)(i + 1) * 50 * MG_MIB);
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_action a[16];
    int n = mg_decide(&c, &st, procs, 3, 1 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_CAP, -1) == 0);

    st.free = TOTAL * 20 / 100;                                     /* LOW */
    n = mg_decide(&c, &st, procs, 3, 2 * S, a, 16);
    CHECK(find(a, n, MG_ACT_LEVEL, 0) && find(a, n, MG_ACT_LEVEL, 0)->new_value == MG_LOW);
    CHECK(find(a, n, MG_ACT_CAP, 3) && find(a, n, MG_ACT_CAP, 3)->new_value == 150 * MG_MIB + c.cap_headroom);
    CHECK(!find(a, n, MG_ACT_CAP, 2) && !find(a, n, MG_ACT_CAP, 1));

    st.free = TOTAL * 10 / 100;                                     /* CRITICAL */
    n = mg_decide(&c, &st, procs, 3, 3 * S, a, 16);
    CHECK(find(a, n, MG_ACT_CAP, 2) && !find(a, n, MG_ACT_CAP, 1));
    CHECK(count_kind(a, n, MG_ACT_TERM, -1) == 0);                  /* not killable, and too early */

    st.free = TOTAL * 40 / 100;                                     /* back to OK */
    n = mg_decide(&c, &st, procs, 3, 4 * S, a, 16);
    CHECK(find(a, n, MG_ACT_LEVEL, 0) && count_kind(a, n, MG_ACT_UNCAP, -1) == 0);   /* cooldown */
    n = mg_decide(&c, &st, procs, 3, 9 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_UNCAP, -1) == 2);
    CHECK(procs[1].cap == 0 && procs[2].cap == 0);
}

static void test_unfreeze_backs_off(void) {
    mg_config c = config_with_rules();
    mg_proc p;
    mg_proc_init(&c, &p, 4, "ota-update");
    mg_hist_push(&p, 0, 300 * MG_MIB);
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_action a[16];
    uint64_t t = 10 * S;
    mg_decide(&c, &st, &p, 1, t, a, 16);                        /* tier */
    for (int round = 1; round <= 3; ++round) {
        st.free = TOTAL * 20 / 100;                              /* LOW: frozen */
        int n = mg_decide(&c, &st, &p, 1, t, a, 16);
        CHECK(find(a, n, MG_ACT_CAP, 4) && p.freezes == round);
        st.free = TOTAL * 40 / 100;                              /* OK again */
        uint64_t wait = c.unfreeze_cooldown_ns << (round - 1);   /* 5 s, 10 s, 20 s */
        n = mg_decide(&c, &st, &p, 1, t + wait - 1 * MG_MS, a, 16);
        CHECK(count_kind(a, n, MG_ACT_UNCAP, -1) == 0);
        n = mg_decide(&c, &st, &p, 1, t + wait, a, 16);
        CHECK(count_kind(a, n, MG_ACT_UNCAP, -1) == 1);
        t += wait + 1 * S;
    }
}

static void test_leak_cap_is_sticky(void) {
    mg_config c = config_with_rules();
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_proc p;
    int step;
    mg_proc_init(&c, &p, 3, "media-indexer");
    run_series(&c, &st, &p, leak_20mib_s, 20, &step);
    mg_action a[16];
    int n = mg_decide(&c, &st, &p, 1, 60 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_UNCAP, -1) == 0 && p.cap_reason == MG_CAP_LEAK);
}

static void test_terminate_last_resort(void) {
    mg_config c = config_with_rules();
    mg_proc procs[3];
    mg_proc_init(&c, &procs[0], 1, "cluster");
    mg_proc_init(&c, &procs[1], 3, "media-indexer");         /* killable */
    mg_proc_init(&c, &procs[2], 4, "ota-update");             /* background, not killable, larger */
    mg_hist_push(&procs[0], 0, 400 * MG_MIB);
    mg_hist_push(&procs[1], 0, 100 * MG_MIB);
    mg_hist_push(&procs[2], 0, 300 * MG_MIB);
    mg_state st = { .total = TOTAL, .free = TOTAL * 5 / 100 };
    mg_action a[16];
    int n = mg_decide(&c, &st, procs, 3, 10 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_TERM, -1) == 0);
    n = mg_decide(&c, &st, procs, 3, 12 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_TERM, -1) == 0);           /* 2 s < kill_after 3 s */
    n = mg_decide(&c, &st, procs, 3, 13 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_TERM, -1) == 1 && find(a, n, MG_ACT_TERM, 3));
    n = mg_decide(&c, &st, procs, 3, 20 * S, a, 16);
    CHECK(count_kind(a, n, MG_ACT_TERM, -1) == 0);           /* no other killable process */
}

static void test_remote_guards(void) {
    mg_config c = config_with_rules();
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    mg_proc crit, nav, bg, sshd;
    mg_proc_init(&c, &crit, 1, "cluster");
    mg_proc_init(&c, &nav, 2, "nav-cache");
    mg_proc_init(&c, &bg, 3, "media-indexer");
    mg_proc_init(&c, &sshd, 4, "sshd");
    mg_action cap;
    int has;
    char msg[160];
    uint64_t t = 100 * S;
    CHECK(mg_remote_set_proc(&c, &st, &sshd, MG_BACKGROUND, -1, 0, t, &cap, &has, msg, sizeof msg) != 0);
    CHECK(mg_remote_set_proc(&c, &st, &nav, MG_CRITICAL, -1, 0, t, &cap, &has, msg, sizeof msg) != 0);
    CHECK(mg_remote_set_proc(&c, &st, &crit, MG_BACKGROUND, -1, 0, t, &cap, &has, msg, sizeof msg) != 0);
    CHECK(mg_remote_set_proc(&c, &st, &crit, -1, 64 * MG_MIB, 0, t, &cap, &has, msg, sizeof msg) != 0);
    /* dry-run changes nothing and does not use the rate budget */
    CHECK(mg_remote_set_proc(&c, &st, &nav, MG_BACKGROUND, 64 * MG_MIB, 1, t, &cap, &has, msg, sizeof msg) == 0);
    CHECK(nav.cls == MG_NORMAL && nav.cap == 0 && !has && strstr(msg, "dry-run"));
    /* accepted, with the cap raised to cap.min */
    CHECK(mg_remote_set_proc(&c, &st, &nav, MG_BACKGROUND, 1024, 0, t, &cap, &has, msg, sizeof msg) == 0);
    CHECK(nav.cls == MG_BACKGROUND && nav.src == MG_SRC_REMOTE && has && cap.kind == MG_ACT_CAP && cap.new_value == c.cap_min);
    /* the same process again within the cooldown */
    CHECK(mg_remote_set_proc(&c, &st, &nav, -1, 0, 0, t + 1 * S, &cap, &has, msg, sizeof msg) == 16);
    /* rate limit: 2 per second in total */
    CHECK(mg_remote_set_proc(&c, &st, &bg, -1, 32 * MG_MIB, 0, t, &cap, &has, msg, sizeof msg) == 0);
    mg_proc other;
    mg_proc_init(&c, &other, 5, "ota-update");
    CHECK(mg_remote_set_proc(&c, &st, &other, -1, 32 * MG_MIB, 0, t, &cap, &has, msg, sizeof msg) == 11);
    CHECK(mg_remote_set_proc(&c, &st, &other, -1, 32 * MG_MIB, 0, t + 2 * S, &cap, &has, msg, sizeof msg) == 0);
    /* uncap after the cooldown */
    CHECK(mg_remote_set_proc(&c, &st, &nav, -1, 0, 0, t + 10 * S, &cap, &has, msg, sizeof msg) == 0);
    CHECK(has && cap.kind == MG_ACT_UNCAP && nav.cap == 0);
}

static void test_remote_tier(void) {
    mg_config c = config_with_rules();
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    char msg[160];
    CHECK(mg_remote_set_tier(&c, &st, MG_CRITICAL, 500, 0, 1 * S, msg, sizeof msg) != 0);
    CHECK(mg_remote_set_tier(&c, &st, MG_BACKGROUND, 100, 1, 1 * S, msg, sizeof msg) == 0 && c.tier[MG_BACKGROUND] == 750);
    CHECK(mg_remote_set_tier(&c, &st, MG_BACKGROUND, 100, 0, 1 * S, msg, sizeof msg) == 0 && c.tier[MG_BACKGROUND] == 600);
    CHECK(strstr(msg, "clamped") != NULL);
    CHECK(mg_remote_set_tier(&c, &st, MG_NORMAL, 920, 0, 1 * S, msg, sizeof msg) == 0 && c.tier[MG_NORMAL] == 920);
    CHECK(mg_remote_set_tier(&c, &st, MG_NORMAL, 900, 0, 1 * S, msg, sizeof msg) == 11);   /* third in 1 s */
}

static void test_lease_and_fallback(void) {
    mg_config c = config_with_rules();
    uint32_t base[MG_NCLASS];
    mg_config_commit(&c, base);
    mg_lease l;
    memset(&l, 0, sizeof l);
    CHECK(mg_lease_update(&l, "studio", "solver", 3000, 1 * S) == MG_LEASE_GRANTED);
    CHECK(mg_lease_update(&l, "studio", "solver", 3000, 2 * S) == MG_LEASE_RENEWED && l.renewals == 1);
    CHECK(mg_lease_update(&l, "studio", "advisor", 3000, 2 * S) == MG_LEASE_GRANTED);   /* mode change */
    CHECK(!mg_lease_expired(&l, 5 * S) && mg_lease_expired(&l, 5 * S + 1));
    CHECK(mg_lease_update(&l, "studio", "advisor", 0, 3 * S) == MG_LEASE_RELEASED && !l.active);
    CHECK(mg_lease_update(&l, "studio", "advisor", 0, 3 * S) == MG_LEASE_NONE);

    /* The controller tightened a tier and capped two processes; memgov capped a third for a leak. */
    mg_state st = { .total = TOTAL, .free = TOTAL / 2 };
    char msg[160];
    CHECK(mg_remote_set_tier(&c, &st, MG_BACKGROUND, 650, 0, 10 * S, msg, sizeof msg) == 0);
    mg_proc ps[3];
    mg_proc_init(&c, &ps[0], 1, "ota-update");
    mg_proc_init(&c, &ps[1], 2, "nav-cache");
    mg_proc_init(&c, &ps[2], 3, "media-indexer");
    mg_action cap;
    int has;
    CHECK(mg_remote_set_proc(&c, &st, &ps[0], -1, 200 * MG_MIB, 0, 11 * S, &cap, &has, msg, sizeof msg) == 0 && has);
    CHECK(mg_remote_set_proc(&c, &st, &ps[1], -1, 100 * MG_MIB, 0, 12 * S, &cap, &has, msg, sizeof msg) == 0 && has);
    ps[2].cap = 40 * MG_MIB; ps[2].cap_reason = MG_CAP_LEAK; ps[2].leak = 1;
    mg_action out[8];
    int tiers = 0;
    int n = mg_fallback(&c, base, ps, 3, 20 * S, out, 8, &tiers);
    CHECK(n == 2 && tiers == 1 && c.tier[MG_BACKGROUND] == base[MG_BACKGROUND]);
    CHECK(find(out, n, MG_ACT_UNCAP, 1) && find(out, n, MG_ACT_UNCAP, 2) && !find(out, n, MG_ACT_UNCAP, 3));
    CHECK(ps[0].cap == 0 && ps[1].cap == 0 && ps[2].cap == 40 * MG_MIB);
    CHECK(ps[0].remote_ns == 0);                     /* a new controller is not held back by the cooldown */
    /* a second fallback has nothing left to undo */
    CHECK(mg_fallback(&c, base, ps, 3, 21 * S, out, 8, &tiers) == 0 && tiers == 0);
}

static void test_budgets(void) {
    mg_config c = config_with_rules();
    char err[128];
    CHECK(mg_config_line(&c, "rule=fw-check:background:budget=2", err, sizeof err));
    CHECK(mg_config_line(&c, "rule=hmi:normal:killable:budget=64", err, sizeof err));
    CHECK(!mg_config_line(&c, "rule=dash:critical:budget=8", err, sizeof err));     /* critical is never capped */
    CHECK(!mg_config_line(&c, "rule=x:background:budget=0", err, sizeof err));
    CHECK(!mg_config_line(&c, "rule=x:background:budget=lots", err, sizeof err));
    CHECK(!mg_config_line(&c, "rule=x:background:killable:sometimes", err, sizeof err));
    uint32_t base[MG_NCLASS];
    mg_config_commit(&c, base);
    mg_state st = { .total = TOTAL, .free = TOTAL / 2, .level = MG_OK };
    mg_proc ps[2];
    mg_proc_init(&c, &ps[0], 1, "fw-check");
    mg_proc_init(&c, &ps[1], 2, "hmi");
    CHECK(ps[0].budget == 2 * MG_MIB && ps[1].budget == 64 * MG_MIB && ps[1].killable);
    mg_hist_push(&ps[0], 1 * S, 600 * 1024);
    mg_hist_push(&ps[1], 1 * S, 10 * MG_MIB);

    /* discovery: the tier and the budget are applied together */
    mg_action out[16];
    int n = mg_decide(&c, &st, ps, 2, 1 * S, out, 16);
    const mg_action *a = find(out, n, MG_ACT_CAP, 1);
    CHECK(a && a->new_value == 2 * MG_MIB && ps[0].cap_reason == MG_CAP_BUDGET);
    CHECK(find(out, n, MG_ACT_TIER, 1) != NULL);
    CHECK(mg_decide(&c, &st, ps, 2, 2 * S, out, 16) == 0);          /* stable */

    /* At CRITICAL a pressure freeze tightens a budget to the current usage, and releases it back
     * to the budget, never to unlimited. A freeze never loosens a budget that is already tighter
     * (fw-check: usage + headroom is below cap.min = 4 MiB > its 2 MiB budget). */
    st.free = TOTAL / 10;
    mg_hist_push(&ps[1], 3 * S, 10 * MG_MIB);
    n = mg_decide(&c, &st, ps, 2, 3 * S, out, 16);
    a = find(out, n, MG_ACT_CAP, 2);
    CHECK(a && a->old_value == 64 * MG_MIB && a->new_value == 11 * MG_MIB && ps[1].cap_reason == MG_CAP_PRESSURE);
    CHECK(!find(out, n, MG_ACT_CAP, 1) && ps[0].cap == 2 * MG_MIB && ps[0].cap_reason == MG_CAP_BUDGET);
    st.free = TOTAL / 2;
    n = mg_decide(&c, &st, ps, 2, 4 * S, out, 16);                    /* level back to ok */
    n = mg_decide(&c, &st, ps, 2, 20 * S, out, 16);
    a = find(out, n, MG_ACT_CAP, 2);
    CHECK(a && a->new_value == 64 * MG_MIB && ps[1].cap_reason == MG_CAP_BUDGET && !find(out, n, MG_ACT_UNCAP, 2));

    /* a remote cap can only be tighter than the budget; removing it restores the budget */
    char msg[160];
    mg_action cap;
    int has;
    CHECK(mg_remote_set_proc(&c, &st, &ps[1], -1, 256 * MG_MIB, 0, 30 * S, &cap, &has, msg, sizeof msg) == 0);
    CHECK(!has && ps[1].cap == 64 * MG_MIB && strstr(msg, "within its budget"));
    CHECK(mg_remote_set_proc(&c, &st, &ps[1], -1, 32 * MG_MIB, 0, 40 * S, &cap, &has, msg, sizeof msg) == 0);
    CHECK(has && ps[1].cap == 32 * MG_MIB && ps[1].cap_reason == MG_CAP_REMOTE);
    /* the controller disappears: back to the budget, not to unlimited */
    n = mg_fallback(&c, base, ps, 2, 50 * S, out, 16, NULL);
    a = find(out, n, MG_ACT_CAP, 2);
    CHECK(n == 1 && a && a->new_value == 64 * MG_MIB && ps[1].cap_reason == MG_CAP_BUDGET);
    CHECK(mg_remote_set_proc(&c, &st, &ps[1], -1, 0, 0, 60 * S, &cap, &has, msg, sizeof msg) == 0);
    CHECK(ps[1].cap == 64 * MG_MIB);
}

/* A grant raises a budget for a while: remote caps stay within budget + grant, a pressure freeze can
 * still tighten it, its end brings the budget back. Plus the verified-credit and headroom rules. */
static void test_grants(void) {
    mg_config c = config_with_rules();
    char err[128];
    CHECK(mg_config_line(&c, "rule=tiles-*:normal:budget=16", err, sizeof err));
    CHECK(mg_config_line(&c, "grant.reserve_pct=15", err, sizeof err) && c.grant_reserve_pct == 15);
    CHECK(!mg_config_line(&c, "grant.reserve_pct=lots", err, sizeof err));
    mg_config bad = c;
    bad.grant_reserve_pct = 100;
    CHECK(!mg_config_validate(&bad, err, sizeof err));
    CHECK(mg_config_validate(&c, err, sizeof err));
    mg_state st = { .total = TOTAL, .free = TOTAL / 2, .level = MG_OK };
    mg_proc p;
    mg_proc_init(&c, &p, 7, "tiles-nav");
    mg_hist_push(&p, 1 * S, 10 * MG_MIB);
    mg_action out[16];
    mg_decide(&c, &st, &p, 1, 1 * S, out, 16);
    CHECK(p.cap == 16 * MG_MIB && mg_budget(&p) == 16 * MG_MIB);

    p.grant = 184 * MG_MIB;                                           /* memgov granted 184 MiB */
    int n = mg_decide(&c, &st, &p, 1, 2 * S, out, 16);
    const mg_action *a = find(out, n, MG_ACT_CAP, 7);
    CHECK(a && a->old_value == 16 * MG_MIB && a->new_value == 200 * MG_MIB && p.cap_reason == MG_CAP_BUDGET && strstr(a->reason, "grant"));
    CHECK(mg_decide(&c, &st, &p, 1, 3 * S, out, 16) == 0);           /* stable */
    char msg[160];
    mg_action cap;
    int has;
    CHECK(mg_remote_set_proc(&c, &st, &p, -1, 512 * MG_MIB, 0, 4 * S, &cap, &has, msg, sizeof msg) == 0 && !has && p.cap == 200 * MG_MIB);

    mg_hist_push(&p, 5 * S, 120 * MG_MIB);                           /* CRITICAL: frozen at usage like any budget */
    st.free = TOTAL / 10;
    n = mg_decide(&c, &st, &p, 1, 5 * S, out, 16);
    a = find(out, n, MG_ACT_CAP, 7);
    CHECK(a && a->new_value == 121 * MG_MIB && p.cap_reason == MG_CAP_PRESSURE);
    st.free = TOTAL / 2;
    mg_decide(&c, &st, &p, 1, 6 * S, out, 16);
    n = mg_decide(&c, &st, &p, 1, 20 * S, out, 16);
    a = find(out, n, MG_ACT_CAP, 7);
    CHECK(a && a->new_value == 200 * MG_MIB);                        /* released back to budget + grant */

    p.grant = 0;                                                      /* the grant ends */
    n = mg_decide(&c, &st, &p, 1, 30 * S, out, 16);
    a = find(out, n, MG_ACT_CAP, 7);
    CHECK(a && a->new_value == 16 * MG_MIB && strstr(a->reason, "grant ended"));

    mg_proc q;                                                        /* no budget: a grant never caps it */
    mg_proc_init(&c, &q, 8, "nav-cache");
    q.grant = 100 * MG_MIB;
    mg_hist_push(&q, 1 * S, 10 * MG_MIB);
    n = mg_decide(&c, &st, &q, 1, 31 * S, out, 16);
    CHECK(!find(out, n, MG_ACT_CAP, 8) && q.cap == 0 && mg_budget(&q) == 0);

    CHECK(mg_credit(100 * MG_MIB, 300 * MG_MIB, 220 * MG_MIB) == 80 * MG_MIB);   /* claims more than it freed */
    CHECK(mg_credit(50 * MG_MIB, 300 * MG_MIB, 220 * MG_MIB) == 50 * MG_MIB);
    CHECK(mg_credit(50 * MG_MIB, 300 * MG_MIB, 320 * MG_MIB) == 0);              /* grew meanwhile */
    CHECK(mg_headroom(400 * MG_MIB, 150 * MG_MIB, 100 * MG_MIB) == (int64_t)(150 * MG_MIB));
    CHECK(mg_headroom(100 * MG_MIB, 150 * MG_MIB, 0) < 0);
    CHECK(mg_grant_size((int64_t)(150 * MG_MIB), 200 * MG_MIB, 64 * MG_MIB) == 150 * MG_MIB);   /* partial */
    CHECK(mg_grant_size((int64_t)(150 * MG_MIB), 100 * MG_MIB, 64 * MG_MIB) == 100 * MG_MIB);
    CHECK(mg_grant_size((int64_t)(50 * MG_MIB), 200 * MG_MIB, 64 * MG_MIB) == 0);              /* below its minimum */
    CHECK(mg_grant_size(-5, 200 * MG_MIB, 0) == 0);
}

/* The journal of limits in force (memgov_state.h): format, torn writes, the restore rule. */
static void test_state_journal(void) {
    static char file[2 * MG_STATE_SLOT];
    static mg_state_entry in[3], out[MG_STATE_MAX];
    memset(in, 0, sizeof in);
    in[0] = (mg_state_entry){ .pid = 4100, .start_ns = 123456789, .kind = MG_LIM_DATA, .applied = 64 * MG_MIB, .orig = MG_LIM_INF };
    snprintf(in[0].name, sizeof in[0].name, "hmi-app");
    in[1] = (mg_state_entry){ .pid = 4100, .start_ns = 123456789, .kind = MG_LIM_FREEMEM, .applied = 900, .orig = MG_LIM_INF };
    snprintf(in[1].name, sizeof in[1].name, "hmi-app");
    in[2] = (mg_state_entry){ .pid = 77, .start_ns = 0, .kind = MG_LIM_DATA, .applied = 8 * MG_MIB, .orig = 400 * MG_MIB };
    snprintf(in[2].name, sizeof in[2].name, "name with spaces");
    uint64_t seq = 0;
    int damaged = 0;

    /* round trip in slot 1 (seq 1), nothing in slot 0 */
    memset(file, 0, sizeof file);
    size_t len = mg_state_format(file + MG_STATE_SLOT, MG_STATE_SLOT, 1, in, 3);
    CHECK(len > 0);
    int n = mg_state_read(file, MG_STATE_SLOT + len, out, MG_STATE_MAX, &seq, &damaged);
    CHECK(n == 3 && seq == 1 && damaged == 0);
    CHECK(out[0].pid == 4100 && out[0].start_ns == 123456789 && out[0].kind == MG_LIM_DATA && out[0].applied == 64 * MG_MIB && out[0].orig == MG_LIM_INF);
    CHECK(strcmp(out[0].name, "hmi-app") == 0 && out[1].kind == MG_LIM_FREEMEM && out[1].applied == 900);
    CHECK(out[2].orig == 400 * MG_MIB && strcmp(out[2].name, "name with spaces") == 0);

    /* seq 2 goes to slot 0 with one entry: the newest valid slot wins */
    mg_state_format(file, MG_STATE_SLOT, 2, in, 1);
    n = mg_state_read(file, sizeof file, out, MG_STATE_MAX, &seq, &damaged);
    CHECK(n == 1 && seq == 2 && damaged == 0);

    /* a save torn by a crash (half of slot 0 written) leaves the previous record (slot 1) */
    len = mg_state_format(file, MG_STATE_SLOT, 3, in, 3);
    file[len / 2] ^= 0x5a;
    n = mg_state_read(file, sizeof file, out, MG_STATE_MAX, &seq, &damaged);
    CHECK(n == 3 && seq == 1 && damaged == 1);

    /* both slots damaged: unreadable, the caller touches nothing */
    file[MG_STATE_SLOT + 10] ^= 0x5a;
    n = mg_state_read(file, sizeof file, out, MG_STATE_MAX, &seq, &damaged);
    CHECK(n == -1 && damaged == 2);
    /* an empty file is not an error */
    memset(file, 0, sizeof file);
    CHECK(mg_state_read(file, sizeof file, out, MG_STATE_MAX, &seq, &damaged) == 0);
    /* the old one-line-per-limit format (version 2) is not misread */
    snprintf(file, sizeof file, "4100 data 67108864 hmi-app\n");
    CHECK(mg_state_read(file, strlen(file), out, MG_STATE_MAX, &seq, &damaged) == -1);

    /* the restore rule */
    uint64_t t = 0;
    CHECK(mg_state_restore_target(&in[0], 0, 64 * MG_MIB, MG_LIM_INF, &t) == MG_RESTORE_GONE);       /* PID reused */
    CHECK(mg_state_restore_target(&in[0], 1, 32 * MG_MIB, MG_LIM_INF, &t) == MG_RESTORE_CHANGED);    /* changed since */
    CHECK(mg_state_restore_target(&in[0], 1, 64 * MG_MIB, MG_LIM_INF, &t) == MG_RESTORE_DO && t == MG_LIM_INF);
    CHECK(mg_state_restore_target(&in[2], 1, 8 * MG_MIB, MG_LIM_INF, &t) == MG_RESTORE_DO && t == 400 * MG_MIB);   /* original, not unlimited */
    CHECK(mg_state_restore_target(&in[2], 1, 8 * MG_MIB, 300 * MG_MIB, &t) == MG_RESTORE_DO && t == 300 * MG_MIB); /* never above the hard limit */
    CHECK(crc32_known());
}

/* Writes a journal by hand, for the VM tests (identity and torn-journal checks):
 *   memgov_policy_test --write-journal <file> <pid> <start_ns> <data|freemem> <applied> <orig|inf> <name> [--tear] */
static int write_journal(int argc, char **argv) {
    if (argc < 9) { fprintf(stderr, "usage: memgov_policy_test --write-journal <file> <pid> <start_ns> <data|freemem> <applied> <orig|inf> <name> [--tear]\n"); return 2; }
    mg_state_entry e;
    memset(&e, 0, sizeof e);
    e.pid = atoi(argv[3]);
    e.start_ns = strtoull(argv[4], NULL, 10);
    e.kind = strcmp(argv[5], "freemem") == 0 ? MG_LIM_FREEMEM : MG_LIM_DATA;
    e.applied = strtoull(argv[6], NULL, 10);
    e.orig = strcmp(argv[7], "inf") == 0 ? MG_LIM_INF : strtoull(argv[7], NULL, 10);
    snprintf(e.name, sizeof e.name, "%s", argv[8]);
    static char slot[MG_STATE_SLOT];
    size_t len = mg_state_format(slot, sizeof slot, 1, &e, 1);
    if (argc > 9 && strcmp(argv[9], "--tear") == 0) len /= 2;     /* a save cut short by a crash */
    FILE *f = fopen(argv[2], "wb");
    if (!f || fwrite(slot, 1, len, f) != len) { perror("write-journal"); return 1; }
    fclose(f);
    printf("journal written: %zu bytes\n", len);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--write-journal") == 0) return write_journal(argc, argv);
    test_config();
    test_glob_and_classes();
    test_levels();
    test_tiers_on_discovery();
    test_leak_detection();
    test_pressure_freeze_and_release();
    test_leak_cap_is_sticky();
    test_unfreeze_backs_off();
    test_terminate_last_resort();
    test_remote_guards();
    test_remote_tier();
    test_lease_and_fallback();
    test_budgets();
    test_grants();
    test_state_journal();
    if (failures) { printf("MEMGOV_POLICY_TEST_FAIL %d\n", failures); return 1; }
    printf("MEMGOV_POLICY_TEST_PASS\n");
    return 0;
}
