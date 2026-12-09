/*
 * memgovctl - command-line client for memgov (/dev/memgov).
 *
 *   memgovctl status                      one status snapshot as JSON
 *   memgovctl top [interval_ms]           text view, refreshed (Ctrl+C to quit)
 *   memgovctl stream [backlog] [--commands]
 *                                         NDJSON telemetry on stdout. With --commands it also reads
 *                                         command lines on stdin (the host link) and exits at EOF.
 *   memgovctl set-proc <pid> [class=<c>] [cap=<bytes>|none] [dry] [source=<s>] [reason=<text...>]
 *   memgovctl set-tier <normal|background> <tier> [dry] [source=<s>] [reason=<text...>]
 *   memgovctl lease <ms> [holder=<h>] [mode=<m>]   hold the control lease (0 releases it)
 *   memgovctl fault <hang-memgov|kill-memgov|resume-memgov>
 *                                         fault injection for the fallback demo: SIGSTOP / SIGKILL /
 *                                         SIGCONT memgov (memgov-guard is expected to recover)
 *   memgovctl limits <pid>                a process's RLIMIT_DATA and RLIMIT_FREEMEM soft/hard limits
 *                                         and start time, as JSON (works without memgov; root)
 *
 * Stdin commands use the same syntax as set-proc / set-tier / lease / fault; each gets one
 * {"type":"reply"} line.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>

#include "memgov_api.h"
#include "memgov_proc.h"

static const char *const class_names[MEMGOV_CLASS_COUNT] = { "critical", "normal", "background", "unmanaged" };
static const char *const level_names[3] = { "ok", "low", "critical" };
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

static int open_memgov(void) {
    int fd = open(MEMGOV_PATH, O_RDWR);
    if (fd == -1) fprintf(stderr, "memgovctl: cannot open %s: %s (is memgov running?)\n", MEMGOV_PATH, strerror(errno));
    return fd;
}

static int class_from_name(const char *s) {
    for (int i = 0; i < MEMGOV_CLASS_COUNT; ++i) if (strcmp(s, class_names[i]) == 0) return i;
    return -2;
}

static void json_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c < 0x20) fprintf(f, "\\u%04x", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

/* memgov's platform report (DCMD_MEMGOV_PLATFORM), or NULL from a memgov that predates it. */
static const char *platform_json(int fd) {
    static memgov_platform_t p;
    memset(&p, 0, sizeof p);
    if (devctl(fd, DCMD_MEMGOV_PLATFORM, &p, sizeof p, NULL) != EOK || p.len == 0 || p.len >= sizeof p.json || p.json[0] != '{') return NULL;
    p.json[p.len] = 0;
    return p.json;
}

/* One "hello" JSON line: memgov's status, its pid, who holds the control lease and, from a memgov
 * that reports it, where the target runs ("platform", see mg_platform.h). */
static int print_status(int fd) {
    memgov_status_t s;
    int err = devctl(fd, DCMD_MEMGOV_STATUS, &s, sizeof s, NULL);
    if (err != EOK) { fprintf(stderr, "memgovctl: status: %s\n", strerror(err)); return 1; }
    s.lease_holder[sizeof s.lease_holder - 1] = 0;
    s.lease_mode[sizeof s.lease_mode - 1] = 0;
    printf("{\"type\":\"hello\",\"version\":%u,\"t_ns\":%llu,\"total\":%llu,\"free\":%llu,\"level\":\"%s\",\"seq\":%llu,"
           "\"tracked\":%u,\"subscribers\":%u,\"tiers\":{\"normal\":%u,\"background\":%u},\"dry_run\":%s,\"interval_ms\":%u,"
           "\"memgov_pid\":%d,\"lease\":{\"active\":%s,\"holder\":",
           s.version, (unsigned long long)s.t_ns, (unsigned long long)s.total_bytes, (unsigned long long)s.free_bytes,
           s.level < 3 ? level_names[s.level] : "?", (unsigned long long)s.seq, s.tracked, s.subscribers,
           s.tier[MEMGOV_CLASS_NORMAL], s.tier[MEMGOV_CLASS_BACKGROUND], s.dry_run ? "true" : "false", s.interval_ms,
           (int)s.pid, s.lease_active ? "true" : "false");
    json_str(stdout, s.lease_holder);
    printf(",\"mode\":");
    json_str(stdout, s.lease_mode);
    printf(",\"ms_left\":%u},\"fallbacks\":%u", s.lease_ms_left, s.fallbacks);
    const char *plat = platform_json(fd);
    if (plat) printf(",\"platform\":%s", plat);
    printf("}\n");
    fflush(stdout);
    return 0;
}

