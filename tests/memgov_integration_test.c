/* The 48 integration checks formerly in test-memgov.ps1. Run as root on a test
 * QNX target, from the directory containing the programs and test configs.
 * Uses a real qnxuser, kernel limits and two real reclaim clients; no SSH needed.
 */
#include <dirent.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <sys/dispatch.h>
#include <sys/wait.h>
#include "../src/common/mg_json.h"
#include "../src/common/mg_util.h"
#include "../src/memgov/memgov_proc.h"

typedef struct { char text[8192]; mj_tok tokens[512]; mj_doc doc; } Json;
typedef struct { int valid; uint64_t data, freemem, start; } Limits;
static char bin[PATH_MAX], work[PATH_MAX], userdir[PATH_MAX], state[PATH_MAX];
static char output[1024 * 1024];
static pid_t children[32], governor, guard;
static uid_t user_uid;
static gid_t user_gid;
static unsigned passed, failed;
static volatile sig_atomic_t interrupted;
static name_attach_t *test_lock;

static void die(const char *what) { fprintf(stderr, "ERROR: %s (%s)\n", what, strerror(errno)); exit(2); }
static void on_signal(int sig) { interrupted = sig; }
static void nap(unsigned ms) {
    uint64_t end = mgu_now_ms() + ms;
    do {
        if (interrupted) { fprintf(stderr, "Interrupted by signal %d\n", interrupted); exit(2); }
        mgu_sleep_ms(25);
    } while (mgu_now_ms() < end);
}
static pid_t find_pid(const char *name) {
    DIR *dir = opendir("/proc");
    if (!dir) die("open /proc");
    struct dirent *entry;
    pid_t pid = 0;
    while ((entry = readdir(dir))) {
        int p = atoi(entry->d_name);
        char found[128];
        if (p > 0 && !mg_read_name(p, found, sizeof found) && !strcmp(found, name)) { pid = p; break; }
    }
    closedir(dir);
    return pid;
}
static int wait_child(pid_t pid, unsigned ms) {
    uint64_t end = mgu_now_ms() + ms;
    do {
        int status;
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            for (unsigned i = 0; i < 32; ++i) if (children[i] == pid) children[i] = 0;
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        if (got < 0 && errno != EINTR) return -1;
        if (interrupted) return -1;
        mgu_sleep_ms(25);
    } while (mgu_now_ms() < end);
    return -1;
}
static void stop(pid_t pid, int sig) {
    if (pid <= 0) return;
    unsigned i = 0; while (i < 32 && children[i] != pid) ++i;
    if (i == 32) return;
    kill(pid, sig);
    if (wait_child(pid, 6000) < 0) {
        kill(-pid, SIGKILL);
        if (wait_child(pid, 2000) < 0) fprintf(stderr, "Could not reap test child %d\n", pid);
    }
}
static void cleanup(void) {
    interrupted = 0;
    stop(guard, SIGTERM); guard = 0;
    stop(governor, SIGTERM); governor = 0;
    if (state[0]) {
        mg_recovery r = mg_recover_journal(state);
        if (r.failed) { fprintf(stderr, "Failed to restore %d test limits\n", r.failed); ++failed; }
    }
    for (unsigned i = 0; i < 32; ++i) if (children[i]) stop(children[i], SIGTERM);
    /* Only remove the named fixtures we created, never a user's demo directory. */
    static const char *names[] = { "media-indexer", "ota-update", "ota-adaptive", "map-tiles", "media-thumbs", "ota-fixture.bin" };
    if (userdir[0]) {
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
            char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", userdir, names[i]); unlink(path);
        }
        rmdir(userdir); userdir[0] = 0;
    }
    if (test_lock) { name_detach(test_lock, 0); test_lock = NULL; }
}
/* One bounded command runner. Background children are tracked by PID, never slay'ed by name.
 * Opening logs before dropping privileges lets qnxuser write without exposing the root directory. */
