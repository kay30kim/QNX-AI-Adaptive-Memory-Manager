/* QNX foreground launcher: guard/memgov -> agent -> local supervisor.
 * Ctrl+C stops only our children, in reverse order, restoring owned limits.
 * memgov-guard owns memgov's restart policy; this program does not duplicate it. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../common/mg_util.h"
#include "../memgov/memgov_api.h"
#include "../memgov/memgov_proc.h"

extern char **environ;
static volatile sig_atomic_t stop_requested;
static void on_signal(int sig) { (void)sig; stop_requested = 1; }

typedef struct { const char *name; pid_t pid; } service_t;
static service_t guard = {"memgov-guard", -1}, agent = {"memgov-agent", -1}, supervisor = {"memgov-supervisor", -1};

static bool path_join(char *out, size_t size, const char *dir, const char *name) {
    int n = snprintf(out, size, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= size) { fprintf(stderr, "memgov-run: path too long\n"); return false; }
    return true;
}

static bool executable_dir(char *out) {
    char proc[64];
    snprintf(proc, sizeof proc, "/proc/%ld/exefile", (long)getpid());
    long n = mgu_read_file(proc, out, PATH_MAX);
    if (n <= 0) return false;
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
    char *slash = strrchr(out, '/');
    if (!slash) return false;
    *slash = 0;
    return out[0] != 0;
}

static bool private_directory(const char *path) {
    if (mkdir(path, 0700) != 0 && errno != EEXIST) { perror(path); return false; }
    struct stat s;
    if (lstat(path, &s) != 0 || !S_ISDIR(s.st_mode) || s.st_uid != geteuid() || (s.st_mode & 0022)) {
        fprintf(stderr, "memgov-run: need an owned directory without group/other write access: %s\n", path);
        return false;
    }
    return true;
}

/* The supervisor currently launches its link through /bin/sh. Quote the socket
 * path as one literal argument, including spaces and single quotes. */
static bool shell_quote(char *out, size_t size, const char *text) {
    size_t n = 0;
    if (size < 3) return false;
    out[n++] = '\'';
    for (; *text; ++text) {
        const char *part = *text == '\'' ? "'\\''" : text;
        size_t len = *text == '\'' ? 4 : 1;
        if (n + len + 2 > size) return false;
        memcpy(out + n, part, len);
        n += len;
    }
    out[n++] = '\'';
    out[n] = 0;
    return true;
}

/* Inspect without reaping: the PID stays reserved until cleanup has signalled
 * this child's process group. A recycled PID must never select another process. */
static bool exited(const service_t *service) {
    if (service->pid < 0) return true;
    siginfo_t info = {0};
    int r = waitid(P_PID, (id_t)service->pid, &info, WEXITED | WNOHANG | WNOWAIT);
    return (r == 0 && info.si_pid != 0) || (r < 0 && errno == ECHILD);
}

static bool start_service(service_t *service, char **args, const char *data) {
    char log[PATH_MAX], filename[64];
    snprintf(filename, sizeof filename, "%s.log", service->name);
    if (!path_join(log, sizeof log, data, filename)) return false;
    int fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0) { perror(log); return false; }
    if (fd < 3) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        close(fd);
        fd = copy;
        if (fd < 0) { perror(log); return false; }
    }
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    int error = posix_spawn_file_actions_init(&files);
    if (error) { close(fd); errno = error; perror("spawn files"); return false; }
    error = posix_spawnattr_init(&attr);
    if (!error) {
        if (!(error = posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0)) &&
            !(error = posix_spawn_file_actions_adddup2(&files, fd, 1)) &&
            !(error = posix_spawn_file_actions_adddup2(&files, fd, 2)) &&
            !(error = posix_spawn_file_actions_addclose(&files, fd)) &&
            !(error = posix_spawnattr_setpgroup(&attr, 0)) &&
            !(error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP)))
            error = posix_spawn(&service->pid, args[0], &files, &attr, args, environ);
        posix_spawnattr_destroy(&attr);
    }
    posix_spawn_file_actions_destroy(&files);
    close(fd);
    if (error) { service->pid = -1; fprintf(stderr, "memgov-run: cannot start %s: %s\n", service->name, strerror(error)); return false; }
    printf("memgov-run: started %s pid=%ld\n", service->name, (long)service->pid);
    return true;
}

static void stop_service(service_t *service, unsigned grace_ms) {
    if (service->pid < 0) return;
    if (!exited(service)) {
        kill(service->pid, SIGTERM);
        kill(service->pid, SIGCONT); /* Also shut down a deliberately stopped child. */
        uint64_t until = mgu_now_ms() + grace_ms;
        while (!exited(service) && mgu_now_ms() < until) mgu_sleep_ms(50);
    }
    /* A failed guard may leave its memgov child. Give the whole owned group a
     * chance to restore limits, then remove stragglers before journal recovery. */
    if (kill(-service->pid, SIGTERM) == 0) {
        kill(-service->pid, SIGCONT);
        mgu_sleep_ms(250);
        kill(-service->pid, SIGKILL);
    }
    while (waitpid(service->pid, NULL, 0) < 0 && errno == EINTR) {}
    service->pid = -1;
}

