/* Native regression tests for the C port of Studio's optimizer.rs. */
#include "../src/supervisor/memgov_solver.h"

static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static int near(double a, double b) { return fabs(a-b) <= fmax(1e-6, fabs(b)*1e-9); }

static mgs_proc process(int pid, const char *name, int cls, int kind, double base, double rate) {
    mgs_proc p = {.pid=pid, .cls=cls, .start=55};
    snprintf(p.name, sizeof p.name, "%s", name);
    p.n = p.head = kind == 2 || kind == 3 ? 32 : 20;
    for (int i = 0; i < p.n; ++i) {
        double t = i*0.5, bytes = (base + rate*t)*MG_MIB;
        if (kind == 2) bytes = ((i/8)%2 == 0 ? 161.0 : 1.0)*MG_MIB;
        if (kind == 3) bytes = fmin(bytes, 300.0*MG_MIB);
        if (kind == 4) bytes = (i < 17 ? 1.0 : 161.0)*MG_MIB;
        p.history[i] = (mgs_point){1000000000ull + (uint64_t)(t*1e9), (uint64_t)bytes};
    }
    return p;
}
static mgs_observation observation(unsigned free_mib, unsigned tn, unsigned tb) {
    mgs_observation o = {.total=1024*MG_MIB, .free=free_mib*MG_MIB, .cap_min=4*MG_MIB,
                         .tier={tn,tb}, .bounds={{850,950},{600,850}}, .reserve=128.0*MG_MIB};
    return o;
}
static void golden_cases(void) {
    /* Exact unrounded results from the unchanged Rust optimize()/simulate(). */
    const double before[] = {7.5, 511.5, 46500, 16200};
    const double after[] = {4, 43.2, 9305.75, 16200};
    const double min_free[] = {800.0*MG_MIB, 153.6*MG_MIB, 128.0*MG_MIB, 60.0*MG_MIB};
    const unsigned free_mib[] = {800,724,257,300}, tn[] = {950,950,875,950};
    for (int k = 0; k < 4; ++k) {
        mgs_proc p[3];
        p[0] = process(1,"cluster",MG_CRITICAL,0,6,0);
        int n = 2;
        if (k == 0) {
            p[1] = process(2,"nav-cache",MG_NORMAL,0,1,0);
            p[2] = process(3,"media-indexer",MG_BACKGROUND,0,20,0); n = 3;
        } else if (k == 1) p[1] = process(3,"media-indexer",MG_BACKGROUND,1,50,20);
        else if (k == 2) {
            p[1] = process(2,"nav-cache",MG_NORMAL,2,0,0);
            p[2] = process(4,"ota-update",MG_BACKGROUND,0,560,0); n = 3;
        } else {
            p[0] = process(1,"cluster",MG_CRITICAL,1,100,8);
            p[1] = process(4,"ota-update",MG_BACKGROUND,0,400,0);
        }
        mgs_model m[3];
        for (int i = 0; i < n; ++i) m[i] = mgs_fit(&p[i]);
        mgs_observation o = observation(free_mib[k], k < 2 ? 900 : 950, k < 2 ? 750 : 850);
        mgs_result r = mgs_optimize(&o, m, n, 0);
        CHECK(near(r.before.cost, before[k]) && near(r.after.cost, after[k]));
        CHECK(near(r.after.min_free, min_free[k]) && r.after.deficit[0] == 0);
        CHECK(r.best.tier[0] == tn[k] && r.best.tier[1] == 850 && r.best.ncap == 0);
        CHECK(r.candidates == (k == 1 ? 60u : 30u));
        CHECK(mgs_improves(&r) == (k == 1 || k == 2));
    }
}
static void model_and_guards(void) {
    mgs_proc p = process(1,"cache",MG_BACKGROUND,4,0,0);
    CHECK(mgs_fit(&p).slope == 0); /* step fills are not trends */
    p = process(1,"leak",MG_BACKGROUND,1,10,20);
    mgs_model m = mgs_fit(&p);
    CHECK(near(m.slope,20.0*MG_MIB) && m.freezable);
    p = process(7,"hmi-app",MG_NORMAL,3,250,5);
    p.cap = 300*MG_MIB; p.remote = 1;
    m = mgs_fit(&p);
    CHECK(near(m.slope,5.0*MG_MIB) && !m.freezable);
    mgs_observation o = observation(300,900,750);
    mgs_plan plan = {.tier={900,750}, .ncap=1, .caps={{7,301*MG_MIB}}};
    CHECK(mgs_valid(&o,&m,1,&plan));
    plan.caps[0].cap = 0;
    CHECK(!mgs_valid(&o,&m,1,&plan)); /* capped demand is not evidence of idleness */
    plan.caps[0].cap = 299*MG_MIB;
    CHECK(!mgs_valid(&o,&m,1,&plan)); /* lowering a limit does not reclaim memory */
    plan.caps[0].cap = 301*MG_MIB; m.remote = 0;
    CHECK(!mgs_valid(&o,&m,1,&plan)); /* leave leak, pressure and configured budgets alone */
    m.remote = 1; m.cls = MG_CRITICAL;
    CHECK(!mgs_valid(&o,&m,1,&plan));
    m.cls = MG_NORMAL; plan.caps[0].pid = 99;
    CHECK(!mgs_valid(&o,&m,1,&plan));
    plan.caps[0].pid = 7; plan.tier[1] = 599;
    CHECK(!mgs_valid(&o,&m,1,&plan));
    plan.tier[1] = 750; plan.ncap = 2; plan.caps[1] = plan.caps[0];
    CHECK(!mgs_valid(&o,&m,1,&plan));
    plan.ncap = 1; plan.caps[0].cap = o.total+1;
    CHECK(!mgs_valid(&o,&m,1,&plan));
    plan.caps[0].cap = 1;
    CHECK(!mgs_valid(&o,&m,1,&plan));
    mgs_result timed = mgs_optimize(&o,&m,1,mgu_now_ms());
    CHECK(timed.timed_out && !mgs_improves(&timed));
    p = process(3,"growing",MG_BACKGROUND,1,10,5); m = mgs_fit(&p);
    o = observation(160,900,750);
    mgs_result r = mgs_optimize(&o,&m,1,0);
    CHECK(mgs_improves(&r) && r.best.ncap == 1 && r.best.caps[0].pid == 3);
    CHECK(r.best.caps[0].cap >= (uint64_t)m.current && r.after.min_free >= o.reserve);
    int order[] = {0};
    m.cap = (uint64_t)m.current - MG_MIB; m.remote = 0; m.slope = 0;
    mgs_plan keep = {.tier={900,750}};
    CHECK(mgs_simulate(&o,&m,1,order,&keep).budget[MG_BACKGROUND] == 0); /* no imaginary reclaim below held memory */
}

