/* Real QNX lifecycle checks; run only inside the isolated test guest. */
#include <signal.h>
#include <spawn.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include "../src/common/mg_util.h"
#include "../src/memgov/memgov_api.h"
#include "../src/memgov/memgov_proc.h"

extern char **environ;
static pid_t runtime = -1;
static int detached_running;
static int control(const char *command);
static unsigned checks;
static const char *data = "/testdata/run test's";
static const char *run_log = "/dev/shmem/launcher.log";
static char text[65536];

static int wait_code(pid_t pid, unsigned ms) {
    uint64_t until = mgu_now_ms() + ms;
    do {
        int status;
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (got < 0 && errno != EINTR) return -1;
        mgu_sleep_ms(50);
    } while (mgu_now_ms() < until);
    return -1;
}
static void emergency_stop(void) {
    if (runtime > 0) { kill(runtime, SIGTERM); wait_code(runtime, 15000); }
    if (detached_running) control("stop");
}
static void check(int ok, const char *name) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (!ok) {
        if (mgu_read_file(run_log, text, sizeof text) >= 0) puts(text);
        exit(1);
    }
    ++checks;
}
static int contains(const char *path, const char *needle) {
    return mgu_read_file(path, text, sizeof text) >= 0 && strstr(text, needle) != NULL;
}
static void write_text(const char *path, const char *value) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(value, f);
    fclose(f);
}
static pid_t launch(char **args, const char *log) {
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&files, 1, log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&files, 1, 2);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    pid_t pid = -1;
    int error = posix_spawn(&pid, args[0], &files, &attr, args, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&files);
    if (error) { fprintf(stderr, "test spawn: %s\n", strerror(error)); exit(1); }
    return pid;
}
static int read_status(memgov_status_t *s) {
    uint64_t ns = 200000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    int fd = open(MEMGOV_PATH, O_RDONLY);
    if (fd < 0) return 0;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    int error = devctl(fd, DCMD_MEMGOV_STATUS, s, sizeof *s, NULL);
    close(fd);
    return error == EOK;
}
static int wait_running(int old_pid, int lease) {
    uint64_t until = mgu_now_ms() + 18000;
    do {
        memgov_status_t s = {0};
        if (read_status(&s) && !s.dry_run && s.pid != old_pid &&
            (!lease || (s.lease_active && !strcmp(s.lease_holder, "local"))) && contains(run_log, "memgov-run: ready;")) return 1;
        mgu_sleep_ms(100);
    } while (mgu_now_ms() < until);
    return 0;
}
static pid_t service_pid(const char *name) {
    if (mgu_read_file(run_log, text, sizeof text) < 0) return -1;
    char marker[80];
    snprintf(marker, sizeof marker, "started %s pid=", name);
    char *p = NULL, *next = text;
    while ((next = strstr(next, marker))) { p = next; next += strlen(marker); }
    return p ? (pid_t)strtol(p + strlen(marker), NULL, 10) : -1;
}
static void start_runtime(const char *policy, const char *sup) {
    char *args[] = {"/proc/boot/memgov-run", "--foreground", "-d", (char *)data, "-c", (char *)policy, "-s", (char *)sup, NULL};
    runtime = launch(args, run_log);
}

static int control(const char *command) {
    char *args[] = {"/proc/boot/memgov-run", (char *)command, NULL};
    return wait_code(launch(args, "/dev/shmem/control.log"), 50000);
}

