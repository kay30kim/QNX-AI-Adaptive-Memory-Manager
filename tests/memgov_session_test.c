/* Portable session regression tests. The same executable runs on QNX. */
#include "../src/session/session_http.c"
#include "../src/session/session_main.h"

static unsigned checks;
static char error[MGS_ERROR_MAX], fixture[PATH_CAP];
static void remove_fixture(const char *path) {
#ifdef _WIN32
    wchar_t wide[PATH_CAP];
    if (wide_path(path, wide))
        _wremove(wide);
#else
    remove(path);
#endif
}
static void check(int ok, const char *why) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s (%s)\n", why, error);
        exit(1);
    }
    ++checks;
}
static void write_file(const char *name, const char *text) {
    char path[PATH_CAP];
    check(join(path, fixture, name), "fixture path fits");
    FILE *f = open_file(path, "wb");
    check(f != NULL, "open fixture");
    check(fputs(text, f) != EOF && fclose(f) == 0, "write fixture");
}
static char *read_in(const char *dir, const char *name) {
    char path[PATH_CAP];
    check(join(path, dir, name), "result path fits");
    char *s = small_file(path);
    check(s != NULL, "read result");
    return s;
}
static void expect(const mj_doc *d, const char *key, uint64_t wanted) {
    uint64_t n = 0;
    check(uint_value(d, mj_get(d, 0, key), &n) && n == wanted, key);
}
static void recording(const char *base) {
    const char *line =
        "{\"type\":\"sample\",\"seq\":5,\"t_ns\":9007199254740993,\"total\":18446744073709551615,"
        "\"free\":885141504,\"level\":\"ok\",\"dry_run\":false,\"tiers\":{\"normal\":900,"
        "\"background\":750},\"memgov\":{\"cpu_ns\":42,\"private\":3047424},\"procs\":[{\"pid\":7,"
        "\"name\":\"a,b\\\"\\n\\ud55c\",\"class\":\"background\",\"private\":10485761,\"cap\":0,"
        "\"tier\":750,\"leak\":0,\"protected\":0}]}";
    mgs_recorder *r = mgs_record_open(base, "unit test", "{\"tool\":\"test\"}", error);
    check(r != NULL, "create C recording");
    mgs_recorder *other = mgs_record_open(base, "unit test", "{}", error);
    check(other != NULL && strcmp(mgs_record_dir(r), mgs_record_dir(other)),
          "same-second recording never overwrites another session");
    mgs_record_close(other);
    check(mgs_record_write(r, line, error) == 0, "record exact unsigned integers");
    check(mgs_record_finish(r, "{\"stopped\":\"test\"}", error) == 0, "finish recording");
    char *s = read_in(mgs_record_dir(r), "system.csv");
    check(
        strstr(s, "9007199254740993,5,18446744073709551615,885141504,ok,0,900,750,42,3047424\n") !=
            NULL,
        "CSV preserves 64-bit integers without float rounding");
    free(s);
    s = read_in(mgs_record_dir(r), "processes.csv");
    check(strstr(s, "7,\"a,b\"\"\n\xED\x95\x9C\",background,10485761") != NULL,
          "CSV quotes commas, quotes, newline and Unicode");
    free(s);
    mgs_reader *reader = mgs_read_open(mgs_record_dir(r), error);
    check(reader != NULL, "read session directory");
    const char *back;
    uint64_t t;
    check(mgs_read_next(reader, &back, &t, error) == 1 && !strcmp(back, line) &&
              t == 9007199254740993ull,
          "replay keeps the original NDJSON and timestamp");
    check(mgs_read_next(reader, &back, &t, error) == 0, "replay reaches EOF");
    mgs_read_close(reader);
    check(mgs_record_write(r, line, error) < 0, "finished recorder rejects writes");
    mgs_record_close(r);
    r = mgs_record_open(base, "bad", "{}", error);
    check(r != NULL, "create failure fixture");
    check(mgs_record_write(r, "{\"type\":\"sample\",\"free\":oops}", error) < 0,
          "malformed JSON rejected before recording");
    check(mgs_record_finish(r, "{}", error) < 0,
          "failed recording cannot publish a successful summary");
    mgs_record_close(r);
    char stamp[32];
    mgs_stamp(951786123, stamp);
    check(!strcmp(stamp, "20000229-010203"), "UTC leap-day timestamp");
    check(mgs_replay_delay(1000000000, 1500000000, 2) == 250, "replay speed factor");
    check(mgs_replay_delay(1, 90000000000, 1) == 2000 && mgs_replay_delay(2, 1, 1) == 0 &&
              mgs_replay_delay(1, 2, 0) == 0,
          "replay bounds waits and handles backwards events and speed zero");
}
static void store_test(void) {
    mgs_store *s = mgs_store_new();
    check(s != NULL, "create bounded store");
    for (unsigned i = 0; i < 200005; ++i)
        if (mgs_store_push(s, "{\"type\":\"sample\",\"t_ns\":42}", error))
            check(0, "store push");
    check(mgs_store_base(s) == 5 && mgs_store_end(s) == 200005,
          "history uses monotonic cursors after eviction");
    check(!mgs_store_at(s, 4) && mgs_store_at(s, 5) && !mgs_store_at(s, 200005),
          "expired and future cursors are bounded");
    check(mgs_store_samples(s) == 360 && mgs_store_time(s) == 42,
          "planner sample window remains bounded");
    check(mgs_store_push(s, "{\"type\":\"hello\",\"memgov_pid\":1}", error) == 0 &&
              strstr(mgs_store_hello(s), "memgov_pid"),
          "keep latest hello");
    check(mgs_store_push(s, "{\"type\":\"event\",\"kind\":\"start\",\"pid\":1}", error) == 0 &&
              strstr(mgs_store_start(s), "start"),
          "keep latest governor start");
    check(mgs_store_push(s, "[]", error) < 0 && mgs_store_end(s) == 200007,
          "invalid data does not advance the cursor");
    mgs_store_free(s);
}
static void report_test(void) {
    char path[PATH_CAP];
    join(path, fixture, "cluster.log");
    remove_fixture(path);
    write_file(
        "stream.ndjson",
        "{\"type\":\"hello\",\"interval_ms\":500}\n"
        "{\"type\":\"sample\",\"t_ns\":1000000000,\"total\":1000,\"free\":600,\"level\":\"low\","
        "\"dry_run\":false,\"memgov\":{\"pid\":1,\"cpu_ns\":100,\"private\":1},\"procs\":[{\"pid\":"
        "7,\"name\":\"a\",\"class\":\"background\",\"private\":300,\"protected\":0},"
        "{\"name\":\"nav-cache\",\"class\":\"unmanaged\",\"private\":80,\"protected\":1}]}\n"
        "{\"type\":\"sample\",\"t_ns\":1500000000,\"total\":1000,\"free\":500,\"level\":"
        "\"critical\",\"dry_run\":false,\"memgov\":{\"pid\":1,\"cpu_ns\":300},\"procs\":[]}\n"
        "{\"type\":\"sample\",\"t_ns\":3500000000,\"total\":1000,\"free\":450,\"level\":\"ok\","
        "\"dry_run\":false,\"memgov\":{\"pid\":2,\"cpu_ns\":50},\"procs\":[]}\n"
        "{\"type\":\"sample\",\"t_ns\":4000000000,\"total\":1000,\"free\":550,\"level\":\"ok\","
        "\"dry_run\":false,\"memgov\":{\"pid\":2,\"cpu_ns\":90},\"procs\":[]}\n"
        "{\"type\":\"decision\",\"trigger\":\"tick\",\"action\":\"tier\",\"latency_ns\":9000000}\n"
        "{\"type\":\"decision\",\"trigger\":\"free_trigger\",\"action\":\"cap\",\"latency_ns\":"
        "40000}\n"
        "{\"type\":\"decision\",\"trigger\":\"growth_trigger\",\"action\":\"cap\",\"latency_ns\":"
        "60000}\n"
        "{\"type\":\"event\",\"kind\":\"report\",\"subscriber\":\"cluster\",\"items\":{\"frames\":"
        "10,\"missed\":1,\"alloc_fail\":0,\"late\":1}}\n");
    char *text = mgs_report(fixture, error);
    check(text != NULL, "summarize samples and decisions");
    document *doc = malloc(sizeof *doc);
    check(doc != NULL && parse(doc, text, 0, error) == 0, "report is JSON");
    expect(&doc->d, "samples", 4);
    expect(&doc->d, "reaction_decisions", 2);
    expect(&doc->d, "reaction_latency_p50_ns", 40000);
    expect(&doc->d, "reaction_latency_p99_ns", 60000);
    expect(&doc->d, "decision_latency_max_ns", 9000000);
    expect(&doc->d, "memgov_cpu_ns", 240);
    expect(&doc->d, "memgov_lifetimes", 2);
    expect(&doc->d, "peak_used_bytes", 550);
    expect(&doc->d, "peak_noncritical_private_bytes", 300);
    expect(&doc->d, "peak_private_nav_cache", 80);
    check(mj_get(&doc->d, mj_get(&doc->d, 0, "peak_private"), "nav-cache") < 0,
          "named workload peak remains separate from managed-process peaks");
    expect(&doc->d, "time_low_ns", 500000000);
    expect(&doc->d, "time_critical_ns", 0);
    expect(&doc->d, "time_unobserved_ns", 2000000000);
    check(eq(&doc->d, mj_get(&doc->d, 0, "platform"), "detected", "not recorded"),
          "legacy platform is not guessed");
    free(text);
    const char *bad[] = {"@@C frames=10", "cluster: done frames=11 missed=0 alloc_fail=0 late=0",
                         "cluster: done frames=11 missed=3 alloc_fail=0 late=3",
                         "cluster: done frames=11 missed=2 alloc_fail=0 late=1",
                         "cluster: done frames=11 missed=0 alloc_fail=0"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        write_file("cluster.log", bad[i]);
        text = mgs_report(fixture, error);
        check(text == NULL, "incomplete or contradictory workload counters cannot be scored");
    }
    write_file(
        "cluster.log",
        "@@C t_ns=100\n@@C t_ns=300\ncluster: done frames=11 missed=2 alloc_fail=0 late=2\n");
    text = mgs_report(fixture, error);
    check(text != NULL && parse(doc, text, 0, error) == 0,
          "complete terminal counters cover telemetry tail");
    expect(&doc->d, "cluster_frames", 11);
    expect(&doc->d, "cluster_stream_frames", 10);
    expect(&doc->d, "cluster_frames_on_time", 9);
    expect(&doc->d, "cluster_report_span_ns", 200);
    free(text);
    remove_fixture(path);
    write_file("stream.ndjson", "{\"type\":\"sample\",\"t_ns\":2,\"free\":1,\"level\":\"ok\"}\n{"
                                "\"type\":\"sample\",\"t_ns\":1,\"free\":1,\"level\":\"ok\"}\n");
    text = mgs_report(fixture, error);
    check(text == NULL, "backwards sample time rejected");
    const char *invalid[] = {"{\"type\":\"sample\",\"free\":NaN}",
                             "{\"type\":\"sample\",\"free\":01}",
                             "{\"type\":\"sample\",\"x\":\"\\q\"}",
                             "{\"type\":\"sample\",\"x\":\"\\ud800\"}",
                             "{\"free\":1}",
                             "[]"};
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        write_file("stream.ndjson", invalid[i]);
        text = mgs_report(fixture, error);
        check(text == NULL, "invalid stream is an error, not an empty successful report");
    }
    free(doc);
}
static void http_pause(void) {
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec t = {0, 1000000};
    nanosleep(&t, NULL);
#endif
}
static web_socket http_connect(web_server *s) {
    web_socket fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)s->port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(fd != WEB_BAD && !connect(fd, (struct sockaddr *)&addr, sizeof addr) && web_nonblock(fd),
          "connect HTTP client");
    return fd;
}
static char *http_call(web_server *s, const char *method, const char *path, const char *headers,
                       const char *body, int wanted) {
    web_socket fd = http_connect(s);
    char request[4096];
    int n = snprintf(request, sizeof request,
                     "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n%sContent-Length: %zu\r\n\r\n%s",
                     method, path, s->port, headers, strlen(body), body);
    check(n > 0 && n < (int)sizeof request && send(fd, request, n, 0) == n, "send HTTP request");
    char *reply = malloc(WEB_BODY + 512);
    check(reply != NULL, "allocate HTTP reply");
    size_t used = 0;
    int done = 0;
    uint64_t until = web_now() + 5000;
    while (web_now() < until && used < WEB_BODY + 511) {
        if (s->listener != WEB_BAD)
            web_tick(s, error);
        n = recv(fd, reply + used, (int)(WEB_BODY + 511 - used), 0);
        if (!n) {
            done = 1;
            break;
        }
        if (n > 0)
            used += (size_t)n;
        else if (!web_again())
            break;
        http_pause();
    }
    web_close_socket(fd);
    reply[used] = 0;
    int status = 0;
    check(done && sscanf(reply, "HTTP/1.1 %d", &status) == 1 && status == wanted, path);
    char *start = strstr(reply, "\r\n\r\n"), *length = strstr(reply, "Content-Length: ");
    unsigned long long bytes = 0;
    check(start && length && sscanf(length, "Content-Length: %llu", &bytes) == 1 &&
              bytes == strlen(start + 4),
          "HTTP content length is exact");
    int json = strstr(reply, "Content-Type: application/json;") != NULL;
    check(strstr(reply, "X-Memgov-Backend: c\r\n") != NULL, "screen can identify the C backend");
    memmove(reply, start + 4, strlen(start + 4) + 1);
    if (json)
        check(!parse(s->doc, reply, 0, error), "HTTP response is valid JSON");
    return reply;
}
static void http_token(const char *value) {
#ifdef _WIN32
    _putenv_s("MEMGOV_WEB_TOKEN", value ? value : "");
#else
    if (value)
        setenv("MEMGOV_WEB_TOKEN", value, 1);
    else
        unsetenv("MEMGOV_WEB_TOKEN");
#endif
}
static void http_test(const char *base) {
    const char *old = getenv("MEMGOV_WEB_TOKEN");
    char *saved = old ? copy_text(old, strlen(old)) : NULL;
    http_token(NULL);
    web_server server;
    check(web_open(&server, "0.0.0.0:0", base, fixture, NULL, error) < 0,
          "remote listener needs a token");
    check(!web_open(&server, "127.0.0.1:0", base, fixture, NULL, error),
          "open read-only C HTTP server");
    server.web = fixture;
    write_file("index.html", "<!doctype html><title>Studio fixture</title>");
    write_file("benchmark.js", "/* shared Studio asset */");
    char *page = http_call(&server, "GET", "/?theme=light", "", "", 200);
    check(strstr(page, "Studio fixture") != NULL, "serve the shared Studio page");
    free(page);
    free(http_call(&server, "GET", "/benchmark.js", "", "", 200));
    free(http_call(&server, "GET", "/../memgov-supervisor.conf", "", "", 404));
    free(http_call(&server, "GET", "/%2e%2e/secret", "", "", 404));
    free(http_call(&server, "GET", "/api/status", "", "", 200));
    free(http_call(&server, "POST", "/api/recording", "", "start", 401));
    free(http_call(&server, "GET", "/api/records?after=-1", "", "", 400));
    free(http_call(&server, "GET", "/api/status", "Host: bad.example\r\n", "", 400));
    free(http_call(&server, "GET", "/api/status", "Origin: https://bad.example\r\n", "", 403));
    free(http_call(&server, "GET", "/api/status", "Content-Length: 0\r\n", "", 400));
    free(http_call(&server, "GET", "/api/status", "Transfer-Encoding: chunked\r\n", "", 400));
    free(http_call(&server, "GET", "/api/report?id=../secret", "", "", 400));
    free(http_call(&server, "GET", "/api/report?id=%2e%2e", "", "", 400));
    web_socket slow = http_connect(&server);
    check(send(slow, "GET /", 5, 0) == 5, "hold a partial HTTP request");
    free(http_call(&server, "GET", "/api/status", "", "", 200));
    web_close_socket(slow);
    web_shutdown(&server);

    const char *auth = "Authorization: Bearer test-token-012345678901234567890123\r\n";
    http_token("test-token-012345678901234567890123");
    check(!web_open(&server, "127.0.0.1:0", base, fixture, NULL, error),
          "open recording API with token");
    free(http_call(&server, "POST", "/api/recording", auth, "start", 409));
    check(!web_ingest(&server, "{\"type\":\"hello\",\"interval_ms\":500}", error),
          "HTTP store accepts telemetry hello");
    const char *sample = "{\"type\":\"sample\",\"seq\":1,\"t_ns\":1000000000,\"total\":1000,"
                         "\"free\":600,\"level\":\"ok\"}";
    check(!web_ingest(&server, sample, error), "HTTP store accepts live sample");
    free(http_call(&server, "POST", "/api/recording", "Authorization: Bearer wrong\r\n", "start",
                   401));
    free(http_call(&server, "POST", "/api/recording", auth, "start", 200));
    char session[PATH_CAP];
    strcpy(session, mgs_record_dir(server.recorder));
    free(http_call(&server, "POST", "/api/recording", auth, "start", 409));
    check(!web_ingest(&server, sample, error), "HTTP recording shares the existing C writer");
    free(http_call(&server, "GET", "/api/report", "", "", 200));
    free(http_call(&server, "POST", "/api/recording", auth, "stop", 200));
    check(server.recorder == NULL, "HTTP stop releases the recorder");
    char *summary = read_in(session, "summary.json");
    free(summary);
    char target[256];
    const char *id = strrchr(session, '/');
    snprintf(target, sizeof target, "/api/report?id=%s", id ? id + 1 : session);
    free(http_call(&server, "GET", target, "", "", 200));
    free(http_call(&server, "GET", "/api/sessions", "", "", 200));
    char *records = http_call(&server, "GET", "/api/records?after=0", "", "", 200);
    check(strstr(records, "\"seq\":1") && strstr(records, "\"next\":3"),
          "HTTP page preserves records and cursor");
    free(records);
    write_file("memgov-supervisor.log", "{\"ev\":\"solver\",\"engine\":\"c-grid\"}\n{\"ev\":\"ai_"
                                        "gate\",\"consult\":true}\n{partial");
    records = http_call(&server, "GET", "/api/supervisor", "", "", 200);
    check(strstr(records, "c-grid") && strstr(records, "ai_gate") && !strstr(records, "partial"),
          "API exposes complete solver/AI events only");
    free(records);
    free(http_call(&server, "POST", "/api/command", auth, "set-tier normal 900", 404));
    server.remote = 1;
    server.web = fixture;
    free(http_call(&server, "GET", "/index.html", "", "", 200));
    free(http_call(&server, "GET", "/api/status", "", "", 401));
    free(http_call(&server, "GET", "/api/status", auth, "", 200));
    server.remote = 0;
    free(http_call(&server, "POST", "/api/recording", auth, "start", 200));
    web_shutdown(&server);
    http_token(saved);
    free(saved);
}
#ifdef __QNXNTO__
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <fcntl.h>
extern char **environ;
static int runtime_owned;
static char live_log[PATH_CAP];
static uint64_t test_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void pause_ms(unsigned ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}
static pid_t spawn_test(char **args, const char *log) {
    posix_spawn_file_actions_t f;
    posix_spawn_file_actions_init(&f);
    posix_spawn_file_actions_addopen(&f, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&f, 1, log, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    posix_spawn_file_actions_adddup2(&f, 1, 2);
    pid_t pid = -1;
    int e = posix_spawn(&pid, args[0], &f, NULL, args, environ);
    posix_spawn_file_actions_destroy(&f);
    check(!e, "spawn QNX command");
    return pid;
}
static int wait_test(pid_t pid, unsigned ms) {
    uint64_t until = test_ms() + ms;
    do {
        int status;
        pid_t p = waitpid(pid, &status, WNOHANG);
        if (p == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (p < 0 && errno != EINTR)
            return 1;
        pause_ms(50);
    } while (test_ms() < until);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return 1;
}
static void stop_owned_runtime(void) {
    if (runtime_owned) {
        char *args[] = {"/proc/boot/memgov-run", "stop", NULL};
        wait_test(spawn_test(args, live_log), 20000);
        runtime_owned = 0;
    }
}
static void recorded_path(const char *log, char path[PATH_CAP]) {
    char *s = small_file(log);
    check(s != NULL, "collector returned a recording path");
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    char *last = strrchr(s, '\n');
    last = last ? last + 1 : s;
    check(strlen(last) < PATH_CAP && is_dir(last), "recording directory exists");
    strcpy(path, last);
    free(s);
}
static void live_http_test(const char *base, const char *runtime_dir, const char *output) {
    http_token("test-token-012345678901234567890123");
    char *args[] = {"/proc/boot/memgov-session",
                    "serve",
                    "--listen",
                    "127.0.0.1:0",
                    "--sessions",
                    (char *)base,
                    "--runtime",
                    (char *)runtime_dir,
                    "--web",
                    "/proc/boot",
                    NULL};
    pid_t server = spawn_test(args, output);
    http_token(NULL);
    unsigned port = 0;
    uint64_t until = test_ms() + 5000;
    while (!port && test_ms() < until) {
        char *log = small_file(output);
        if (log)
            sscanf(log, "memgov-session: HTTP port=%u", &port);
        free(log);
        pause_ms(50);
    }
    check(port > 0, "QNX C HTTP server listens on an assigned local port");
    web_server client = {0};
    client.listener = WEB_BAD;
    client.port = port;
    client.doc = malloc(sizeof *client.doc);
    check(client.doc != NULL, "allocate live HTTP parser");
    char *page = http_call(&client, "GET", "/", "", "", 200);
    check(strstr(page, "memgov studio") && strstr(page, "session-panel"),
          "QNX serves the shared Studio screen");
    free(page);
    char *json = NULL;
    until = test_ms() + 5000;
    do {
        free(json);
        json = http_call(&client, "GET", "/api/status", "", "", 200);
        if (mj_get(&client.doc->d, mj_get(&client.doc->d, 0, "sample"), "t_ns") >= 0)
            break;
        pause_ms(100);
    } while (test_ms() < until);
    int sample = mj_get(&client.doc->d, 0, "sample");
    pid_t governor = (pid_t)num(&client.doc->d, mj_get(&client.doc->d, sample, "memgov"), "pid");
    check(governor > 0 && flag(&client.doc->d, 0, "connected"), "HTTP exposes live QNX samples");
    free(json);
    const char *auth = "Authorization: Bearer test-token-012345678901234567890123\r\n";
    json = http_call(&client, "POST", "/api/recording", auth, "start", 200);
    char *dir =
        string(&client.doc->d,
               mj_get(&client.doc->d, mj_get(&client.doc->d, 0, "status"), "recording"), "");
    check(dir && is_dir(dir), "HTTP starts a QNX recording");
    free(json);
    web_socket slow = http_connect(&client);
    check(send(slow, "GET /", 5, 0) == 5, "hold a slow QNX HTTP client");
    free(http_call(&client, "GET", "/api/records?after=0", "", "", 200));
    web_close_socket(slow);
    pause_ms(700);
    free(http_call(&client, "GET", "/api/report", "", "", 200));
    json = http_call(&client, "GET", "/api/supervisor", "", "", 200);
    check(flag(&client.doc->d, 0, "available"), "HTTP reads the actual supervisor log");
    free(json);
    check(kill(governor, SIGKILL) == 0, "restart governor while serving HTTP");
    pid_t replacement = governor;
    until = test_ms() + 12000;
    do {
        json = http_call(&client, "GET", "/api/status", "", "", 200);
        sample = mj_get(&client.doc->d, 0, "sample");
        replacement = (pid_t)num(&client.doc->d, mj_get(&client.doc->d, sample, "memgov"), "pid");
        free(json);
        if (replacement > 0 && replacement != governor)
            break;
        pause_ms(200);
    } while (test_ms() < until);
    check(replacement > 0 && replacement != governor,
          "HTTP stays available and resumes samples after governor restart");
    free(http_call(&client, "POST", "/api/recording", auth, "stop", 200));
    json = read_in(dir, "summary.json");
    free(json);
    free(dir);
    json = http_call(&client, "POST", "/api/recording", auth, "start", 200);
    dir = string(&client.doc->d,
                 mj_get(&client.doc->d, mj_get(&client.doc->d, 0, "status"), "recording"), "");
    free(json);
    check(kill(server, SIGTERM) == 0 && wait_test(server, 5000) == 0,
          "SIGTERM stops the C server cleanly");
    json = read_in(dir, "summary.json");
    free(json);
    free(dir);
    check(access("/dev/memgov", F_OK) == 0, "stopping HTTP leaves the memory manager running");
    free(client.doc);
}
static void live_test(const char *base) {
    check(access("/dev/memgov", F_OK) != 0 && access("/dev/name/local/memgov-run", F_OK) != 0,
          "isolated QNX test has no existing controller");
    char runtime_dir[PATH_CAP], output[PATH_CAP], path[PATH_CAP], replay_log[PATH_CAP];
    join(runtime_dir, base, "runtime");
    join(live_log, base, "runtime.log");
    join(output, base, "record.log");
    join(replay_log, base, "replay.ndjson");
    atexit(stop_owned_runtime);
    char *start[] = {"/proc/boot/memgov-run", "-d", runtime_dir, NULL};
    check(wait_test(spawn_test(start, live_log), 25000) == 0, "start QNX C runtime for recording");
    runtime_owned = 1;
    char *record[] = {"/proc/boot/memgov-session",
                      "record",
                      (char *)base,
                      "--name",
                      "live",
                      "--duration",
                      "7",
                      NULL};
    pid_t recorder = spawn_test(record, output);
    pause_ms(1800);
    char *status[] = {"/proc/boot/memgov-session", "status", NULL};
    check(wait_test(spawn_test(status, live_log), 4000) == 0, "C status collects real QNX state");
    char *s = small_file(live_log);
    document *doc = malloc(sizeof *doc);
    check(s && doc && !parse(doc, s, 1, error), "parse real QNX status");
    pid_t governor = (pid_t)num(&doc->d, 0, "memgov_pid");
    free(s);
    free(doc);
    check(governor > 0 && kill(governor, SIGKILL) == 0, "inject governor restart while recording");
    check(wait_test(recorder, 15000) == 0, "collector reconnects and finishes by duration");
    recorded_path(output, path);
    mgs_reader *r = mgs_read_open(path, error);
    check(r != NULL, "read native QNX recording");
    const char *line;
    unsigned samples = 0, hellos = 0;
    int code;
    while ((code = mgs_read_next(r, &line, NULL, error)) > 0) {
        if (eq(&r->doc->d, 0, "type", "sample"))
            ++samples;
        if (eq(&r->doc->d, 0, "type", "hello"))
            ++hellos;
    }
    check(code == 0 && samples >= 3 && hellos >= 2,
          "recording contains samples before and after reconnect");
    mgs_read_close(r);
    char *report_args[] = {"/proc/boot/memgov-session", "report", path, "--json", NULL};
    check(wait_test(spawn_test(report_args, live_log), 5000) == 0, "QNX generates the C report");
    char *replay_args[] = {"/proc/boot/memgov-session", "replay", path, "--speed", "0", NULL};
    check(wait_test(spawn_test(replay_args, replay_log), 5000) == 0,
          "QNX replays without applying commands");
    char *original = read_in(path, "stream.ndjson"), *back = small_file(replay_log);
    check(back && !strcmp(original, back), "QNX replay reproduces the recorded lines");
    free(original);
    free(back);
    recorder = spawn_test(record, output);
    pause_ms(1800);
    kill(recorder, SIGTERM);
    check(wait_test(recorder, 5000) == 0, "SIGTERM finalizes the recording");
    recorded_path(output, path);
    s = read_in(path, "summary.json");
    check(strstr(s, "\"stopped\":\"signal\"") != NULL, "signal stop saves the summary");
    free(s);
    check(access("/dev/memgov", F_OK) == 0,
          "stopping the recorder leaves memory management running");
    live_http_test(base, runtime_dir, output);
    stop_owned_runtime();
    check(access("/dev/memgov", F_OK) != 0, "recording test cleans up its own runtime");
}
#endif
static int run_tests(int argc, char **argv) {
    const char *base = argc > 1 ? argv[1] : ".build/session-tests";
    check(mkdir_private(base) == 0 || is_dir(base), "create test base");
    check(join(fixture, base, "report-fixture"), "fixture directory path");
    check(mkdir_private(fixture) == 0 || is_dir(fixture), "create report fixture");
    recording(base);
    store_test();
    report_test();
    http_test(base);
#ifdef __QNXNTO__
    if (argc > 2 && !strcmp(argv[2], "--live"))
        live_test(base);
#endif
    printf("SESSION_PASS checks=%u\n", checks);
    return 0;
}
int main(int argc, char **argv) {
    return session_main(run_tests, argc, argv);
}