/* Parses "set-proc ..." or "set-tier ..." tokens and sends the request. Prints one reply line. */
static int run_command(int fd, char *line) {
    /* Preserve failed wire input before tokenization, for transport diagnosis. */
    char received[1024];
    snprintf(received, sizeof received, "%s", line);
    char *save = NULL, *tok, *reason = NULL;
    char *r = strstr(line, "reason=");
    if (r) { reason = r + 7; *r = 0; }
    char *nl = reason ? strpbrk(reason, "\r\n") : NULL;
    if (nl) *nl = 0;
    char *cmd = strtok_r(line, " \t\r\n", &save);
    if (!cmd) return 0;
    memgov_result_t res;
    memset(&res, 0, sizeof res);
    int err = EINVAL, pid = 0;
    uint64_t request_id = 0;
    if (strcmp(cmd, "live-plan") == 0) {
        memgov_live_plan_msg_t m;
        memset(&m, 0, sizeof m);
        unsigned long long nums[8];
        int bad = 0;
        for (int k = 0; k < 8; ++k) {
            char *end = NULL;
            tok = strtok_r(NULL, " \t\r\n", &save);
            if (!tok || *tok < '0' || *tok > '9') { bad = 1; break; }
            errno = 0;
            nums[k] = strtoull(tok, &end, 10);
            if (errno || *end) { bad = 1; break; }
        }
        if (!bad) {
            request_id = nums[0];
            m.in.sample_ns = nums[1]; m.in.governor_start_ns = nums[2]; m.in.free_floor = nums[3];
            for (int k = 4; k < 8; ++k) if (nums[k] > 1000) bad = 1;
            m.in.expected_normal = (uint32_t)nums[4]; m.in.expected_background = (uint32_t)nums[5];
            m.in.normal = (uint32_t)nums[6]; m.in.background = (uint32_t)nums[7];
        }
        while (!bad && (tok = strtok_r(NULL, " \t\r\n", &save))) {
            uint64_t values[5];
            char *part = tok;
            if (m.in.count == MEMGOV_LIVE_CAPS) { bad = 1; break; }
            for (int j = 0; j < 5; ++j) {
                char *end;
                if (*part < '0' || *part > '9') { bad = 1; break; }
                errno = 0; values[j] = strtoull(part, &end, 10);
                if (errno || (j < 4 ? *end != ':' : *end != 0)) { bad = 1; break; }
                part = end + (j < 4);
            }
            if (bad || !values[0] || values[0] > INT32_MAX || values[4] > 3) { bad = 1; break; }
            unsigned k = m.in.count++;
            m.in.caps[k].pid = (int32_t)values[0]; m.in.caps[k].cls = (int32_t)values[4]; m.in.caps[k].start_ns = values[1];
            m.in.caps[k].expected_cap = values[2]; m.in.caps[k].cap = values[3];
        }
        if (bad) snprintf(res.message, sizeof res.message, "invalid live-plan arguments");
        else {
            err = devctl(fd, DCMD_MEMGOV_LIVE_PLAN, &m, sizeof m, NULL);
            if (err == EOK) { res = m.out; err = res.result; }
            else snprintf(res.message, sizeof res.message, "devctl: %s", strerror(err));
        }
    } else if (strcmp(cmd, "set-proc") == 0) {
        memgov_set_proc_msg_t m;
        memset(&m, 0, sizeof m);
        m.in.cls = MEMGOV_UNCHANGED;
        m.in.cap_bytes = MEMGOV_UNCHANGED;
        tok = strtok_r(NULL, " \t\r\n", &save);
        pid = tok ? atoi(tok) : 0;
        m.in.pid = pid;
        int bad = pid <= 0;
        while (!bad && (tok = strtok_r(NULL, " \t\r\n", &save))) {
            if (strncmp(tok, "class=", 6) == 0) { m.in.cls = class_from_name(tok + 6); bad = m.in.cls < -1; }
            else if (strcmp(tok, "cap=none") == 0) m.in.cap_bytes = 0;
            else if (strncmp(tok, "cap=", 4) == 0) { char *end; m.in.cap_bytes = strtoll(tok + 4, &end, 10); bad = *end || m.in.cap_bytes < 0; }
            else if (strcmp(tok, "dry") == 0) m.in.dry_run = 1;
            else if (strncmp(tok, "source=", 7) == 0) snprintf(m.in.source, sizeof m.in.source, "%s", tok + 7);
            else bad = 1;
        }
        if (reason) snprintf(m.in.reason, sizeof m.in.reason, "%s", reason);
        if (bad) snprintf(res.message, sizeof res.message, "usage: set-proc <pid> [class=<c>] [cap=<bytes>|none] [dry] [source=<s>] [reason=<text>]");
        else {
            err = devctl(fd, DCMD_MEMGOV_SET_PROC, &m, sizeof m, NULL);
            if (err == EOK) { res = m.out; err = res.result; }
            else snprintf(res.message, sizeof res.message, "devctl: %s", strerror(err));
        }
    } else if (strcmp(cmd, "set-tier") == 0) {
        memgov_set_tier_msg_t m;
        memset(&m, 0, sizeof m);
        char *cls = strtok_r(NULL, " \t\r\n", &save), *tier = strtok_r(NULL, " \t\r\n", &save);
        int bad = !cls || !tier;
        if (!bad) { m.in.cls = class_from_name(cls); m.in.tier = (uint32_t)strtoul(tier, NULL, 10); bad = m.in.cls < 0; }
        while (!bad && (tok = strtok_r(NULL, " \t\r\n", &save))) {
            if (strcmp(tok, "dry") == 0) m.in.dry_run = 1;
            else if (strncmp(tok, "source=", 7) == 0) snprintf(m.in.source, sizeof m.in.source, "%s", tok + 7);
            else bad = 1;
        }
        if (reason) snprintf(m.in.reason, sizeof m.in.reason, "%s", reason);
        if (bad) snprintf(res.message, sizeof res.message, "usage: set-tier <normal|background> <tier> [dry] [source=<s>] [reason=<text>]");
        else {
            err = devctl(fd, DCMD_MEMGOV_SET_TIER, &m, sizeof m, NULL);
            if (err == EOK) { res = m.out; err = res.result; }
            else snprintf(res.message, sizeof res.message, "devctl: %s", strerror(err));
        }
    } else if (strcmp(cmd, "lease") == 0) {
        memgov_lease_msg_t m;
        memset(&m, 0, sizeof m);
        tok = strtok_r(NULL, " \t\r\n", &save);
        int bad = !tok;
        if (!bad) { char *end; m.in.ms = (uint32_t)strtoul(tok, &end, 10); bad = *end != 0; }
        snprintf(m.in.holder, sizeof m.in.holder, "memgovctl");
        while (!bad && (tok = strtok_r(NULL, " \t\r\n", &save))) {
            if (strncmp(tok, "holder=", 7) == 0) snprintf(m.in.holder, sizeof m.in.holder, "%s", tok + 7);
            else if (strncmp(tok, "mode=", 5) == 0) snprintf(m.in.mode, sizeof m.in.mode, "%s", tok + 5);
            else bad = 1;
        }
        if (bad) snprintf(res.message, sizeof res.message, "usage: lease <ms> [holder=<h>] [mode=<m>]");
        else {
            err = devctl(fd, DCMD_MEMGOV_LEASE, &m, sizeof m, NULL);
            if (err == EOK) { res = m.out; err = res.result; }
            else snprintf(res.message, sizeof res.message, "devctl: %s", strerror(err));
        }
    } else if (strcmp(cmd, "fault") == 0) {
        /* Demo fault injection: stop, kill or resume memgov itself. The pid comes from the status. */
        tok = strtok_r(NULL, " \t\r\n", &save);
        int sig = !tok ? 0 : strcmp(tok, "hang-memgov") == 0 ? SIGSTOP : strcmp(tok, "kill-memgov") == 0 ? SIGKILL :
                  strcmp(tok, "resume-memgov") == 0 ? SIGCONT : 0;
        memgov_status_t st;
        if (!sig) snprintf(res.message, sizeof res.message, "usage: fault <hang-memgov|kill-memgov|resume-memgov>");
        else if ((err = devctl(fd, DCMD_MEMGOV_STATUS, &st, sizeof st, NULL)) != EOK) snprintf(res.message, sizeof res.message, "status: %s", strerror(err));
        else {
            pid = st.pid;
            err = kill(st.pid, sig) == -1 ? errno : 0;
            res.applied = err == 0;
            snprintf(res.message, sizeof res.message, "%s sent to memgov (pid %d)", sig == SIGSTOP ? "SIGSTOP" : sig == SIGKILL ? "SIGKILL" : "SIGCONT", (int)st.pid);
        }
    } else {
        snprintf(res.message, sizeof res.message, "unknown command \"%s\"", cmd);
    }
    /* A lease renewal every second would flood the telemetry: only grants, releases and errors
     * are reported. */
    if (strcmp(cmd, "lease") == 0 && err == 0 && strncmp(res.message, "renewed", 7) == 0) return 0;
    pthread_mutex_lock(&out_lock);
    printf("{\"type\":\"reply\",\"cmd\":");
    json_str(stdout, cmd);
    if (strcmp(cmd, "live-plan") == 0) printf(",\"request_id\":%llu", (unsigned long long)request_id);
    printf(",\"pid\":%d,\"result\":%d,\"error\":", pid, err);
    json_str(stdout, err ? strerror(err) : "");
    printf(",\"applied\":%s,\"message\":", res.applied ? "true" : "false");
    json_str(stdout, res.message);
    if (err) {
        printf(",\"received\":");
        json_str(stdout, received);
    }
    printf("}\n");
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
    return err ? 1 : 0;
}