static void detached_case(void) {
    const char *previous_log = run_log;
    run_log = "/testdata/detached/memgov-run.log";
    const char *policy = "/dev/shmem/detached-policy.conf", *sup = "/dev/shmem/detached-supervisor.conf";
    write_text(policy, "rule=memgov-run-test:normal:budget=64\n");
    write_text(sup, "ai.provider=none\nsolver=0\nplan=0\nminer=0\n");
    check(control("status") == 1 && contains("/dev/shmem/control.log", "not running"), "status reports a stopped launcher");
    check(control("stop") == 0 && control("restart") == 1, "stop is idempotent and restart requires a running launcher");
    struct rlimit original, limit;
    check(getrlimit(RLIMIT_DATA, &original) == 0, "capture limit before detached startup");
    char *args[] = {"/proc/boot/memgov-run", "-c", (char *)policy, "-s", (char *)sup, "-d", "/testdata/detached", NULL};
    detached_running = 1;
    check(wait_code(launch(args, "/dev/shmem/detach-start.log"), 25000) == 0 && wait_running(0, 1),
          "default startup returns only after the detached services are ready");
    check(control("status") == 0 && contains("/dev/shmem/control.log", "running pid="), "status finds the daemon without its config paths");
    long daemon = 0;
    sscanf(text, "memgov-run: running pid=%ld", &daemon);
    check(daemon > 0 && getsid((pid_t)daemon) == daemon && getpgid((pid_t)daemon) == daemon,
          "daemon has its own session and process group after the caller exits");
    check(kill((pid_t)daemon, SIGHUP) == 0, "deliver terminal hangup to detached launcher");
    mgu_sleep_ms(700);
    check(control("status") == 0 && wait_running(0, 1), "terminal hangup leaves detached control running");
    check(getrlimit(RLIMIT_DATA, &limit) == 0 && limit.rlim_cur == 64 * 1024 * 1024, "detached runtime enforces its chosen policy");
    write_text("/testdata/detached/kb/keep.txt", "keep across restart\n");
    memgov_status_t before = {0}, after = {0};
    check(read_status(&before), "read controller before command restart");
    check(control("restart") == 0 && read_status(&after) && after.pid != before.pid && after.lease_active,
          "restart acknowledges a fresh controller with an active local lease");
    check(getrlimit(RLIMIT_DATA, &limit) == 0 && limit.rlim_cur == 64 * 1024 * 1024 &&
          contains("/testdata/detached/kb/keep.txt", "keep across restart"), "restart retains config paths and persistent knowledge");
    pid_t agent_pid = service_pid("memgov-agent");
    check(agent_pid > 0 && kill(agent_pid, SIGKILL) == 0, "inject detached agent failure");
    uint64_t until = mgu_now_ms() + 8000;
    while (!contains(run_log, "degraded;") && mgu_now_ms() < until) mgu_sleep_ms(100);
    check(control("status") == 1 && contains("/dev/shmem/control.log", "degraded"), "status exposes degraded service health");
    check(control("restart") == 0 && control("status") == 0, "restart restores a degraded stack");
    unlink(policy);
    check(control("stop") == 0, "stop works even if the startup config was removed");
    detached_running = 0;
    check(access(MEMGOV_PATH, F_OK) != 0 && access("/dev/name/local/memgov-run", F_OK) != 0 &&
          access("/testdata/detached/agent.sock", F_OK) != 0, "stop acknowledges after services and registration are removed");
    check(getrlimit(RLIMIT_DATA, &limit) == 0 && limit.rlim_cur == original.rlim_cur && limit.rlim_max == original.rlim_max,
          "command stop restores the exact original process limit");
    write_text(policy, "rule=memgov-run-test:normal:budget=64\n");
    write_text(sup, "unknown-setting=1\n");
    check(wait_code(launch(args, "/dev/shmem/detach-failed.log"), 25000) == 1 && access(MEMGOV_PATH, F_OK) != 0,
          "detached startup failure is returned to its caller after cleanup");
    write_text(sup, "ai.provider=none\nsolver=0\nplan=0\nminer=0\n");
    detached_running = 1;
    check(wait_code(launch(args, "/dev/shmem/detach-start.log"), 25000) == 0, "start detached stack after startup failure");
    write_text(sup, "unknown-setting=1\n");
    check(control("restart") == 1 && access(MEMGOV_PATH, F_OK) != 0 && access("/dev/name/local/memgov-run", F_OK) != 0,
          "failed restart reports failure and leaves no partial controller");
    detached_running = 0;
    run_log = previous_log;
}
static void stop_runtime(int signal_number, int expected) {
    pid_t g = service_pid("memgov-guard"), a = service_pid("memgov-agent"), s = service_pid("memgov-supervisor");
    memgov_status_t before = {0};
    read_status(&before);
    kill(runtime, signal_number);
    int code = wait_code(runtime, 15000);
    if (code >= 0) runtime = -1;
    check(code == expected, "launcher exits with expected status");
    check(access(MEMGOV_PATH, F_OK) != 0, "memgov resource removed after stop");
    check(g > 0 && a > 0 && s > 0 && kill(g, 0) != 0 && kill(a, 0) != 0 && kill(s, 0) != 0 &&
          (!before.pid || kill(before.pid, 0) != 0), "no owned services left running");
    check(access("/testdata/run test's/agent.sock", F_OK) != 0, "owned agent socket removed");
}