static void rpc_timeout(void) {
    uint64_t ns = 200000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
}

static bool status_read(memgov_status_t *status) {
    rpc_timeout();
    int fd = open(MEMGOV_PATH, O_RDONLY);
    if (fd < 0) return false;
    rpc_timeout();
    int error = devctl(fd, DCMD_MEMGOV_STATUS, status, sizeof *status, NULL);
    close(fd);
    return error == EOK && status->version == MEMGOV_API_VERSION && !status->dry_run;
}

static bool owned_memgov(const memgov_status_t *status) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/ctl", status->pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    procfs_info info = {0};
    int error = devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL);
    close(fd);
    return error == EOK && info.parent == guard.pid;
}

static bool wait_ready(bool need_supervisor) {
    uint64_t until = mgu_now_ms() + 10000;
    while (!stop_requested && mgu_now_ms() < until) {
        if (exited(&guard) || (need_supervisor && (exited(&agent) || exited(&supervisor)))) break;
        memgov_status_t status = {0};
        if (status_read(&status) && owned_memgov(&status) &&
            (!need_supervisor || (status.lease_active && !strcmp(status.lease_holder, "local")))) return true;
        mgu_sleep_ms(100);
    }
    if (!stop_requested) fprintf(stderr, "memgov-run: %s did not become ready; inspect the service logs\n",
                                 need_supervisor ? "local supervisor" : "memgov");
    return false;
}

static void usage(void) {
    puts("Usage: memgov-run [-c policy.conf] [-s supervisor.conf] [-d data-directory]\n"
         "Run on QNX as root. Binaries and default configs are next to memgov-run.\n"
         "Relative option paths use the invoking directory; default data is ./runtime next to the binary.\n"
         "Runs in the foreground; Ctrl+C stops services and restores memory limits.\n"
         "AI settings come from supervisor.conf; the default provider is none.");
}

