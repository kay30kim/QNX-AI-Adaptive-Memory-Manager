/* QNX launcher: guard/memgov -> agent -> local supervisor.
 * Detached by default; stop/restart use the existing QNX name registration.
 * Shutdown stops only our children, in reverse order, restoring owned limits.
 * memgov-guard owns memgov's restart policy; this program does not duplicate it. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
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
static int ready_fd = -1;

enum { RUN_MESSAGE = 0x4d47, RUN_STATUS = 1, RUN_STOP, RUN_RESTART };
typedef struct { uint16_t type, command; } run_request_t;
typedef struct { pid_t pid; int degraded; } run_reply_t;

static void notify_start(int result) {
    if (ready_fd < 0) return;
    unsigned char code = result != 0;
    ssize_t n;
    do { n = write(ready_fd, &code, 1); } while (n < 0 && errno == EINTR);
    close(ready_fd); ready_fd = -1;
}

/* Fork before creating QNX channels. The parent waits for actual service readiness;
 * the child owns the lock, closes terminal descriptors and starts a new session. */
static int detach_start(void) {
    int p[2];
    if (pipe(p) != 0) { perror("memgov-run: pipe"); return 1; }
    for (int i = 0; i < 2; ++i) {
        int fd = fcntl(p[i], F_DUPFD_CLOEXEC, 3);
        close(p[i]); p[i] = fd;
        if (fd < 0) { close(p[1 - i]); return 1; }
    }
    pid_t pid = fork();
    if (pid < 0) { perror("memgov-run: fork"); close(p[0]); close(p[1]); return 1; }
    if (!pid) {
        close(p[0]); ready_fd = p[1];
        if (setsid() < 0) { perror("memgov-run: setsid"); notify_start(1); _exit(1); }
        signal(SIGHUP, SIG_IGN);
        return -1;
    }
    close(p[1]);
    struct pollfd wait = {.fd=p[0], .events=POLLIN};
    unsigned char code = 1;
    int polled = poll(&wait, 1, 30000);
    bool received = polled > 0 && read(p[0], &code, 1) == 1;
    close(p[0]);
    if (received && code == 0) { printf("memgov-run: ready pid=%ld; use memgov-run stop to shut down\n", (long)pid); return 0; }
    if (!received) kill(pid, SIGTERM);
    uint64_t until = mgu_now_ms() + 15000;
    while (waitpid(pid, NULL, WNOHANG) == 0 && mgu_now_ms() < until) mgu_sleep_ms(50);
    fprintf(stderr, "memgov-run: startup failed or was interrupted; inspect memgov-run.log in the selected data directory\n");
    return 1;
}

static bool detach_stdio(const char *data) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/memgov-run.log", data) >= (int)sizeof path) return false;
    int log = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (log >= 0 && log < 3) { int copy = fcntl(log, F_DUPFD_CLOEXEC, 3); close(log); log = copy; }
    int input = open("/dev/null", O_RDONLY);
    bool ok = log >= 0 && input >= 0 && dup2(input, 0) >= 0 && dup2(log, 1) >= 0 && dup2(log, 2) >= 0;
    if (log > 2) close(log);
    if (input > 2) close(input);
    return ok;
}

static int control(int command) {
    uint64_t timeout = 2000000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
    int coid = name_open("memgov-run", 0);
    if (coid < 0) {
        if (errno == ENOENT) { puts("memgov-run: not running"); return command == RUN_STOP ? 0 : 1; }
        perror("memgov-run: control connection"); return 1;
    }
    run_request_t request = {.type=RUN_MESSAGE, .command=(uint16_t)command};
    run_reply_t reply = {0};
    timeout = command == RUN_STATUS ? 2000000000ull : 45000000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
    int error = MsgSend(coid, &request, sizeof request, &reply, sizeof reply);
    int saved_errno = errno;
    name_close(coid);
    if (error < 0) { errno = saved_errno; perror("memgov-run: command failed"); return 1; }
    if (command == RUN_STOP) puts("memgov-run: stopped");
    else printf("memgov-run: %s pid=%ld%s\n", command == RUN_RESTART ? "restarted" : "running", (long)reply.pid,
                reply.degraded ? " (degraded; inspect service logs)" : "");
    return reply.degraded ? 1 : 0;
}

/* Returns a held request only for stop/restart. Acknowledge it after cleanup or
 * after the replacement stack is ready. No PID file or PID-based remote kill. */