static void advisor_case(const char *provider, const char *mode, const char *expected) {
    char config[512], marker[64];
    snprintf(config, sizeof config, "ai.provider=%s\nai.replay=/dev/shmem/advisor-replay.ndjson\n"
             "ai.command=/proc/boot/memgov-advisor-test --provider %s\nai.timeout_s=5\n"
             "ai.cooldown_s=0\nai.rounds=1\nminer=0\nplan=0\npromote=0\n", provider, mode);
    write_text("/dev/shmem/advisor.conf", config);
    start_runtime("/dev/shmem/advisor-policy.conf", "/dev/shmem/advisor.conf");
    check(wait_running(0, 1), "standalone starts with the configured advisor provider");
    mgu_sleep_ms(800);
    int fd = open(MEMGOV_PATH, O_RDONLY);
    memgov_request_msg_t request = {0};
    request.in.bytes = request.in.min_bytes = 32 * 1024 * 1024;
    request.in.timeout_ms = 100; request.in.hold_ms = 100;
    uint64_t ns = 2000000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    int error = fd < 0 ? -1 : devctl(fd, DCMD_MEMGOV_REQUEST, &request, sizeof request, NULL);
    if (fd >= 0) close(fd);
    check(error == EOK && request.out.result != 0, "real grant denial triggers advisor incident analysis");
    snprintf(marker, sizeof marker, "\"provider\":\"%s\"", provider);
    const char *ai_log = "/testdata/run test's/supervisor-kb/sup-ai.kb";
    uint64_t until = mgu_now_ms() + 22000;
    int kept_control = 1, answered = 0;
    do {
        memgov_status_t status = {0};
        if (!read_status(&status) || !status.lease_active) kept_control = 0;
        answered = contains(ai_log, marker) && contains(ai_log, expected);
        if (answered) break;
        mgu_sleep_ms(100);
    } while (mgu_now_ms() < until);
    check(answered, "configured advisor produces the expected result or fallback");
    check(kept_control, "local control and lease renewal continue while the advisor waits");
    if (!strcmp(provider, "replay")) {
        until = mgu_now_ms() + 5000;
        while (!contains("/testdata/run test's/kb/ruleset.mgr", "shadow ai") && mgu_now_ms() < until) mgu_sleep_ms(100);
        check(contains("/testdata/run test's/kb/ruleset.mgr", "shadow ai"), "validated AI proposal reaches QNX in shadow mode");
    }
    stop_runtime(SIGTERM, 0);
}

static int cap_command(int fd, memgov_command_t request) {
    memgov_command_msg_t m = {.in=request};
    uint64_t ns = 2000000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    int err = devctl(fd, DCMD_MEMGOV_COMMAND, &m, sizeof m, NULL);
    return err ? err : m.out.result;
}

