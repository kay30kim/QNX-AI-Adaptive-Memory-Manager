/* One executable for local QNX telemetry, session files and the HTTP data API.
 * The underlying session core is shared with PC Studio. */
#include "../session/session_http.c"
#include "../session/session_main.h"
#include <signal.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <fcntl.h>
extern char **environ;
#endif

static volatile sig_atomic_t stopping;
static void stop_signal(int sig) {
    (void)sig;
    stopping = 1;
}
static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
#endif
}
static void usage(void) {
    puts("Usage: memgov-session status                         (QNX only)\n"
         "       memgov-session record <base> [--name <name>] [--duration <seconds>] [--stdin]\n"
         "       memgov-session replay <session-or-stream> [--speed <factor>]\n"
         "       memgov-session report <session-or-stream>... [--json]\n"
         "       memgov-session serve [--listen IPv4:port] [--sessions directory]\n"
         "                            [--runtime directory] [--replay session-or-stream] [--web "
         "directory]\n"
         "Record reads local QNX telemetry unless --stdin is set. Ctrl+C finishes the files.\n"
         "Replay writes NDJSON to stdout; speed 0 reads without waiting. No commands are applied.");
}
static int record_stdin(mgs_recorder *r, char *error) {
    char *line = malloc(MGS_LINE_MAX + 1);
    if (!line)
        return fail(error, "out of memory");
    int code = 0;
    while (!stopping && (code = next_line(stdin, line, error)) > 0) {
        const char *p = line;
        while (isspace((unsigned char)*p))
            ++p;
        if (*p && mgs_record_write(r, line, error)) {
            code = -1;
            break;
        }
    }
    free(line);
    return stopping ? 0 : code;
}
#ifdef __QNXNTO__
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static int ctl_path(char path[PATH_CAP]) {
    char proc[64];
    snprintf(proc, sizeof proc, "/proc/%ld/exefile", (long)getpid());
    FILE *f = fopen(proc, "r");
    if (!f)
        return 0;
    size_t n = fread(path, 1, PATH_CAP - 1, f);
    fclose(f);
    path[n] = 0;
    char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + 11 >= PATH_CAP)
        return 0;
    strcpy(slash + 1, "memgovctl");
    return access(path, X_OK) == 0;
}
static void stop_collector(pid_t pid) {
    if (pid <= 0)
        return;
    kill(pid, SIGTERM);
    uint64_t until = now_ms() + 2000;
    while (waitpid(pid, NULL, WNOHANG) == 0) {
        if (now_ms() >= until) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            break;
        }
        sleep_ms(20);
    }
}
static int collect(void *context, int (*ingest)(void *, const char *, char *),
                   int (*idle)(void *, char *), unsigned duration, char *error) {
    char ctl[PATH_CAP];
    if (!ctl_path(ctl))
        return fail(error, "memgovctl must be next to memgov-session");
    char *line = malloc(MGS_LINE_MAX + 1);
    document *doc = malloc(sizeof *doc);
    if (!line || !doc) {
        free(line);
        free(doc);
        return fail(error, "out of memory");
    }
    uint64_t deadline = duration ? now_ms() + (uint64_t)duration * 1000 : UINT64_MAX, last_pid = 0,
             last_seq = 0;
    int result = 0, connected = 0;
    while (!stopping && now_ms() < deadline) {
        int p[2];
        if (pipe(p)) {
            result = fail(error, "cannot create collector pipe");
            break;
        }
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&files, p[1], 1);
        posix_spawn_file_actions_addclose(&files, p[0]);
        posix_spawn_file_actions_addclose(&files, p[1]);
        char *args[] = {ctl, "stream", connected ? "256" : "0", NULL};
        pid_t pid = -1;
        int err = posix_spawn(&pid, ctl, &files, NULL, args, environ);
        posix_spawn_file_actions_destroy(&files);
        close(p[1]);
        if (err) {
            close(p[0]);
            result = fail(error, "cannot start memgovctl");
            break;
        }
        size_t len = 0;
        int ended = 0;
        while (!stopping && now_ms() < deadline && !ended) {
            if (idle && idle(context, error)) {
                result = -1;
                break;
            }
            struct pollfd ready = {.fd = p[0], .events = POLLIN};
            int polled = poll(&ready, 1, 200);
            if (polled < 0 && errno != EINTR) {
                result = fail(error, "cannot poll telemetry");
                break;
            }
            if (polled <= 0)
                continue;
            char bytes[8192];
            ssize_t n = read(p[0], bytes, sizeof bytes);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                ended = 1;
                break;
            }
            for (ssize_t i = 0; i < n; ++i) {
                if (bytes[i] != '\n') {
                    if (!bytes[i] || len == MGS_LINE_MAX) {
                        result = fail(error, "invalid or oversized telemetry record");
                        break;
                    }
                    line[len++] = bytes[i];
                    continue;
                }
                if (len && line[len - 1] == '\r')
                    --len;
                line[len] = 0;
                len = 0;
                if (!line[0])
                    continue;
                if (parse(doc, line, 1, error)) {
                    result = -1;
                    break;
                }
                mj_doc *d = &doc->d;
                if (eq(d, 0, "type", "hello")) {
                    uint64_t current = num(d, 0, "memgov_pid");
                    if (current != last_pid) {
                        last_seq = 0;
                        last_pid = current;
                    }
                    connected = 1;
                } else {
                    uint64_t seq;
                    if (uint_value(d, mj_get(d, 0, "seq"), &seq)) {
                        if (seq <= last_seq)
                            continue;
                        last_seq = seq;
                    }
                }
                if (ingest(context, line, error)) {
                    result = -1;
                    break;
                }
            }
            if (result)
                break;
        }
        close(p[0]);
        stop_collector(pid);
        if (result)
            break;
        if (!stopping && now_ms() < deadline) {
            char event[128];
            snprintf(event, sizeof event,
                     "{\"type\":\"link\",\"state\":\"down\",\"t_ns\":%" PRIu64 "}",
                     now_ms() * 1000000);
            if (ingest(context, event, error)) {
                result = -1;
                break;
            }
            for (unsigned i = 0; i < 10 && !stopping; ++i) {
                if (idle && idle(context, error)) {
                    result = -1;
                    break;
                }
                sleep_ms(50);
            }
            if (result)
                break;
        }
    }
    if (!connected && !result)
        result = fail(error, "no QNX telemetry connection was established");
    free(line);
    free(doc);
    return result;
}
static int record_line(void *context, const char *line, char *error) {
    return mgs_record_write(context, line, error);
}
#endif
static int run_record(int argc, char **argv, char *error) {
    const char *name = "session";
    int input = 0;
    unsigned duration = 0;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--stdin"))
            input = 1;
        else if (!strcmp(argv[i], "--name") && i + 1 < argc)
            name = argv[++i];
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || n > 86400 || argv[i][0] == '-' || !n)
                return 2;
            duration = (unsigned)n;
        } else
            return 2;
    }
    if (input && duration)
        return fail(
            error,
            "--duration requires the local QNX collector; close stdin to finish piped input");