static pid_t launch(int as_user, const char *log, const char *fmt, ...) {
    char command[8192], path[PATH_MAX];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(command, sizeof command, fmt, ap); va_end(ap);
    if (n < 0 || n >= (int)sizeof command) die("command too long");
    unsigned slot = 0;
    while (slot < 32 && children[slot]) ++slot;
    if (slot == 32) die("too many test children");
    snprintf(path, sizeof path, "%s/%s", work, log);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) die(path);
    pid_t pid = fork();
    if (pid < 0) die("fork");
    if (!pid) {
        signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGHUP, SIG_DFL);
        if (setpgid(0, 0) || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) _exit(126);
        close(fd);
        close(0); if (open("/dev/null", O_RDONLY) != 0) _exit(126);
        if (as_user && (setgroups(0, NULL) || setgid(user_gid) || setuid(user_uid))) _exit(126);
        if (chdir(as_user ? userdir : bin)) _exit(126);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(fd);
    children[slot] = pid;
    return pid;
}
static const char *read_log(const char *name) {
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", work, name);
    long n = mgu_read_file(path, output, sizeof output);
    if (n < 0) die(path);
    /* The crash journal has two fixed-size slots, with zero padding between them. */
    for (long i = 0; i < n; ++i) if (!output[i]) output[i] = '\n';
    return output;
}
static int run(int as_user, const char *fmt, ...) {
    char command[8192]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(command, sizeof command, fmt, ap); va_end(ap);
    if (n < 0 || n >= (int)sizeof command) die("command too long");
    pid_t pid = launch(as_user, "command.log", "%s", command);
    int code = wait_child(pid, 20000);
    if (code < 0) { stop(pid, SIGKILL); die("test command timed out or was interrupted"); }
    read_log("command.log");
    return code;
}
static void check(int ok, const char *name) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) ++passed; else { ++failed; puts(output); }
}
static int field(const Json *j, const char *path) {
    char key[64]; snprintf(key, sizeof key, "%s", path);
    char *dot = strchr(key, '.'); if (dot) *dot++ = 0;
    int tok = mj_get(&j->doc, 0, key);
    return dot ? mj_get(&j->doc, tok, dot) : tok;
}
static long long number(const Json *j, const char *key) { return mj_int(&j->doc, field(j, key), -1); }
static int equal(const Json *j, const char *key, const char *value) { return mj_eq(&j->doc, field(j, key), value); }
static int boolean(const Json *j, const char *key) { return mj_bool(&j->doc, field(j, key), -1); }
/* Select a complete NDJSON record. Missing/malformed fields cannot satisfy a check. */
static int record(Json *j, const char *text, const char *key, const char *value, const char *name, int last) {
    j->doc = (mj_doc){0};
    int found = 0;
    while (*text) {
        const char *end = strchr(text, '\n'); if (!end) end = text + strlen(text);
        size_t n = (size_t)(end - text);
        if (n < sizeof j->text && text[0] == '{') {
            mj_doc d; mj_tok tokens[512];
            if (mj_parse(&d, text, n, tokens, 512) > 0 &&
                (!key || mj_eq(&d, mj_get(&d, 0, key), value)) &&
                (!name || mj_eq(&d, mj_get(&d, 0, "name"), name)) &&
                (!value || strcmp(value, "reclaim_ack") || mj_bool(&d, mj_get(&d, 0, "stale"), 0) == 0)) {
                memcpy(j->text, text, n); j->text[n] = 0;
                mj_parse(&j->doc, j->text, n, j->tokens, 512);
                ++found; if (!last) return 1;
            }
        }
        text = *end ? end + 1 : end;
    }
    return found;
}
static void status(Json *j) { run(0, "./memgovctl status"); record(j, output, "type", "hello", NULL, 1); }
static void reply(Json *j) { record(j, output, "type", "reply", NULL, 1); }
static Limits limits(pid_t pid) {
    Json j; run(0, "./memgovctl limits %d", pid);
    Limits l = {0}; l.valid = record(&j, output, NULL, NULL, NULL, 1);
    l.data = mj_u64(&j.doc, field(&j, "data.soft"), UINT64_MAX);
    l.freemem = mj_u64(&j.doc, field(&j, "freemem.soft"), UINT64_MAX);
    l.start = mj_u64(&j.doc, field(&j, "start_ns"), 0);
    return l;
}
static long long counter(const char *log, const char *key) {
    const char *text = read_log(log), *at = NULL, *next;
    while ((next = strstr(text, key))) { at = next + strlen(key); text = at; }
    return at ? strtoll(at, NULL, 10) : -1;
}
static void start_governor(const char *conf, int guarded) {
    if (guarded) guard = launch(0, "guard.log", "exec ./memgov-guard -s '%s' -o '%s/guard.status' -- ./memgov -c '%s' -s '%s'", state, work, conf, state);
    else governor = launch(0, "memgov.log", "exec ./memgov -c '%s' -s '%s'", conf, state);
    nap(guarded ? 2000 : 1000);
}
static void stop_governor(int sig) { stop(governor, sig); governor = 0; }
static void stop_guard(void) { stop(guard, SIGTERM); guard = 0; }
static void stream(void) {
    pid_t pid = launch(0, "stream.ndjson", "exec ./memgovctl stream 400");
    nap(1000); stop(pid, SIGTERM); read_log("stream.ndjson");
}
static void stale_event(Json *j) {
    start_governor("memgov-cockpit.conf", 0); stream();
    record(j, output, "kind", "stale_limits_cleared", NULL, 0);
}
static void copy_program(const char *source, const char *name) {
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", userdir, name);
    FILE *in = fopen(source, "rb"), *out = fopen(path, "wb");
    if (!in || !out) die("copy test workload");
    char block[16384]; size_t n;
    while ((n = fread(block, 1, sizeof block, in))) if (fwrite(block, 1, n, out) != n) die(path);
    if (ferror(in) || fclose(out)) die(path);
    fclose(in);
    if (chown(path, user_uid, user_gid) || chmod(path, 0700)) die(path);
}
static void setup(void) {
    if (geteuid() != 0) { errno = EPERM; die("run as root on a QNX test target"); }
    if (access("/dev/memgov", F_OK) == 0 || access("/dev/name/local/memgov-run", F_OK) == 0 ||
        find_pid("memgov") || find_pid("memgov-guard")) {
        errno = EBUSY; die("stop the existing memgov runtime or integration test first");
    }
    test_lock = name_attach(NULL, "memgov-integration-test", 0);
    if (!test_lock) die("another integration test is running");
    atexit(cleanup);
    struct passwd *pw = getpwnam("qnxuser");
    if (!pw || !pw->pw_uid) die("a non-root qnxuser account is required");
    user_uid = pw->pw_uid; user_gid = pw->pw_gid;
    if (!getcwd(bin, sizeof bin) || strchr(bin, '\'') || strchr(pw->pw_dir, '\'')) die("unsupported test path");
    snprintf(work, sizeof work, "%s/integration-%d", bin, getpid());
    if (mkdir(work, 0700)) die(work);
    snprintf(userdir, sizeof userdir, "%s/memgov-test-%d", pw->pw_dir, getpid());
    if (mkdir(userdir, 0700)) { userdir[0] = 0; die("create workload directory"); }
    if (chown(userdir, user_uid, user_gid)) die(userdir);
    snprintf(state, sizeof state, "%s/memgov.state", work);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal); signal(SIGHUP, on_signal);
    copy_program("mem-hog", "media-indexer"); copy_program("mem-hog", "ota-update");
    copy_program("ota-verify", "ota-adaptive");
    copy_program("tile-service", "map-tiles"); copy_program("tile-service", "media-thumbs");
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/ota-fixture.bin", userdir);
    FILE *f = fopen(path, "wb"); if (!f) die(path);
    unsigned char block[65536]; for (unsigned i = 0; i < sizeof block; ++i) block[i] = (unsigned char)i;
    for (unsigned i = 0; i < 128; ++i) if (fwrite(block, 1, sizeof block, f) != sizeof block) die(path);
    if (fwrite(block, 1, 37, f) != 37 || fclose(f) || chown(path, user_uid, user_gid) || chmod(path, 0600)) die(path);
    printf("Test logs: %s\n", work);
}