static void *command_thread(void *arg) {
    (void)arg;
    int fd = open_memgov();
    char line[1024];
    while (fd != -1 && fgets(line, sizeof line, stdin)) {
        if (!strchr(line, '\n')) { int ch; while ((ch = getchar()) != '\n' && ch != EOF) {} continue; }
        run_command(fd, line);
    }
    exit(0);   /* the host closed the link */
    return NULL;
}

static int stream(int backlog, int commands, int serial_raw) {
    /* Dedicated serial lab: no terminal echo may masquerade as telemetry. */
    if (serial_raw && commands && isatty(STDIN_FILENO)) {
        struct termios term;
        if (tcgetattr(STDIN_FILENO, &term) == 0) {
            term.c_lflag &= ~(ECHO | ECHONL | ICANON);
            term.c_iflag &= ~(ICRNL | INLCR);
            term.c_cc[VMIN] = 1;
            term.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &term);
        }
    }
    int fd = open_memgov();
    if (fd == -1 || print_status(fd)) return 1;
    memgov_stream_t s = { .backlog = (uint32_t)backlog };
    int err = devctl(fd, DCMD_MEMGOV_STREAM, &s, sizeof s, NULL);
    if (err != EOK) { fprintf(stderr, "memgovctl: stream: %s\n", strerror(err)); return 1; }
    pthread_t tid;
    if (commands && pthread_create(&tid, NULL, command_thread, NULL) != 0) { perror("memgovctl: thread"); return 1; }
    static char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            /* memgov stopped (the connection is gone) or closed the stream: say so in-band. */
            pthread_mutex_lock(&out_lock);
            printf("{\"type\":\"end\",\"reason\":");
            json_str(stdout, n == 0 ? "end of stream" : strerror(errno));
            printf("}\n");
            fflush(stdout);
            pthread_mutex_unlock(&out_lock);
            return n == 0 ? 0 : 1;
        }
        pthread_mutex_lock(&out_lock);
        size_t w = fwrite(buf, 1, (size_t)n, stdout);
        int flushed = fflush(stdout);
        pthread_mutex_unlock(&out_lock);
        if (w != (size_t)n || flushed) return 0;   /* the reader went away */
    }
}