#ifndef __QNXNTO__
    if (!input)
        return fail(error, "use --stdin on the development PC (local collection requires QNX)");
#endif
    char stamp[32], meta[192];
    mgs_stamp((uint64_t)time(NULL), stamp);
    snprintf(meta, sizeof meta,
             "{\"tool\":\"memgov-session\",\"version\":1,\"mode\":\"%s\",\"created_utc\":\"%s\"}",
             input ? "stdin" : "local", stamp);
    mgs_recorder *r = mgs_record_open(argv[2], name, meta, error);
    if (!r)
        return -1;
    fprintf(stderr, "Recording: %s\n", mgs_record_dir(r));
    int code;
    if (input)
        code = record_stdin(r, error);
#ifdef __QNXNTO__
    else
        code = collect(r, record_line, NULL, duration, error);
#else
    else
        code = -1;
#endif
    if (!code)
        code = mgs_record_finish(
            r, stopping ? "{\"stopped\":\"signal\"}" : "{\"stopped\":\"complete\"}", error);
    if (!code)
        puts(mgs_record_dir(r));
    mgs_record_close(r);
    return code;
}
static int run_replay(int argc, char **argv, char *error) {
    double speed = 1;
    if (argc != 3) {
        if (argc != 5 || strcmp(argv[3], "--speed"))
            return 2;
        char *end;
        speed = strtod(argv[4], &end);
        if (!argv[4][0] || *end || !(speed >= 0 && speed <= DBL_MAX))
            return 2;
    }
    mgs_reader *r = mgs_read_open(argv[2], error);
    if (!r)
        return -1;
    const char *line;
    uint64_t last = 0, t;
    int code = 0;
    while (!stopping && (code = mgs_read_next(r, &line, &t, error)) > 0) {
        uint64_t delay = mgs_replay_delay(last, t, speed);
        while (delay && !stopping) {
            unsigned step = delay > 100 ? 100 : (unsigned)delay;
            sleep_ms(step);
            delay -= step;
        }
        if (stopping)
            break;
        if (t > last)
            last = t;
        if (puts(line) == EOF || fflush(stdout)) {
            code = fail(error, "cannot write replay output");
            break;
        }
    }
    mgs_read_close(r);
    return code < 0 ? code : 0;
}
static int run_report(int argc, char **argv, char *error) {
    int as_json = !strcmp(argv[argc - 1], "--json"), count = argc - 2 - as_json;
    if (count < 1)
        return 2;
    if (as_json)
        puts("[");
    int result = 0;
    for (int i = 0; i < count; ++i) {
        char *report_json = mgs_report(argv[i + 2], error);
        if (as_json && i)
            puts(",");
        if (!report_json) {
            fprintf(stderr, "%s: %s\n", argv[i + 2], error);
            result = 1;
            if (as_json)
                puts("{\"error\":\"invalid recording; see stderr\"}");
            continue;
        }
        if (as_json)
            puts(report_json);
        else {
            document *doc = malloc(sizeof *doc);
            if (!doc || parse(doc, report_json, 0, error)) {
                free(doc);
                free(report_json);
                return -1;
            }
            printf("%s\n", argv[i + 2]);
            const char *fields[] = {"samples",
                                    "duration_ns",
                                    "min_free_bytes",
                                    "peak_used_bytes",
                                    "time_low_ns",
                                    "time_critical_ns",
                                    "time_unobserved_ns",
                                    "decisions",
                                    "decisions_applied",
                                    "memgov_cpu_ns",
                                    "reaction_latency_p99_ns",
                                    "cluster_frames_on_time",
                                    "cluster_frames"};
            for (unsigned k = 0; k < sizeof fields / sizeof *fields; ++k) {
                const char *p;
                int n;
                if (mj_raw(&doc->d, mj_get(&doc->d, 0, fields[k]), &p, &n))
                    printf("  %s: %.*s\n", fields[k], n, p);
            }
            free(doc);
        }
        free(report_json);
    }
    if (as_json)
        puts("]");
    return ferror(stdout) ? fail(error, "cannot write report") : result;
}
static int run_serve(int argc, char **argv, char *error) {
    const char *endpoint = "127.0.0.1:8765", *base = "runtime/sessions", *runtime = "runtime",
               *offline = NULL, *web = "web";
    for (int i = 2; i < argc; ++i) {
        if (i + 1 == argc)
            return 2;
        if (!strcmp(argv[i], "--listen"))
            endpoint = argv[++i];
        else if (!strcmp(argv[i], "--sessions"))
            base = argv[++i];
        else if (!strcmp(argv[i], "--runtime"))
            runtime = argv[++i];
        else if (!strcmp(argv[i], "--replay"))
            offline = argv[++i];
        else if (!strcmp(argv[i], "--web"))
            web = argv[++i];
        else
            return 2;
    }
#ifndef __QNXNTO__
    if (!offline)
        return fail(error, "use --replay on the development PC; live serving requires QNX");
#endif
    web_server server;
    if (web_open(&server, endpoint, base, runtime, offline, error))
        return -1;
    server.web = web;
    int result = 0;
    if (offline) {
        mgs_reader *reader = mgs_read_open(offline, error);
        if (!reader)
            result = -1;
        else {
            const char *line;
            int code;
            while ((code = mgs_read_next(reader, &line, NULL, error)) > 0)
                if (web_ingest(&server, line, error)) {
                    code = -1;
                    break;
                }
            mgs_read_close(reader);
            result = code < 0 ? -1 : 0;
        }
    }
    if (!result) {
        printf("memgov-session: HTTP port=%u; %s; %s\n", server.port,
               offline ? "saved recording" : "local QNX telemetry",
               server.token ? "Bearer token enabled" : "read-only loopback");
        fflush(stdout);
        if (offline)
            while (!stopping) {
                web_tick(&server, error);
                sleep_ms(20);
            }
#ifdef __QNXNTO__
        else
            result = collect(&server, web_ingest, web_tick, 0, error);
#endif
    }
    web_shutdown(&server);
    return result;
}
static int run_cli(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage();
        return 0;
    }
#ifdef __QNXNTO__
    if (argc == 2 && !strcmp(argv[1], "status")) {
        char ctl[PATH_CAP];
        if (ctl_path(ctl))
            execl(ctl, ctl, "status", (char *)NULL);
        perror("memgov-session: status");
        return 1;
    }
#endif
    if (argc < 2 || (argc < 3 && strcmp(argv[1], "serve"))) {
        usage();
        return 2;
    }
    signal(SIGINT, stop_signal);
    signal(SIGTERM, stop_signal);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    char error[MGS_ERROR_MAX] = {0};
    int code;
    if (!strcmp(argv[1], "record"))
        code = run_record(argc, argv, error);
    else if (!strcmp(argv[1], "replay"))
        code = run_replay(argc, argv, error);
    else if (!strcmp(argv[1], "report"))
        code = run_report(argc, argv, error);
    else if (!strcmp(argv[1], "serve"))
        code = run_serve(argc, argv, error);
    else
        code = 2;
    if (code == 2)
        usage();
    else if (code && error[0])
        fprintf(stderr, "memgov-session: %s\n", error);
    return code < 0 ? 1 : code;
}
int main(int argc, char **argv) {
    return session_main(run_cli, argc, argv);
}