static void basic_checks(void) {
    Json a, b, r;
    puts("\n== engine unit tests on the target");
    int code = run(0, "./memgov_policy_test");
    check(code == 0 && strstr(output, "MEMGOV_POLICY_TEST_PASS"), "policy engine tests pass on QNX");
    puts("\n== start"); start_governor("memgov-cockpit.conf", 0);
    check(access("/dev/memgov", F_OK) == 0, "/dev/memgov is registered");
    status(&a); check(number(&a, "total") > 0, "status is valid JSON with exact totals");
    run(0, "cat /dev/memgov"); char level[32];
    check(sscanf(output, "memgov %31s", level) == 1 && !strncmp(level, "level=", 6), "cat /dev/memgov shows a status table");
    code = run(1, "'%s/memgovctl' status", bin);
    check(code != 0 && (strstr(output, "denied") || strstr(output, "not found") || strstr(output, "No such")),
          "qnxuser cannot run root-only memgovctl from root home (expected: permission denied)");
    puts("\n== leak containment (media-indexer leaks 20 MiB/s as qnxuser)");
    pid_t leak = launch(1, "leak.log", "exec ./media-indexer --rate-mib 20 --seconds 45");
    nap(10000); stream();
    record(&r, output, "action", "cap", "media-indexer", 0);
    check(boolean(&r, "applied") == 1, "leak detected and frozen (cap decision applied)");
    long long held = counter("leak.log", "held_bytes="); nap(3000);
    check(held > 0 && counter("leak.log", "held_bytes=") == held, "frozen leaker stops growing");
    check(counter("leak.log", "fails=") > 0, "frozen leaker sees failed allocations");
    long long allocated = counter("leak.log", "allocated_bytes=");
    puts("\n== guards");
    run(0, "./memgovctl set-proc %d class=background reason=test", find_pid("sshd")); reply(&r);
    check(r.doc.n && number(&r, "result") != 0 && strstr(r.text, "protected"), "protected process (sshd) is refused");
    run(0, "./memgovctl set-proc %d class=critical reason=test", leak); reply(&r);
    check(r.doc.n && number(&r, "result") != 0 && strstr(r.text, "configuration only"), "promotion to critical is refused");
    run(0, "./memgovctl set-tier background 100 dry reason=test"); reply(&r);
    check(number(&r, "result") == 0 && boolean(&r, "applied") == 0 && strstr(r.text, "dry-run"), "dry-run request is accepted but not applied");
    run(0, "./memgovctl set-tier background 100 reason=test; ./memgovctl set-tier normal 925 reason=test; ./memgovctl set-tier normal 950 reason=test");
    record(&a, output, "type", "reply", NULL, 0);
    int replies = record(&r, output, "type", "reply", NULL, 1);
    check(number(&a, "result") == 0 && strstr(a.text, "clamped"), "out-of-bounds tier is clamped to the class minimum");
    check(replies == 3 && number(&r, "result") != 0 && strstr(r.text, "rate limit"), "third change within one second hits the rate limit");
    run(1, "cat /dev/memgov"); check(strstr(output, "memgov") != NULL, "any user can read the status");
    puts("\n== host link loss is harmless");
    status(&a); nap(2000); status(&b);
    check(number(&a, "seq") >= 0 && number(&b, "seq") > number(&a, "seq"), "memgov keeps sampling without any host connected");
    puts("\n== stop restores limits"); stop_governor(SIGTERM);
    check(strstr(read_log("memgov.log"), "limits restored") != NULL, "memgov exits cleanly and restores limits");
    check(access("/dev/memgov", F_OK) != 0 && errno == ENOENT, "/dev/memgov is gone");
    nap(2000);
    check(allocated >= 0 && counter("leak.log", "allocated_bytes=") > allocated, "released leaker can allocate again");
    stop(leak, SIGTERM); nap(1000);
}