static const char *proc_json = "{\"pid\":7,\"start_ns\":55,\"name\":\"worker\",\"class\":\"background\","
    "\"private\":33554432,\"cap\":0,\"cap_reason\":\"none\",\"protected\":0,\"leak\":0}";
static int feed(mgs_state *s, uint64_t t, uint64_t governor, const char *procs, const char *dry, int total_procs) {
    char json[4096]; mj_tok tokens[512]; mj_doc d;
    snprintf(json,sizeof json,"{\"t_ns\":%llu,\"governor_start_ns\":%llu,\"total\":1073741824,\"free\":536870912,"
        "\"dry_run\":%s,\"tiers\":{\"normal\":900,\"background\":750},\"control\":{\"epoch\":9},"
        "\"config\":{\"tier_bounds\":{\"normal\":[850,950],\"background\":[600,850]},"
        "\"levels_pct_free\":{\"critical_exit\":15},\"cap_min\":4194304},\"procs_total\":%d,\"procs\":[%s]}",
        (unsigned long long)t,(unsigned long long)governor,dry,total_procs,procs);
    CHECK(mj_parse(&d,json,strlen(json),tokens,512)>0);
    return mgs_sample(s,&d,0,128);
}
static void telemetry(void) {
    static mgs_state s;
    for (int i = 1; i <= 12; ++i) CHECK(feed(&s,(uint64_t)i*1000000000ull,44,proc_json,"false",1));
    CHECK(s.samples == 6 && s.n == 1 && s.procs[0].n == 12);
    CHECK(near(s.obs.reserve,(1024*0.15+16)*MG_MIB));
    CHECK(!feed(&s,12100000000ull,44,proc_json,"false",1) && s.procs[0].n == 12);
    CHECK(feed(&s,13000000000ull,45,proc_json,"false",1) && s.samples == 1 && s.procs[0].n == 1);
    CHECK(feed(&s,18000000000ull,45,proc_json,"false",1) && s.samples == 1); /* gap */
    CHECK(feed(&s,17000000000ull,45,proc_json,"false",1) && s.samples == 1); /* reorder */
    CHECK(!feed(&s,18000000000ull,45,proc_json,"true",1) && !s.samples);
    CHECK(!feed(&s,18000000000ull,45,proc_json,"false",2)); /* truncated telemetry */
    char duplicate[1024]; snprintf(duplicate,sizeof duplicate,"%s,%s",proc_json,proc_json);
    CHECK(!feed(&s,18000000000ull,45,duplicate,"false",2));
    CHECK(feed(&s,18000000000ull,45,proc_json,"false",1));
    char replaced[512]; snprintf(replaced,sizeof replaced,"%s",proc_json);
    char *identity = strstr(replaced,"55"); memcpy(identity,"56",2);
    CHECK(feed(&s,19000000000ull,45,replaced,"false",1) && s.procs[0].n == 1);
    mgs_forget(&s,999);
    CHECK(s.n == 1 && s.samples > 0); /* unmanaged exits do not stall planning */
    mgs_forget(&s,7);
    CHECK(!s.n && !s.samples);
    char *prot = strstr(replaced,"\"protected\":0"); prot[strlen("\"protected\":")] = '1';
    CHECK(feed(&s,20000000000ull,45,replaced,"false",1) && !s.n);
    mj_tok tokens[8]; mj_doc d;
    const char *bad_numbers = "[true,-1,1.5,1e2,18446744073709551616]";
    CHECK(mj_parse(&d,bad_numbers,strlen(bad_numbers),tokens,8)>0);
    for (int i = 0; i < 5; ++i) CHECK(mgs_uint(&d,mj_at(&d,0,i)) == UINT64_MAX);
    CHECK(sizeof s < 1024*1024);
}

int main(void) {
    golden_cases(); model_and_guards(); telemetry();
    printf("SOLVER_PASS checks=%u\n",checks);
    return 0;
}
