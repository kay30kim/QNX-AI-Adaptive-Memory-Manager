/*
 * memgov-guard - keeps memgov honest: the last step of the fallback ladder.
 *
 * It starts memgov as its child and checks it every period:
 *   - exited:  memgov died (crash, SIGKILL) without restoring the limits it set;
 *   - hung:    a DCMD_MEMGOV_STATUS request is not answered within the hang timeout (TimerTimeout()
 *              bounds the send; a watchdog on the probe thread catches a server stuck mid-reply);
 *   - stalled: memgov answers but its telemetry sequence stops advancing (its timer no longer runs).
 * Then it kills memgov if needed, clears every limit listed in memgov's state file (so no process
 * stays frozen by a dead policy: plain QNX behaviour), and restarts memgov with a note saying what
 * happened. After too many restarts in a short window it stays in plain mode without memgov.
 *
 * A clean exit of memgov (status 0, e.g. `slay memgov`) ends the guard too. SIGTERM to the guard is
 * passed on to memgov, which then restores its limits itself.
 *
 * Usage: memgov-guard [-t hang_ms] [-p period_ms] [-r max_restarts] [-w window_s] [-s state_file]
 *                     [-o status_file] -- <memgov> [memgov args...]
 * Status: one JSON line in the status file (default /dev/shmem/memgov-guard.status), rewritten on
 * every change; the same lines go to stdout.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include "memgov_api.h"

extern char **environ;

static unsigned hang_ms = 1500, period_ms = 500, max_restarts = 3, window_s = 60;
static const char *state_path = "/dev/shmem/memgov.state";
static const char *status_path = "/dev/shmem/memgov-guard.status";
static volatile sig_atomic_t stop_requested;
static pid_t child = -1;
static unsigned restarts;
static char last_reason[160] = "";
static int last_cleared;
static double last_recovery_ms;

/* probe thread state */
static _Atomic uint64_t probe_started_ns, probe_done_ns, probe_seq, probe_seq_changed_ns;
static _Atomic int probe_result;          /* 0 ok, else errno of the last probe */
static _Atomic int probe_enabled;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(unsigned ms) {
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void write_status(const char *state) {
    char line[512];
    int n = snprintf(line, sizeof line,
                     "{\"type\":\"guard\",\"t_ns\":%llu,\"guard_pid\":%d,\"memgov_pid\":%d,\"state\":\"%s\",\"restarts\":%u,"
                     "\"last_reason\":\"%s\",\"last_cleared\":%d,\"last_recovery_ms\":%.1f}\n",
                     (unsigned long long)now_ns(), (int)getpid(), (int)child, state, restarts, last_reason, last_cleared, last_recovery_ms);
    fputs(line, stdout);
    fflush(stdout);
    if (!status_path || n <= 0) return;
    int fd = open(status_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);   /* one write: no rename() in /dev/shmem */
    if (fd == -1) return;
    if (write(fd, line, (size_t)n) != n) fprintf(stderr, "memgov-guard: short write to %s\n", status_path);
    close(fd);
}

/* Clears every limit in memgov's state file on processes that still run the listed program. */
static int clear_stale_limits(void) {
    FILE *f = fopen(state_path, "r");
    if (!f) return 0;
    char line[256];
    int cleared = 0;
    while (fgets(line, sizeof line, f)) {
        int pid;
        char kind[16], name[64];
        unsigned long long value;
        if (sscanf(line, "%d %15s %llu %63s", &pid, kind, &value, name) != 4) continue;
        int res = strcmp(kind, "data") == 0 ? RLIMIT_DATA : strcmp(kind, "freemem") == 0 ? RLIMIT_FREEMEM : -1;
        struct rlimit old, nw;
        if (res < 0 || prlimit(pid, res, NULL, &old) == -1) continue;   /* process gone */
        nw = old;
        nw.rlim_cur = RLIM_INFINITY;
        if (old.rlim_max != RLIM_INFINITY) nw.rlim_cur = old.rlim_max;
        if (prlimit(pid, res, &nw, NULL) == 0) cleared++;
    }
    fclose(f);
    unlink(state_path);
    return cleared;
}

/* Asks memgov for its status about every period. TimerTimeout() bounds the send phase, so a stopped
 * memgov is seen at once; the main loop's watchdog catches a reply that never comes. */
static void *probe_thread(void *arg) {
    (void)arg;
    int fd = -1;
    while (!stop_requested) {
        if (!atomic_load(&probe_enabled)) { if (fd != -1) { close(fd); fd = -1; } sleep_ms(50); continue; }
        if (fd == -1 && (fd = open(MEMGOV_PATH, O_RDONLY)) == -1) { atomic_store(&probe_result, errno); sleep_ms(period_ms); continue; }
        memgov_status_t s;
        uint64_t timeout = (uint64_t)hang_ms * 1000000ull;
        atomic_store(&probe_started_ns, now_ns());
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
        int err = devctl(fd, DCMD_MEMGOV_STATUS, &s, sizeof s, NULL);
        uint64_t t = now_ns();
        atomic_store(&probe_done_ns, t);
        atomic_store(&probe_result, err);
        if (err == EOK) {
            if (s.seq != atomic_load(&probe_seq)) { atomic_store(&probe_seq, s.seq); atomic_store(&probe_seq_changed_ns, t); }
        } else if (err != ETIMEDOUT) {
            close(fd);
            fd = -1;          /* memgov went away: reopen once it is back */
        }
        sleep_ms(period_ms);
    }
    return NULL;
}

static pid_t spawn_memgov(char **argv, const char *note) {
    int argc = 0;
    while (argv[argc]) argc++;
    char **args = calloc((size_t)argc + 3, sizeof *args);
    if (!args) return -1;
    for (int i = 0; i < argc; ++i) args[i] = argv[i];
    if (note) { args[argc] = "-R"; args[argc + 1] = (char *)note; }
    pid_t pid = -1;
    int err = posix_spawn(&pid, argv[0], NULL, NULL, args, environ);
    free(args);
    if (err) { fprintf(stderr, "memgov-guard: cannot start %s: %s\n", argv[0], strerror(err)); return -1; }
    return pid;
}

/* Waits for /dev/memgov to answer after a (re)start. */
static int wait_ready(unsigned ms) {
    uint64_t until = now_ns() + (uint64_t)ms * 1000000ull;
    while (now_ns() < until) {
        int status;
        if (waitpid(child, &status, WNOHANG) == child) { child = -1; return 0; }
        int fd = open(MEMGOV_PATH, O_RDONLY);
        if (fd != -1) {
            memgov_status_t s;
            int err = devctl(fd, DCMD_MEMGOV_STATUS, &s, sizeof s, NULL);
            close(fd);
            if (err == EOK && s.pid == child) return 1;
        }
        sleep_ms(50);
    }
    return 0;
}

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static void usage(void) {
    fprintf(stderr, "usage: memgov-guard [-t hang_ms] [-p period_ms] [-r max_restarts] [-w window_s] [-s state_file] [-o status_file] -- <memgov> [args...]\n");
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "t:p:r:w:s:o:h")) != -1) {
        switch (opt) {
        case 't': hang_ms = (unsigned)atoi(optarg); break;
        case 'p': period_ms = (unsigned)atoi(optarg); break;
        case 'r': max_restarts = (unsigned)atoi(optarg); break;
        case 'w': window_s = (unsigned)atoi(optarg); break;
        case 's': state_path = optarg; break;
        case 'o': status_path = optarg[0] ? optarg : NULL; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (optind >= argc || hang_ms < 100 || period_ms < 50) { usage(); return 2; }
    char **mg_argv = &argv[optind];
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    int stale = clear_stale_limits();          /* a memgov from before the guard may have died too */
    if (stale) { last_cleared = stale; snprintf(last_reason, sizeof last_reason, "stale limits from an earlier memgov"); }
    child = spawn_memgov(mg_argv, NULL);
    if (child == -1 || !wait_ready(5000)) { fprintf(stderr, "memgov-guard: memgov did not start\n"); return 1; }
    pthread_t tid;
    if (pthread_create(&tid, NULL, probe_thread, NULL) != 0) { perror("memgov-guard: thread"); return 1; }
    atomic_store(&probe_seq_changed_ns, now_ns());
    atomic_store(&probe_enabled, 1);
    write_status("watching");

    uint64_t window_start = now_ns();
    unsigned window_restarts = 0;
    while (!stop_requested) {
        sleep_ms(period_ms / 2 ? period_ms / 2 : 1);
        if (child == -1) continue;                         /* plain mode: no memgov any more */
        char reason[160] = "";
        int status, hung = 0;
        uint64_t t = now_ns();
        if (waitpid(child, &status, WNOHANG) == child) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                printf("memgov-guard: memgov stopped cleanly; guard exits\n");
                child = -1;
                write_status("stopped");
                break;
            }
            if (WIFSIGNALED(status)) snprintf(reason, sizeof reason, "memgov killed by signal %d", WTERMSIG(status));
            else snprintf(reason, sizeof reason, "memgov exited with status %d", WEXITSTATUS(status));
            child = -1;
        } else {
            uint64_t started = atomic_load(&probe_started_ns), done = atomic_load(&probe_done_ns);
            uint64_t changed = atomic_load(&probe_seq_changed_ns);
            int res = atomic_load(&probe_result);
            t = now_ns();                                  /* after the loads: never older than them */
            if (started > done && t - started > (uint64_t)hang_ms * 1000000ull) {
                snprintf(reason, sizeof reason, "memgov hung: no reply for %llu ms", (unsigned long long)((t - started) / 1000000ull));
                hung = 1;
            } else if (res == ETIMEDOUT) {
                snprintf(reason, sizeof reason, "memgov hung: status request not received within %u ms", hang_ms);
                hung = 1;
            } else if (res == EOK && t > changed && t - changed > 4ull * (hang_ms + 500) * 1000000ull) {
                snprintf(reason, sizeof reason, "memgov stalled: telemetry stopped for %llu ms", (unsigned long long)((t - changed) / 1000000ull));
                hung = 1;
            }
        }
        if (!reason[0]) continue;

        /* Recover: memgov out of the way, every limit it left behind cleared. */
        atomic_store(&probe_enabled, 0);
        uint64_t detect = now_ns();
        if (hung && child != -1) { kill(child, SIGKILL); waitpid(child, &status, 0); child = -1; }
        last_cleared = clear_stale_limits();
        last_recovery_ms = (double)(now_ns() - detect) / 1e6;
        snprintf(last_reason, sizeof last_reason, "%s", reason);
        write_status("plain");
        if (now_ns() - window_start > (uint64_t)window_s * 1000000000ull) { window_start = now_ns(); window_restarts = 0; }
        if (window_restarts >= max_restarts) {
            printf("memgov-guard: %u restarts within %u s; staying in plain mode (no memgov, no limits)\n", window_restarts, window_s);
            write_status("gave_up");
            continue;
        }
        char note[256];
        snprintf(note, sizeof note, "restarted by memgov-guard: %s; cleared %d stale limits in %.1f ms", reason, last_cleared, last_recovery_ms);
        sleep_ms(200);
        child = spawn_memgov(mg_argv, note);
        if (child == -1 || !wait_ready(5000)) { child = -1; write_status("gave_up"); continue; }
        restarts++;
        window_restarts++;
        atomic_store(&probe_result, 0);
        atomic_store(&probe_started_ns, 0);
        atomic_store(&probe_done_ns, 0);
        atomic_store(&probe_seq_changed_ns, now_ns());
        atomic_store(&probe_enabled, 1);
        write_status("watching");
    }
    if (child != -1) {
        kill(child, SIGTERM);            /* memgov restores its own limits */
        for (int i = 0; i < 60; ++i) {
            int status;
            if (waitpid(child, &status, WNOHANG) == child) { child = -1; break; }
            sleep_ms(50);
        }
        if (child != -1) { kill(child, SIGKILL); waitpid(child, NULL, 0); clear_stale_limits(); child = -1; }
        write_status("stopped");
    }
    if (status_path) unlink(status_path);
    return 0;
}