static void recovery_checks(void) {
    Json a, b, r;
    puts("\n== control lease (fallback when the host controller stops)");
    start_governor("memgov-cockpit.conf", 0);
    run(0, "./memgovctl lease 1500 holder=test mode=solver; ./memgovctl set-tier background 650 source=solver reason=test; ./memgovctl status");
    record(&a, output, "type", "hello", NULL, 1);
    check(strstr(output, "granted test/solver") && number(&a, "tiers.background") == 650 && boolean(&a, "lease.active") == 1,
          "lease is granted and the controller can change a tier");
    nap(3000); status(&a);
    check(number(&a, "tiers.background") == 750 && boolean(&a, "lease.active") == 0 && number(&a, "fallbacks") >= 1,
          "expired lease: memgov puts the tier back and counts a fallback");
    pid_t leak = launch(1, "leak2.log", "exec ./media-indexer --rate-mib 4 --seconds 40"); nap(2000);
    run(0, "./memgovctl lease 5000 holder=test mode=solver; ./memgovctl set-proc %d cap=20000000 source=solver reason=test", leak);
    nap(1000); run(0, "./memgovctl lease 0 holder=test mode=solver"); nap(1000); stream();
    record(&r, output, "action", "uncap", "media-indexer", 1);
    check(equal(&r, "source", "fallback"), "released lease: memgov removes the remote cap at once");
    puts("\n== crash recovery (memgov killed with limits in force)"); nap(1000);
    run(0, "cat '%s'", state);
    check(strstr(output, "MGSTATE 3") && strstr(output, "freemem 750 ") && strstr(output, "media-indexer"), "memgov keeps a journal with the limits in force");
    stop_governor(SIGKILL);
    check(access(state, F_OK) == 0, "a SIGKILLed memgov leaves the state file behind");
    stale_event(&r);
    check(number(&r, "cleared") >= 1, "the next memgov clears the stale limits before it starts");
    stop_governor(SIGTERM);
    puts("\n== memgov-guard (memgov hangs or dies)");
    start_governor("memgov-cockpit.conf", 1); status(&a);
    run(0, "./memgovctl fault hang-memgov"); nap(4000); status(&b);
    check(number(&a, "memgov_pid") > 0 && number(&b, "memgov_pid") > 0 && number(&b, "memgov_pid") != number(&a, "memgov_pid") &&
          strstr(read_log("guard.log"), "memgov hung"), "guard detects a hung memgov (SIGSTOP) and restarts it");
    run(0, "./memgovctl fault kill-memgov"); nap(2000);
    int killed = strstr(read_log("guard.log"), "killed by signal 9") != NULL;
    record(&r, read_log("guard.status"), NULL, NULL, NULL, 1);
    check(killed && equal(&r, "state", "watching"), "guard restarts a killed memgov (SIGKILL)");
    stop_guard();
    check(strstr(read_log("guard.log"), "limits restored") && !find_pid("memgov") && !find_pid("memgov-guard"), "stopping the guard stops memgov cleanly");
    stop(leak, SIGTERM); nap(1000);
}