static int receive_control(name_attach_t *lock, bool degraded, int *command) {
    union { struct _pulse pulse; run_request_t request; } message = {0};
    struct _msg_info info;
    uint64_t timeout = 500000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &timeout, NULL);
    int rcvid = MsgReceive(lock->chid, &message, sizeof message, &info);
    if (rcvid < 0) return -1;
    if (!rcvid) {
        if (message.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(message.pulse.scoid);
        else if (message.pulse.code == _PULSE_CODE_UNBLOCK) MsgError(message.pulse.value.sival_int, ETIMEDOUT);
        return -1;
    }
    if (message.request.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); return -1; }
    struct _client_info client;
    if (ConnectClientInfo(info.scoid, &client, 0) != 0 || client.cred.euid != 0) { MsgError(rcvid, EPERM); return -1; }
    if (info.srcmsglen != sizeof(run_request_t) || message.request.type != RUN_MESSAGE ||
        message.request.command < RUN_STATUS || message.request.command > RUN_RESTART) { MsgError(rcvid, EINVAL); return -1; }
    if (message.request.command == RUN_STATUS) {
        run_reply_t reply = {.pid=getpid(), .degraded=degraded};
        MsgReply(rcvid, EOK, &reply, sizeof reply); return -1;
    }
    *command = message.request.command;
    return rcvid;
}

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
    puts("Usage: memgov-run [--foreground] [-c policy.conf] [-s supervisor.conf] [-d data-directory]\n"
         "       memgov-run stop|restart|status\n"
         "Run on QNX as root. Binaries and default configs are next to memgov-run.\n"
         "Relative option paths use the invoking directory; default data is ./runtime next to the binary.\n"
         "Starts detached and waits for readiness. Logs: <data-directory>/memgov-run.log.\n"
         "stop restores owned limits; restart keeps the running configuration paths and environment.\n"
         "--foreground keeps Ctrl+C/terminal-hangup shutdown for debugging. No boot registration.\n"
         "AI settings come from supervisor.conf; the default provider is none.");
}

int main(int argc, char **argv) {
    const char *policy_arg = NULL, *supervisor_arg = NULL, *data_arg = NULL;
    bool foreground = false;
    if (argc == 2 && (!strcmp(argv[1], "stop") || !strcmp(argv[1], "restart") || !strcmp(argv[1], "status"))) {
        if (geteuid() != 0) { fprintf(stderr, "memgov-run: run as root on QNX\n"); return 1; }
        return control(!strcmp(argv[1], "stop") ? RUN_STOP : !strcmp(argv[1], "restart") ? RUN_RESTART : RUN_STATUS);
    }
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        if (!strcmp(argv[i], "--foreground")) { foreground = true; continue; }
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
    if (!foreground) {
        int code = detach_start();
        if (code >= 0) return code;
    }
    /* A QNX name registration disappears with the process; no stale PID lock. */
    name_attach_t *lock = name_attach(NULL, "memgov-run", 0);
    if (!lock) { fprintf(stderr, "memgov-run: another launcher is running or the QNX name service is unavailable\n"); notify_start(1); return 1; }
    int result = 1, pending = -1, command = 0;
    bool cleanup_ok = true;
    rpc_timeout();
    if (access(MEMGOV_PATH, F_OK) == 0 || errno != ENOENT) {
        fprintf(stderr, "memgov-run: /dev/memgov is already present or unavailable; leaving it unchanged\n"); goto unlock;
    }
    if (!private_directory(data_arg ? data_arg : tmp) || !realpath(data_arg ? data_arg : tmp, data)) goto unlock;
    if (!foreground && !detach_stdio(data)) { perror("memgov-run: detach log"); goto unlock; }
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
start:
    result = 1;
    if (!start_service(&guard, guard_args, data) || !wait_ready(false) ||
        !start_service(&agent, agent_args, data) || !start_service(&supervisor, sup_args, data) || !wait_ready(true)) goto cleanup;
    printf("memgov-run: ready; local supervisor holds the lease; AI settings: %s\n", sup_config);
    notify_start(0);
    if (pending >= 0) {
        run_reply_t reply = {.pid=getpid()};
        MsgReply(pending, EOK, &reply, sizeof reply); pending = -1;
    }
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
        pending = receive_control(lock, degraded, &command);
        if (pending >= 0) break;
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
        result = 1; cleanup_ok = false;
    } else {
        mg_recovery recovery = mg_recover_journal(state);
        if (recovery.failed || recovery.unreadable || recovery.damaged) {
            fprintf(stderr, "memgov-run: journal recovery needs inspection: %s\n", state);
            result = 1; cleanup_ok = false;
        }
    }
    /* Only our agent could have created this previously absent socket. */
    unlink(socket_path);
    unlink(guard_status);
    puts("memgov-run: stopped");
    if (pending >= 0 && command == RUN_RESTART && cleanup_ok && !stop_requested) { command = 0; goto start; }
unlock:
    if (pending >= 0) {
        /* Unregister before acknowledging stop, so the next start cannot race this lock. */
        dispatch_t *dpp = lock->dpp;
        name_detach(lock, NAME_FLAG_DETACH_SAVEDPP);
        run_reply_t reply = {.pid=getpid()};
        if (command == RUN_STOP && cleanup_ok) MsgReply(pending, EOK, &reply, sizeof reply);
        else MsgError(pending, EIO);
        dispatch_destroy(dpp);
    } else name_detach(lock, 0);
    notify_start(result);
    return result;
}