int main(int argc, char **argv) {
    const char *policy_arg = NULL, *supervisor_arg = NULL, *data_arg = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        const char *flag = argv[i];
        if (i + 1 == argc || (strcmp(flag, "-c") && strcmp(flag, "-s") && strcmp(flag, "-d"))) { usage(); return 2; }
        if (!strcmp(flag, "-c")) policy_arg = argv[++i];
        else if (!strcmp(flag, "-s")) supervisor_arg = argv[++i];
        else data_arg = argv[++i];
    }
    if (geteuid() != 0) { fprintf(stderr, "memgov-run: run as root on QNX\n"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL); /* Keep child PIDs reserved even if the caller ignored SIGCHLD. */
    umask(077);

    char bin[PATH_MAX], policy[PATH_MAX], sup_config[PATH_MAX], data[PATH_MAX], tmp[PATH_MAX];
    if (!executable_dir(bin)) { fprintf(stderr, "memgov-run: cannot locate its executable directory\n"); return 1; }
    if (!path_join(tmp, sizeof tmp, bin, "memgov-standalone.conf") || !realpath(policy_arg ? policy_arg : tmp, policy) || access(policy, R_OK)) {
        fprintf(stderr, "memgov-run: cannot read policy configuration\n"); return 1;
    }
    if (!path_join(tmp, sizeof tmp, bin, "memgov-supervisor.conf") || !realpath(supervisor_arg ? supervisor_arg : tmp, sup_config) || access(sup_config, R_OK)) {
        fprintf(stderr, "memgov-run: cannot read supervisor configuration\n"); return 1;
    }
    if (!path_join(tmp, sizeof tmp, bin, "runtime")) return 1;
    /* A QNX name registration disappears with the process; no stale PID lock. */
    name_attach_t *lock = name_attach(NULL, "memgov-run", 0);
    if (!lock) { fprintf(stderr, "memgov-run: another launcher is running or the QNX name service is unavailable\n"); return 1; }
    int result = 1;
    rpc_timeout();
    if (access(MEMGOV_PATH, F_OK) == 0 || errno != ENOENT) {
        fprintf(stderr, "memgov-run: /dev/memgov is already present or unavailable; leaving it unchanged\n"); goto unlock;
    }
    if (!private_directory(data_arg ? data_arg : tmp) || !realpath(data_arg ? data_arg : tmp, data)) goto unlock;
    char kb[256], sup_kb[256], socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char state[PATH_MAX], guard_status[PATH_MAX], rules[PATH_MAX];
    if (!path_join(kb, sizeof kb, data, "kb") || !path_join(sup_kb, sizeof sup_kb, data, "supervisor-kb") ||
        !path_join(socket_path, sizeof socket_path, data, "agent.sock") || !path_join(state, sizeof state, data, "memgov.state") ||
        !path_join(guard_status, sizeof guard_status, data, "guard.status") || !path_join(rules, sizeof rules, kb, "ruleset.mgr") ||
        !private_directory(kb) || !private_directory(sup_kb)) goto unlock;
    struct stat socket_stat;
    if (lstat(socket_path, &socket_stat) == 0 || errno != ENOENT) {
        fprintf(stderr, "memgov-run: agent socket already exists: %s; leaving it unchanged\n", socket_path); goto unlock;
    }
    if (chdir(bin) != 0) { perror(bin); goto unlock; }
    const char *programs[] = {"./memgov-guard", "./memgov", "./memgov-agent", "./memgov-supervisor"};
    for (size_t i = 0; i < sizeof programs / sizeof *programs; ++i)
        if (access(programs[i], X_OK) != 0) { perror(programs[i]); goto unlock; }
    /* Check the pipe service before starting any policy controller. */
    int pipes[2];
    if (pipe(pipes) != 0) { perror("memgov-run: QNX pipe service is required"); goto unlock; }
    close(pipes[0]); close(pipes[1]);
    char quoted[440], link[512], kb_arg[280];
    if (!shell_quote(quoted, sizeof quoted, socket_path)) goto unlock;
    snprintf(link, sizeof link, "link=./memgov-agent --link -s %s", quoted);
    snprintf(kb_arg, sizeof kb_arg, "kb_dir=%s", sup_kb);
    char *guard_args[] = {"./memgov-guard", "-s", state, "-o", guard_status, "--", "./memgov", "-c", policy, "-s", state, "-r", rules, NULL};
    char *agent_args[] = {"./memgov-agent", "-k", kb, "-s", socket_path, NULL};
    char *sup_args[] = {"./memgov-supervisor", "-c", sup_config, "-v", link, kb_arg, "name=local", "role=primary",
                       "log=", "stop_file=", "run_s=0", NULL};
    printf("memgov-run: data=%s\n", data);
    if (!start_service(&guard, guard_args, data) || !wait_ready(false) ||
        !start_service(&agent, agent_args, data) || !start_service(&supervisor, sup_args, data) || !wait_ready(true)) goto cleanup;
    printf("memgov-run: ready; local supervisor holds the lease; AI settings: %s; Ctrl+C to stop\n", sup_config);
    result = 0;
    bool degraded = false;
    uint64_t unavailable_since = 0;
    while (!stop_requested) {
        if (exited(&guard)) { fprintf(stderr, "memgov-run: guard exited; shutting down\n"); result = 1; break; }
        if (!degraded && (exited(&agent) || exited(&supervisor))) {
            fprintf(stderr, "memgov-run: degraded; agent/supervisor exited; memgov's local policy remains active\n");
            stop_service(&supervisor, 3000);
            degraded = true;
            result = 1;
        }
        memgov_status_t status = {0};
        if (status_read(&status) && owned_memgov(&status)) unavailable_since = 0;
        else {
            if (!unavailable_since) unavailable_since = mgu_now_ms();
            if (mgu_now_ms() - unavailable_since > 10000) {
                fprintf(stderr, "memgov-run: memgov recovery timed out; shutting down\n"); result = 1; break;
            }
        }
        mgu_sleep_ms(500);
    }
cleanup:
    puts("memgov-run: stopping services");
    stop_service(&supervisor, 3000);
    stop_service(&agent, 3000);
    pid_t guard_group = guard.pid;
    stop_service(&guard, 5000);
    uint64_t until = mgu_now_ms() + 2000;
    while (guard_group > 0 && kill(-guard_group, 0) == 0 && mgu_now_ms() < until) mgu_sleep_ms(20);
    /* The guard's child is not our direct child. Confirm its process group has
     * exited before recovering limits; never race a still-running memgov. */
    if (guard_group > 0 && (kill(-guard_group, 0) == 0 || errno != ESRCH)) {
        fprintf(stderr, "memgov-run: memgov group still present; keeping journal: %s\n", state);
        result = 1;
    } else {
        mg_recovery recovery = mg_recover_journal(state);
        if (recovery.failed || recovery.unreadable || recovery.damaged) {
            fprintf(stderr, "memgov-run: journal recovery needs inspection: %s\n", state);
            result = 1;
        }
    }
    /* Only our agent could have created this previously absent socket. */
    unlink(socket_path);
    unlink(guard_status);
    puts("memgov-run: stopped");
unlock:
    name_detach(lock, 0);
    return result;
}