static void budget_checks(void) {
    Json r;
    puts("\n== budgets and DCMD_MEMGOV_POLICY"); start_governor("memgov-battery.conf", 0);
    int code = run(1, "./ota-adaptive adaptive ota-fixture.bin"); record(&r, output, NULL, NULL, NULL, 1);
    check(code == 0 && equal(&r, "memgov", "enforcing") && number(&r, "limit_bytes") == 2097152, "a budget-aware process learns its 2 MiB budget from memgov");
    check(code == 0 && number(&r, "buffer_bytes") > 0 && number(&r, "buffer_bytes") <= 1048576 && number(&r, "bytes") == 8388645 && number(&r, "crc32") == 3953109707LL,
          "it sizes its buffer to fit and still verifies the whole image");
    stop_governor(SIGTERM);
    code = run(1, "./ota-adaptive adaptive ota-fixture.bin"); record(&r, output, NULL, NULL, NULL, 1);
    check(code == 0 && equal(&r, "memgov", "absent") && number(&r, "buffer_bytes") == 8388645 && number(&r, "crc32") == 3953109707LL,
          "without memgov the same program buffers the whole image (no budget, same CRC)");
}

static void ownership_checks(void) {
    Json r;
    puts("\n== limit ownership: original limits, process identity, torn journal");
    pid_t p = launch(1, "own1.log", "ulimit -S -d 409600; exec ./media-indexer --rate-mib 1 --seconds 150");
    pid_t q = launch(1, "own2.log", "ulimit -S -d 32768; exec ./ota-update --start-s 999 --seconds 150"); nap(1000);
    Limits a = limits(p), b = limits(q), now;
    check(a.valid && b.valid && a.data == 419430400 && b.data == 33554432 && a.start > 0,
          "test processes start with their own soft data limits (400 MiB, 32 MiB) and a readable start time");
    start_governor("memgov-test-limits.conf", 0);
    now = limits(p); check(now.valid && now.data == 67108864, "the 64 MiB budget caps the process that had 400 MiB");
    now = limits(q); check(now.valid && now.data == 33554432, "a stricter limit the process already had (32 MiB) is kept, not loosened to the budget");
    stop_governor(SIGTERM);
    now = limits(p); check(now.valid && now.data == 419430400 && now.freemem == a.freemem, "a clean stop puts back the original 400 MiB (not unlimited) and the original tier");
    now = limits(q); check(now.valid && now.data == 33554432, "and leaves the stricter 32 MiB limit as it was");
    start_governor("memgov-test-limits.conf", 0); stop_governor(SIGKILL);
    now = limits(p); check(now.valid && now.data == 67108864, "a killed memgov leaves its 64 MiB cap behind");
    stale_event(&r); stop_governor(SIGTERM); now = limits(p);
    check(number(&r, "cleared") >= 2 && now.valid && now.data == 419430400, "the next memgov restores the original 400 MiB from the journal");
    start_governor("memgov-test-limits.conf", 1);
    run(0, "./memgovctl fault kill-memgov"); nap(2000); stop_guard();
    const char *at = strstr(read_log("guard.log"), "journal: "); int count = 0, restored = 0;
    if (at) sscanf(at, "journal: %d limits, %d restored", &count, &restored);
    check(restored >= 2 && restored == count, "memgov-guard restores the journaled originals of a killed memgov");
    now = limits(p); check(now.valid && now.data == 419430400, "stopping the guard leaves the original 400 MiB");
    run(0, "./memgov_policy_test --write-journal '%s' %d 12345 data 419430400 104857600 media-indexer", state, p);
    stale_event(&r); stop_governor(SIGTERM); now = limits(p);
    check(number(&r, "process_gone") == 1 && number(&r, "cleared") == 0 && now.valid && now.data == 419430400,
          "a journal entry with another start time is not touched (PID reuse)");
    run(0, "./memgov_policy_test --write-journal '%s' %d %llu data 419430400 104857600 media-indexer", state, p, (unsigned long long)a.start);
    stale_event(&r); stop_governor(SIGTERM); now = limits(p);
    check(number(&r, "cleared") == 1 && now.valid && now.data == 104857600, "the same entry with the right start time is restored (to the journaled 100 MiB original)");
    run(0, "./memgov_policy_test --write-journal '%s' %d %llu data 104857600 419430400 media-indexer --tear", state, p, (unsigned long long)a.start);
    stale_event(&r); stop_governor(SIGTERM); now = limits(p);
    check(boolean(&r, "unreadable") == 1 && number(&r, "cleared") == 0 && now.valid && now.data == 104857600,
          "a torn journal is reported unreadable and nothing is touched");
    stop(p, SIGTERM); stop(q, SIGTERM); unlink(state); nap(1000);
}