static void solver_case(void) {
    struct rlimit original, limit;
    check(getrlimit(RLIMIT_DATA,&original) == 0,"capture limit before C solver test");
    write_text("/dev/shmem/solver-policy.conf", "rule=memgov-run-test:background\nleak.growth_mib=1024\n"
               "tier_min.normal=900\ntier_max.normal=900\ntier_min.background=750\ntier_max.background=750\n");
    write_text("/dev/shmem/solver.conf", "solver=1\nsolver.reserve_mib=160\nplan=0\nminer=0\nai.provider=none\n");
    start_runtime("/dev/shmem/solver-policy.conf","/dev/shmem/solver.conf");
    check(wait_running(0,1),"standalone C solver starts without Rust or an advisor");
    void *blocks[128] = {0}; int n = 0, capped = 0, kept_lease = 1;
    uint64_t until = mgu_now_ms()+22000;
    do {
        memgov_status_t status = {0};
        if (!read_status(&status) || !status.lease_active) kept_lease = 0;
        if (n < 128) {
            /* Leave room for a 500 ms telemetry tick within the solver's 1 MiB
             * headroom; faster growth can legitimately fail live preflight. */
            void *p = malloc(256*1024);
            if (p) { memset(p,0xa5,256*1024); blocks[n++] = p; }
        }
        capped = getrlimit(RLIMIT_DATA,&limit) == 0 && limit.rlim_cur != original.rlim_cur;
        if (capped) break;
        mgu_sleep_ms(180);
    } while (mgu_now_ms()<until);
    const char *log = "/testdata/run test's/memgov-supervisor.log";
    if (!capped && mgu_read_file(log,text,sizeof text)>=0) puts(text);
    check(capped && contains(log,"\"engine\":\"c-grid\"") && contains(log,"\"op\":\"set_cap\""),
          "C solver contains real growth through the agent and QNX RLIMIT_DATA");
    check(kept_lease,"solver computation keeps lease renewal running");
    for (int i = 0; i < n; ++i) free(blocks[i]);

    /* Preempt the supervisor to exercise the governor's final checks directly. */
    int fd = open(MEMGOV_PATH,O_RDONLY);
    memgov_lease2_msg_t lease = {.in={.ms=60000,.priority=9,.holder="solver-test",.mode="test"}};
    check(fd>=0 && devctl(fd,DCMD_MEMGOV_LEASE2,&lease,sizeof lease,NULL)==0 && !lease.out.result,
          "fenced test controller preempts the solver");
    check(getrlimit(RLIMIT_DATA,&limit)==0 && limit.rlim_cur==original.rlim_cur,"preemption removes solver caps");
    memgov_status_t status = {0}; check(read_status(&status),"read fresh command timestamp");
    memgov_command_t cmd = {.epoch=lease.out.epoch,.nonce=lease.out.nonce,.basis_t_ns=status.t_ns,
        .ttl_ms=2000,.op=MEMGOV_OP_SET_CAP,.cls=MEMGOV_CLASS_BACKGROUND,.bytes=128ull*1024*1024,
        .cap={.pid=getpid(),.name_crc=mg_crc32("memgov-run-test",strlen("memgov-run-test")),.start_ns=mg_read_start_ns(getpid()),.expected_cap=0}};
    memgov_command_t bad = cmd; bad.epoch++;
    check(cap_command(fd,bad)==ESTALE,"cap command rejects an old fencing token");
    bad=cmd; bad.basis_t_ns=0;
    check(cap_command(fd,bad)==ESTALE,"cap command rejects stale telemetry");
    bad=cmd; bad.cap.start_ns++;
    check(cap_command(fd,bad)==ESTALE,"cap command rejects reused process identity");
    bad=cmd; bad.cap.name_crc++;
    check(cap_command(fd,bad)==ESTALE,"cap command rejects a changed executable");
    bad=cmd; bad.cap.expected_cap=1;
    check(cap_command(fd,bad)==ESTALE,"cap command rejects a changed policy");
    bad=cmd; bad.bytes=1;
    check(cap_command(fd,bad)==EINVAL,"cap command rejects a limit below current usage");
    bad=cmd; bad.cap.pid=service_pid("memgov-supervisor"); bad.cap.start_ns=mg_read_start_ns(bad.cap.pid);
    check(cap_command(fd,bad)==EPERM,"cap command leaves protected or unmanaged services alone");
    check(cap_command(fd,cmd)==0 && getrlimit(RLIMIT_DATA,&limit)==0 && limit.rlim_cur==128ull*1024*1024,
          "fresh fenced command enforces the requested cap");
    memgov_lease2_msg_t release = {.in={.priority=9,.epoch=cmd.epoch,.nonce=cmd.nonce}};
    check(devctl(fd,DCMD_MEMGOV_LEASE2,&release,sizeof release,NULL)==0 && !release.out.result,
          "test controller releases its lease");
    close(fd);
    check(getrlimit(RLIMIT_DATA,&limit)==0 && limit.rlim_cur==original.rlim_cur,"lease release restores the exact original limit");
    stop_runtime(SIGTERM,0);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(emergency_stop);
    const char *policy = "/proc/boot/memgov-standalone.conf", *sup = "/proc/boot/memgov-supervisor.conf";
    char *help[] = {"/proc/boot/memgov-run", "--help", NULL};
    check(wait_code(launch(help, "/dev/shmem/help.log"), 3000) == 0, "help without starting services");
    char *bad[] = {"/proc/boot/memgov-run", "--unknown", NULL};
    check(wait_code(launch(bad, "/dev/shmem/bad.log"), 3000) == 2, "invalid CLI rejected");
    char *missing[] = {"/proc/boot/memgov-run", "-c", "/does-not-exist", NULL};
    check(wait_code(launch(missing, "/dev/shmem/missing.log"), 3000) == 1 && access(MEMGOV_PATH, F_OK) != 0,
          "missing configuration leaves no controller");

    start_runtime(policy, sup);
    check(wait_running(0, 1), "offline local startup, including quoted data path");
    write_text("/testdata/run test's/kb/keep.txt", "persistent knowledge marker\n");
    memgov_status_t first = {0}, after = {0};
    check(read_status(&first), "memgov is responding");
    uint64_t query_timeout = 200000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &query_timeout, NULL);
    check(access("/dev/name/local/memgov-run", F_OK) == 0, "launcher registration is visible while running");
    char *duplicate[] = {"/proc/boot/memgov-run", "-d", "/testdata/another-runtime", NULL};
    check(wait_code(launch(duplicate, "/dev/shmem/duplicate.log"), 4000) == 1, "duplicate launcher rejected across data directories");
    check(read_status(&after) && first.pid == after.pid && after.lease_active, "duplicate start leaves running controller intact");
    char *work[] = {"/proc/boot/memory_workload", "--mode", "cache", "--memgov", "--live-cache",
                   "--requests", "120", "--bytes", "262144", "--pool-blocks", "64", "--cache-bytes", "16777216", "--interval-ms", "10", NULL};
    check(wait_code(launch(work, "/dev/shmem/work.log"), 12000) == 0, "real managed workload completes");
    check(contains("/dev/shmem/work.log", "connected=1") && contains("/dev/shmem/work.log", "result_checksum=4010803200"),
          "workload follows memgov and preserves results");
    contains("/dev/shmem/work.log", "event=policy");
    char *capacity = strstr(text, "capacity_bytes=");
    check(capacity && strtoull(capacity + strlen("capacity_bytes="), NULL, 10) < 16777216,
          "local policy reduces the requested cache capacity");
    kill(first.pid, SIGKILL);
    check(wait_running(first.pid, 1), "guard restarts killed memgov and local supervisor reconnects");
    stop_runtime(SIGINT, 0);
    check(contains("/testdata/run test's/kb/keep.txt", "persistent knowledge"), "knowledge survives shutdown");

    /* Apply a real limit to this test process, then check exact restoration. */
    struct rlimit original, limited, restored;
    check(getrlimit(RLIMIT_DATA, &original) == 0, "capture original data limit");
    write_text("/dev/shmem/test-policy.conf", "rule=memgov-run-test:normal:budget=64\n");
    start_runtime("/dev/shmem/test-policy.conf", sup);
    check(wait_running(0, 1), "restart with existing knowledge directory");
    check(getrlimit(RLIMIT_DATA, &limited) == 0 && limited.rlim_cur == 64 * 1024 * 1024,
          "local policy enforces a real process memory limit");
    pid_t sup_pid = service_pid("memgov-supervisor");
    check(sup_pid > 0 && kill(sup_pid, SIGKILL) == 0, "inject supervisor crash");
    uint64_t until = mgu_now_ms() + 8000;
    do { mgu_sleep_ms(100); } while (!contains(run_log, "degraded;") && mgu_now_ms() < until);
    check(contains(run_log, "degraded;") && read_status(&after), "supervisor failure keeps memgov's basic policy running");
    stop_runtime(SIGTERM, 1);
    check(getrlimit(RLIMIT_DATA, &restored) == 0 && restored.rlim_cur == original.rlim_cur && restored.rlim_max == original.rlim_max,
          "shutdown restores the exact original memory limit");

    write_text("/dev/shmem/bad-supervisor.conf", "unknown-setting=1\n");
    start_runtime(policy, "/dev/shmem/bad-supervisor.conf");
    int code = wait_code(runtime, 15000);
    if (code >= 0) runtime = -1;
    check(code == 1 && access(MEMGOV_PATH, F_OK) != 0, "partial startup failure cleans up memgov");
    check(access("/testdata/run test's/agent.sock", F_OK) != 0, "partial startup failure cleans up agent socket");

    start_runtime("/dev/shmem/test-policy.conf", sup);
    check(wait_running(0, 1), "start after failed startup");
    pid_t guard_pid = service_pid("memgov-guard");
    check(guard_pid > 0 && kill(guard_pid, SIGKILL) == 0, "inject guard crash");
    code = wait_code(runtime, 15000);
    if (code >= 0) runtime = -1;
    check(code == 1 && access(MEMGOV_PATH, F_OK) != 0, "dead guard does not leave an orphan memgov");
    check(getrlimit(RLIMIT_DATA, &restored) == 0 && restored.rlim_cur == original.rlim_cur,
          "guard crash cleanup restores process limits");

    start_runtime(policy, sup);
    check(wait_running(0, 1), "start after guard crash");
    pid_t agent_pid = service_pid("memgov-agent");
    check(agent_pid > 0 && kill(agent_pid, SIGKILL) == 0, "inject agent crash");
    until = mgu_now_ms() + 8000;
    do { mgu_sleep_ms(100); } while (!contains(run_log, "degraded;") && mgu_now_ms() < until);
    check(contains(run_log, "degraded;") && read_status(&after), "agent failure keeps memgov's basic policy running");
    stop_runtime(SIGTERM, 1);

    char *foreign[] = {"/proc/boot/memgov", "-c", (char *)policy, "-s", "/dev/shmem/foreign.state", NULL};
    runtime = launch(foreign, "/dev/shmem/foreign.log");
    until = mgu_now_ms() + 5000;
    do { mgu_sleep_ms(100); } while (!read_status(&first) && mgu_now_ms() < until);
    check(read_status(&first) && first.pid == runtime, "start a separately owned memgov");
    check(wait_code(launch(duplicate, "/dev/shmem/foreign-refused.log"), 4000) == 1 && read_status(&after) && after.pid == first.pid,
          "launcher refuses to take over a separately owned memgov");
    kill(runtime, SIGTERM);
    code = wait_code(runtime, 8000);
    if (code >= 0) runtime = -1;
    check(code == 0, "separate owner can still stop its memgov");
    write_text("/testdata/run test's/agent.sock", "do not delete\n");
    start_runtime(policy, sup);
    code = wait_code(runtime, 4000);
    if (code >= 0) runtime = -1;
    check(code == 1 && contains("/testdata/run test's/agent.sock", "do not delete"), "existing socket path is preserved");
    unlink("/testdata/run test's/agent.sock");
    write_text("/dev/shmem/advisor-policy.conf", "rule=memgov-run-test:normal:budget=64\ngrant.reserve_pct=99\n");
    write_text("/dev/shmem/advisor-replay.ndjson", "{\"fingerprint\":\"*\",\"round\":1,\"answer\":{"
               "\"hypothesis\":\"Test fixture, not model output\",\"cause\":\"unexplained\",\"confidence\":70,"
               "\"probes\":[],\"rules\":[\"when level >= low then note cooldown 60\"]}}\n");
    advisor_case("replay", "good", "\"ok\":true");
    advisor_case("command", "bad", "answer failed validation");
    advisor_case("command", "silent", "timeout");
    unsetenv("OPENAI_API_KEY");
    advisor_case("openai", "good", "OPENAI_API_KEY is not set");
    check(getrlimit(RLIMIT_DATA, &restored) == 0 && restored.rlim_cur == original.rlim_cur && restored.rlim_max == original.rlim_max,
          "advisor runs restore the original process memory limit");
    detached_case();
    solver_case();
    printf("STANDALONE_PASS checks=%u\n", checks);
    return 0;
}