static int top(unsigned interval_ms) {
    static char buf[65536];
    for (;;) {
        int fd = open(MEMGOV_PATH, O_RDONLY);
        if (fd == -1) { fprintf(stderr, "memgovctl: %s\n", strerror(errno)); return 1; }
        ssize_t n, len = 0;
        while ((n = read(fd, buf + len, sizeof buf - 1 - (size_t)len)) > 0) len += n;
        close(fd);
        buf[len] = 0;
        printf("\033[H\033[2J%s", buf);
        fflush(stdout);
        struct timespec ts = { interval_ms / 1000, (long)(interval_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
}

/* What a process's limits are now, read directly from the kernel. */
static int print_limits(int pid) {
    struct rlimit d, f;
    if (prlimit(pid, RLIMIT_DATA, NULL, &d) == -1 || prlimit(pid, RLIMIT_FREEMEM, NULL, &f) == -1) {
        fprintf(stderr, "memgovctl: prlimit %d: %s\n", pid, strerror(errno));
        return 1;
    }
    char name[MG_STATE_NAME] = "";
    mg_read_name(pid, name, sizeof name);
    char v[4][24];
    rlim_t x[4] = { d.rlim_cur, d.rlim_max, f.rlim_cur, f.rlim_max };
    for (int k = 0; k < 4; ++k) {
        if (x[k] == RLIM_INFINITY) snprintf(v[k], sizeof v[k], "\"unlimited\"");
        else snprintf(v[k], sizeof v[k], "%llu", (unsigned long long)x[k]);
    }
    printf("{\"pid\":%d,\"name\":\"%s\",\"start_ns\":%llu,\"data\":{\"soft\":%s,\"hard\":%s},\"freemem\":{\"soft\":%s,\"hard\":%s}}\n",
           pid, name, (unsigned long long)mg_read_start_ns(pid), v[0], v[1], v[2], v[3]);
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "usage: memgovctl status\n"
            "       memgovctl platform        where memgov runs (qemu, bare-metal or unknown) and the evidence\n"
            "       memgovctl top [interval_ms]\n"
            "       memgovctl stream [backlog] [--commands] [--serial-raw]\n"
            "       memgovctl set-proc <pid> [class=<c>] [cap=<bytes>|none] [dry] [source=<s>] [reason=<text>]\n"
            "       memgovctl set-tier <normal|background> <tier> [dry] [source=<s>] [reason=<text>]\n"
            "       memgovctl lease <ms> [holder=<h>] [mode=<m>]\n"
            "       memgovctl fault <hang-memgov|kill-memgov|resume-memgov>\n"
            "       memgovctl limits <pid>\n");
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    if (strcmp(argv[1], "status") == 0) {
        int fd = open_memgov();
        return fd == -1 ? 1 : print_status(fd);
    }
    if (strcmp(argv[1], "platform") == 0) {
        int fd = open_memgov();
        if (fd == -1) return 1;
        const char *plat = platform_json(fd);
        if (!plat) { fprintf(stderr, "memgovctl: this memgov does not report its platform\n"); return 1; }
        printf("%s\n", plat);
        return 0;
    }
    if (strcmp(argv[1], "limits") == 0 && argc > 2) return print_limits(atoi(argv[2]));
    if (strcmp(argv[1], "top") == 0) return top(argc > 2 ? (unsigned)atoi(argv[2]) : 500);
    if (strcmp(argv[1], "stream") == 0) {
        int backlog = 0, commands = 0, serial_raw = 0;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--commands") == 0) commands = 1;
            else if (strcmp(argv[i], "--serial-raw") == 0) serial_raw = 1;
            else backlog = atoi(argv[i]);
        }
        return stream(backlog, commands, serial_raw);
    }
    if (strcmp(argv[1], "set-proc") == 0 || strcmp(argv[1], "set-tier") == 0 || strcmp(argv[1], "lease") == 0 ||
        strcmp(argv[1], "fault") == 0) {
        char line[512];
        size_t len = 0;
        for (int i = 1; i < argc && len < sizeof line - 2; ++i)
            len += (size_t)snprintf(line + len, sizeof line - len, "%s%s", i > 1 ? " " : "", argv[i]);
        int fd = open_memgov();
        return fd == -1 ? 1 : run_command(fd, line);
    }
    usage();
    return 2;
}