static void reclaim_checks(void) {
    puts("\n== admission and verified reclaim (DCMD_MEMGOV_REQUEST, MEMGOV_EVENT_RECLAIM)");
    FILE *stats = fopen("/proc/vm/stats", "r"); if (!stats) die("read VM stats");
    char line[512]; uint64_t total = 0, free_pages = 0;
    while (fgets(line, sizeof line, stats)) {
        if (!strncmp(line, "page_count=", 11)) total = strtoull(line + 11, NULL, 0);
        if (!strncmp(line, "pages_free=", 11)) free_pages = strtoull(line + 11, NULL, 0);
    }
    fclose(stats);
    long page = sysconf(_SC_PAGESIZE);
    if (!total || !free_pages || page <= 0) die("invalid VM stats");
    int pct = (int)(((int64_t)(free_pages * page) - 288LL * 1024 * 1024) * 100 / (int64_t)(total * page));
    if (pct < 1 || pct > 95) { errno = ENOMEM; die("not enough free RAM for the original 192 MiB reclaim scenario"); }
    printf("   grant.reserve_pct=%d (%llu MiB RAM, %llu MiB free)\n", pct,
           (unsigned long long)(total * page / 1048576), (unsigned long long)(free_pages * page / 1048576));
    char conf[PATH_MAX]; snprintf(conf, sizeof conf, "%s/grants.conf", work);
    FILE *in = fopen("memgov-test-grants.conf", "r"), *out = fopen(conf, "w");
    if (!in || !out) die("open grant config");
    while (fgets(line, sizeof line, in)) {
        if (!strncmp(line, "grant.reserve_pct=", 18)) fprintf(out, "grant.reserve_pct=%d\n", pct);
        else fputs(line, out);
    }
    if (ferror(in) || ferror(out) || fclose(out)) die("write grant config");
    fclose(in);
    start_governor(conf, 0);
    pid_t watcher = launch(0, "grants.ndjson", "exec ./memgovctl stream 0");
    const char *options = "--period-s 30 --lead-s 2 --busy-s 2 --tiles 192 --rate 10 --miss-us 200 --policy adaptive --phase-s 0";
    pid_t media = launch(1, "media.log", "exec ./media-thumbs %s --cycles 2 --seed 22", options); nap(6000);
    pid_t map = launch(1, "map.log", "exec ./map-tiles %s --cycles 1 --seed 11", options); nap(7000);
    stop(watcher, SIGTERM); read_log("grants.ndjson");
    Json ask, ack, grant, end, result;
    record(&ask, output, "kind", "reclaim_request", "media-thumbs", 0);
    record(&ack, output, "kind", "reclaim_ack", "media-thumbs", 0);
    record(&grant, output, "kind", "grant", "map-tiles", 0);
    record(&end, output, "kind", "grant_end", "map-tiles", 0);
    check(number(&ask, "asked") > 0, "a request beyond the headroom makes memgov ask the idle service for memory");
    long long acked = number(&ack, "acked"), observed = number(&ack, "observed");
    check(number(&ack, "credited") > 0 && number(&ack, "credited") == (acked < observed ? acked : observed),
          "the release is verified: credited = min(acknowledged, private-memory drop) > 0");
    check(number(&grant, "credited") > 0 && number(&grant, "granted") >= 16777216 && number(&grant, "headroom") >= number(&grant, "granted"),
          "the request is granted after the verified release, above the reserve");
    check(number(&grant, "limit") > 16777216, "the grant raises the 16 MiB budget for the busy phase");
    check(equal(&end, "reason", "given back"), "the service gives the grant back after its busy phase and is back under its budget");
    record(&result, read_log("map.log"), NULL, NULL, NULL, 1);
    check(number(&result, "requests") >= 0 && number(&result, "requests") == number(&result, "expected_requests") && number(&result, "peak_cache_bytes") == 201326592,
          "the requester did all its work with the full working set");
    stop(map, SIGTERM); stop(media, SIGTERM); stop_governor(SIGTERM);
}

int main(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "Usage: %s\nRun as root from the deployed test directory on an idle QNX test target.\n", argv[0]);
        return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    setup();
    basic_checks(); recovery_checks(); budget_checks(); ownership_checks(); reclaim_checks();
    cleanup();
    printf("\n%u passed, %u failed\n", passed, failed);
    return failed || passed != 48 ? 1 : 0;
}
