/* Small HTTP data server for memgov-session. One loop, eight clients, no threads.
 * The supervisor remains the only policy writer. HTTP can start/stop recording.
 * Included by the CLI and its C tests; not linked into Rust Studio. */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET web_socket;
#define WEB_BAD INVALID_SOCKET
#define web_close_socket closesocket
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <dirent.h>
#include <strings.h>
typedef int web_socket;
#define WEB_BAD (-1)
#define web_close_socket close
#endif
#include "memgov_session.c"

#define WEB_CLIENTS 8
#define WEB_REQUEST 8192
#define WEB_BODY (2 * MGS_LINE_MAX + 4096)
typedef struct {
    web_socket fd;
    char request[WEB_REQUEST + 1];
    size_t used, sent, length;
    char *response;
    uint64_t deadline;
} web_client;
typedef struct {
    web_socket listener;
    web_client clients[WEB_CLIENTS];
    mgs_store *store;
    mgs_recorder *recorder;
    document *doc;
    const char *base, *runtime, *offline, *token, *web;
    char error[MGS_ERROR_MAX], instance[64];
    unsigned port;
    int connected, remote, network_ready;
    uint64_t sample_at;
} web_server;

static uint64_t web_now(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}
static int web_again(void) {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}
static int web_nonblock(web_socket fd) {
#ifdef _WIN32
    u_long on = 1;
    return ioctlsocket(fd, FIONBIO, &on) == 0;
#else
    return fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
#endif
}
static void web_drop(web_client *c) {
    if (c->fd != WEB_BAD)
        web_close_socket(c->fd);
    free(c->response);
    memset(c, 0, sizeof *c);
    c->fd = WEB_BAD;
}
static int web_finish_record(web_server *s, char *error) {
    if (!s->recorder)
        return 0;
    int result = mgs_record_finish(s->recorder, "{\"stopped\":\"web\"}", error);
    mgs_record_close(s->recorder);
    s->recorder = NULL;
    return result;
}
static void web_shutdown(web_server *s) {
    if (web_finish_record(s, s->error))
        fprintf(stderr, "recording: %s\n", s->error);
    for (unsigned i = 0; i < WEB_CLIENTS; ++i)
        web_drop(&s->clients[i]);
    if (s->listener != WEB_BAD)
        web_close_socket(s->listener);
    mgs_store_free(s->store);
    free(s->doc);
#ifdef _WIN32
    if (s->network_ready)
        WSACleanup();
#endif
}
static int web_decimal(const char *p, uint64_t *out) {
    uint64_t n = 0;
    if (!*p)
        return 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
            return 0;
        n = n * 10 + (unsigned)(*p - '0');
    }
    *out = n;
    return 1;
}
static int web_open(web_server *s, const char *endpoint, const char *base, const char *runtime,
                    const char *offline, char *error) {
    memset(s, 0, sizeof *s);
    s->listener = WEB_BAD;
    for (unsigned i = 0; i < WEB_CLIENTS; ++i)
        s->clients[i].fd = WEB_BAD;
    s->base = base;
    s->runtime = runtime;
    s->offline = offline;
    s->web = "web";
    snprintf(s->instance, sizeof s->instance, "%d-%" PRIu64, (int)process_id(), web_now());
    s->token = getenv("MEMGOV_WEB_TOKEN");
    if (s->token && !*s->token)
        s->token = NULL;
    if (s->token) {
        size_t n = strlen(s->token);
        if (n < 32 || n > 128)
            return fail(error, "MEMGOV_WEB_TOKEN needs 32..128 ASCII letters/digits");
        for (const char *p = s->token; *p; ++p)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '-' || *p == '_'))
                return fail(error, "invalid MEMGOV_WEB_TOKEN character");
    }
    char host[64];
    const char *colon = strrchr(endpoint, ':');
    uint64_t port;
    if (!colon || colon == endpoint || (size_t)(colon - endpoint) >= sizeof host ||
        !web_decimal(colon + 1, &port) || port > 65535)
        return fail(error, "listen must be IPv4:port");
    memcpy(host, endpoint, (size_t)(colon - endpoint));
    host[colon - endpoint] = 0;
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1)
        return fail(error, "use an IPv4 address");
    s->remote = (ntohl(address.sin_addr.s_addr) >> 24) != 127;
    if (s->remote && !s->token)
        return fail(error, "non-loopback listening requires MEMGOV_WEB_TOKEN");
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data))
        return fail(error, "cannot start sockets");
#endif
    s->network_ready = 1;
    s->store = mgs_store_new();
    s->doc = malloc(sizeof *s->doc);
    s->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (!s->store || !s->doc || s->listener == WEB_BAD || !web_nonblock(s->listener) ||
        bind(s->listener, (struct sockaddr *)&address, sizeof address) ||
        listen(s->listener, WEB_CLIENTS)) {
        web_shutdown(s);
        return fail(error, "cannot bind C server (address/port unavailable)");
    }
#ifdef _WIN32
    int len = sizeof address;
#else
    socklen_t len = sizeof address;
#endif
    if (getsockname(s->listener, (struct sockaddr *)&address, &len)) {
        web_shutdown(s);
        return fail(error, "cannot read listening port");
    }
    s->port = ntohs(address.sin_port);
    return 0;
}
static int web_ingest(void *context, const char *line, char *error) {
    web_server *s = context;
    if (mgs_store_push(s->store, line, error))
        return -1;
    if (parse(s->doc, line, 1, error))
        return -1;
    const mj_doc *d = &s->doc->d;
    if (eq(d, 0, "type", "hello"))
        s->connected = 1;
    if (eq(d, 0, "type", "sample")) {
        s->sample_at = web_now();
        s->connected = 1;
    }
    if (eq(d, 0, "type", "link") && eq(d, 0, "state", "down"))
        s->connected = 0;
    if (s->recorder && mgs_record_write(s->recorder, line, s->error)) {
        mgs_record_close(s->recorder);
        s->recorder = NULL; /* keep viewing after disk failure */
    }
    return 0;
}
static void web_status(web_server *s, mw_buf *w, int sample) {
    mw(w, "{\"mode\":\"%s\",\"connected\":%s,\"target\":\"%s\",\"recording\":",
       s->offline ? "replay" : "live", s->connected && !s->offline ? "true" : "false",
       s->offline ? "recording" : "local QNX");
    if (s->recorder)
        json_string(w, mgs_record_dir(s->recorder));
    else
        mw(w, "null");
    mw(w,
       ",\"instance\":\"%s\",\"optimizer\":false,\"replay_done\":%s,\"last_error\":", s->instance,
       s->offline ? "true" : "false");
    if (s->error[0])
        json_string(w, s->error);
    else
        mw(w, "null");
    mw(w, ",\"sample_age_ms\":");
    if (!s->offline && s->sample_at)
        mw(w, "%" PRIu64, web_now() - s->sample_at);
    else
        mw(w, "null");
    mw(w,
       ",\"control\":{\"owner\":\"local-supervisor\"},\"capabilities\":{\"recording\":%s,"
       "\"policy_write\":false,\"studio_ui\":true}",
       !s->offline && s->token ? "true" : "false");
    if (sample) {
        size_t n = mgs_store_samples(s->store);
        const char *p = n ? mgs_store_sample(s->store, n - 1) : NULL;
        mw(w, ",\"sample\":%s", p ? p : "null");
    }
    mw(w, "}");
}
static void web_records(web_server *s, mw_buf *w, uint64_t after) {
    uint64_t base = mgs_store_base(s->store), end = mgs_store_end(s->store);
    uint64_t next = after < base ? base : after > end ? end : after;
    mw(w, "{\"base\":%" PRIu64 ",\"reset\":%s,\"records\":[", base,
       after < base || after > end ? "true" : "false");
    unsigned count = 0;
    for (; next < end && count < 64; ++next) {
        const char *p = mgs_store_at(s->store, next);
        if (strlen(p) + w->len + 8192 >= w->cap)
            break;
        if (count++)
            mw(w, ",");
        mw(w, "%s", p);
    }
    mw(w, "],\"next\":%" PRIu64 ",\"more\":%s,\"status\":", next, next < end ? "true" : "false");
    web_status(s, w, 0);
    mw(w, "}");
}
static int web_id(const char *p) {
    size_t n = strlen(p);
    if (!n || n > 180)
        return 0;
    for (; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '-' || *p == '_'))
            return 0;
    return 1;
}
static int web_directory(const char *path) {
#ifdef _WIN32
    wchar_t wide[PATH_CAP];
    if (!wide_path(path, wide))
        return 0;
    DWORD a = GetFileAttributesW(wide);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
           !(a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
static void web_session_entry(web_server *s, mw_buf *w, const char *id, unsigned *count) {
    char path[PATH_CAP];
    if (!web_id(id) || !join(path, s->base, id) || !web_directory(path))
        return;
    if ((*count)++)
        mw(w, ",");
    json_string(w, id);
}
static int web_sessions(web_server *s, mw_buf *w) {
    unsigned count = 0;
    mw(w, "{\"sessions\":[");
#ifdef _WIN32
    char pattern[PATH_CAP];
    wchar_t wide[PATH_CAP];
    WIN32_FIND_DATAW entry;
    if (!join(pattern, s->base, "*") || !wide_path(pattern, wide))
        return 500;
    HANDLE dir = FindFirstFileW(wide, &entry);
    if (dir != INVALID_HANDLE_VALUE) {
        do {
            char id[256];
            if (WideCharToMultiByte(CP_UTF8, 0, entry.cFileName, -1, id, sizeof id, NULL, NULL))
                web_session_entry(s, w, id, &count);
        } while (count < 256 && FindNextFileW(dir, &entry));
        FindClose(dir);
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND)
        return 500;
#else
    DIR *dir = opendir(s->base);
    if (dir) {
        struct dirent *entry;
        while (count < 256 && (entry = readdir(dir)))
            web_session_entry(s, w, entry->d_name, &count);
        closedir(dir);
    } else if (errno != ENOENT)
        return 500;
#endif
    mw(w, "],\"limit\":256,\"truncated\":%s}", count == 256 ? "true" : "false");
    return 200;
}
static int web_supervisor(web_server *s, mw_buf *w) {
    if (s->offline) {
        mw(w, "{\"available\":false,\"events\":[]}");
        return 200; /* current supervisor activity does not belong to a saved replay */
    }
    char path[PATH_CAP];
    if (!join(path, s->runtime, "memgov-supervisor.log"))
        return 500;
    FILE *f = open_file(path, "rb");
    if (!f) {
        mw(w, "{\"available\":false,\"events\":[]}");
        return errno == ENOENT ? 200 : 500;
    }
    char *buffer = malloc(65537);
    if (!buffer || fseek(f, 0, SEEK_END)) {
        free(buffer);
        fclose(f);
        return 500;
    }
    long size = ftell(f), start = size > 65536 ? size - 65536 : 0;
    if (size < 0 || fseek(f, start, SEEK_SET)) {
        free(buffer);
        fclose(f);
        return 500;
    }
    size_t n = fread(buffer, 1, 65536, f);
    int bad = ferror(f);
    fclose(f);
    if (bad || memchr(buffer, 0, n)) {
        free(buffer);
        return 500;
    }
    buffer[n] = 0;
    char *p = buffer;
    if (start) {
        p = strchr(p, '\n');
        if (p)
            ++p;
    }
    mw(w, "{\"available\":true,\"tail_bytes\":65536,\"events\":[");
    unsigned count = 0;
    while (p && *p) {
        char *end = strchr(p, '\n');
        if (!end)
            break; /* a partial log write is not an event */
        *end = 0;
        char ignored[MGS_ERROR_MAX];
        if (!parse(s->doc, p, 0, ignored)) {
            if (count++)
                mw(w, ",");
            mw(w, "%s", p);
        }
        p = end + 1;
    }
    mw(w, "]}");
    free(buffer);
    return 200;
}
static int web_report(web_server *s, mw_buf *w, const char *id) {
    char path[PATH_CAP], stream[PATH_CAP];
    const char *source = s->offline;
    if (*id) {
        if (!web_id(id))
            return 400;
        if (!join(path, s->base, id) || !web_directory(path))
            return 404;
        source = path;
    } else if (s->recorder)
        source = mgs_record_dir(s->recorder);
    if (!source)
        return 409;
    if (is_dir(source)) {
        if (!join(stream, source, "stream.ndjson"))
            return 400;
    } else {
        if (strlen(source) >= sizeof stream)
            return 400;
        strcpy(stream, source);
    }
    FILE *f = open_file(stream, "rb");
    if (!f)
        return 404;
    int failed = fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    if (failed || size < 0)
        return 500;
    if (size > 16 * 1024 * 1024)
        return 413; /* larger sessions use the existing offline report command */
    char error[MGS_ERROR_MAX];
    char *json = mgs_report(source, error);
    if (!json) {
        mw(w, "{\"error\":");
        json_string(w, error);
        mw(w, "}");
        return 422;
    }
    mw(w, "%s", json);
    free(json);
    return 200;
}
static int web_equal(const char *a, const char *b) {
#ifdef _WIN32
    return _stricmp(a, b) == 0;
#else
    return strcasecmp(a, b) == 0;
#endif
}
static int web_authorized(web_server *s, const char *auth) {
    if (!s->token || !auth || strncmp(auth, "Bearer ", 7))
        return 0;
    auth += 7;
    if (strlen(auth) != strlen(s->token))
        return 0;
    unsigned diff = 0;
    for (size_t i = 0; s->token[i]; ++i)
        diff |= (unsigned char)auth[i] ^ (unsigned char)s->token[i];
    return diff == 0;
}
static int web_host(web_server *s, const char *value) {
    if (!value || strlen(value) >= 80)
        return 0;
    char host[80];
    strcpy(host, value);
    char *colon = strrchr(host, ':');
    uint64_t port = 80;
    if (colon) {
        *colon++ = 0;
        if (!web_decimal(colon, &port))
            return 0;
    }
    if (port != s->port)
        return 0;
    if (web_equal(host, "localhost"))
        return !s->remote;
    struct in_addr ip;
    return inet_pton(AF_INET, host, &ip) == 1 && (s->remote || (ntohl(ip.s_addr) >> 24) == 127);
}
/* Only these two public assets are served. API data still requires authentication
 * on a remote listener; the page can open first so the user can enter the token. */
static int web_asset(web_server *s, const char *name, mw_buf *w) {
    char path[PATH_CAP];
    if (!join(path, s->web, name))
        return 500;
    char *text = small_file(path);
    if (!text)
        return 404;
    mw(w, "%s", text);
    free(text);
    return 200;
}
static int web_route(web_server *s, char *head, const char *body, mw_buf *w, const char **type) {
    char *line = strstr(head, "\r\n");
    if (!line)
        return 400;
    *line = 0;
    char method[8], target[1024], protocol[16], extra;
    if (sscanf(head, "%7s %1023s %15s %c", method, target, protocol, &extra) != 3 ||
        (strcmp(protocol, "HTTP/1.1") && strcmp(protocol, "HTTP/1.0")) || target[0] != '/')
        return 400;
    const char *host = NULL, *origin = NULL, *auth = NULL;
    for (char *p = line + 2; *p;) {
        char *end = strstr(p, "\r\n");
        if (!end)
            return 400;
        *end = 0;
        if (!*p)
            break;
        char *colon = strchr(p, ':');
        if (!colon || colon == p || isspace((unsigned char)*p))
            return 400;
        *colon++ = 0;
        while (*colon == ' ' || *colon == '\t')
            ++colon;
        if (web_equal(p, "Host")) {
            if (host)
                return 400;
            host = colon;
        }
        if (web_equal(p, "Origin")) {
            if (origin)
                return 400;
            origin = colon;
        }
        if (web_equal(p, "Authorization")) {
            if (auth)
                return 400;
            auth = colon;
        }
        p = end + 2;
    }
    if (!web_host(s, host))
        return 403;
    if (origin) {
        char expected[96];
        snprintf(expected, sizeof expected, "http://%s", host);
        if (!web_equal(origin, expected))
            return 403;
    }
    int post = !strcmp(method, "POST");
    char *query = strchr(target, '?');
    if (query)
        *query++ = 0;
    if (!strcmp(method, "GET")) {
        const char *name = NULL;
        if (!strcmp(target, "/") || !strcmp(target, "/index.html"))
            name = "index.html";
        else if (!strcmp(target, "/benchmark.js"))
            name = "benchmark.js";
        if (name) {
            int code = web_asset(s, name, w);
            if (code == 200)
                *type = !strcmp(name, "index.html") ? "text/html" : "text/javascript";
            return code;
        }
    }
    if (s->remote || post)
        if (!web_authorized(s, auth))
            return 401;
    if (!strcmp(method, "GET")) {
        if (!strcmp(target, "/api/status") && !query) {
            web_status(s, w, 1);
            return 200;
        }
        if (!strcmp(target, "/api/records")) {
            uint64_t after = 0;
            if (query && (strncmp(query, "after=", 6) || !web_decimal(query + 6, &after)))
                return 400;
            web_records(s, w, after);
            return 200;
        }
        if (!strcmp(target, "/api/sessions") && !query)
            return web_sessions(s, w);
        if (!strcmp(target, "/api/supervisor") && !query)
            return web_supervisor(s, w);
        if (!strcmp(target, "/api/report")) {
            if (query && strncmp(query, "id=", 3))
                return 400;
            return web_report(s, w, query ? query + 3 : "");
        }
        return 404;
    }
    if (!post)
        return 405;
    if (strcmp(target, "/api/recording") || query)
        return 404;
    if (s->offline)
        return 409;
    if (!strcmp(body, "start")) {
        if (s->recorder || !s->connected)
            return 409;
        s->recorder = mgs_record_open(s->base, "web",
                                      "{\"tool\":\"memgov-session\",\"mode\":\"local\"}", s->error);
        if (!s->recorder)
            return 500;
        const char *hello = mgs_store_hello(s->store);
        if (hello && mgs_record_write(s->recorder, hello, s->error)) {
            mgs_record_close(s->recorder);
            s->recorder = NULL;
            return 500;
        }
        s->error[0] = 0;
    } else if (!strcmp(body, "stop")) {
        if (web_finish_record(s, s->error))
            return 500;
    } else
        return 400;
    mw(w, "{\"ok\":true,\"status\":");
    web_status(s, w, 0);
    mw(w, "}");
    return 200;
}
static void web_send(web_client *c, int status, const char *type, const char *body) {
    const char *reason = status == 200 ? "OK" : "Request Failed";
    size_t n = strlen(body);
    c->response = malloc(n + 320);
    if (!c->response) {
        web_drop(c);
        return;
    }
    int head = snprintf(
        c->response, n + 320,
        "HTTP/1.1 %d %s\r\nContent-Type: %s; charset=utf-8\r\n"
        "Content-Length: %zu\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "X-Memgov-Backend: c\r\nConnection: close\r\n\r\n",
        status, reason, type, n);
    memcpy(c->response + head, body, n);
    c->length = (size_t)head + n;
    c->deadline = web_now() + 5000;
}
static void web_reply(web_client *c, int status, const char *body) {
    web_send(c, status, "application/json", body);
}
/* Parse framing before routing: no chunking, duplicate lengths or request bodies > 64 bytes. */
static void web_request(web_server *s, web_client *c) {
    char *end = strstr(c->request, "\r\n\r\n");
    if (!end) {
        if (c->used == WEB_REQUEST)
            web_reply(c, 431, "{\"error\":\"headers too large\"}");
        return;
    }
    size_t head = (size_t)(end - c->request) + 4;
    uint64_t length = 0;
    int have_length = 0;
    char *p = strstr(c->request, "\r\n");
    while (p && p + 2 < end) {
        p += 2;
        char *e = strstr(p, "\r\n"), *colon = strchr(p, ':');
        if (!e || !colon || colon >= e) {
            web_reply(c, 400, "{\"error\":\"bad headers\"}");
            return;
        }
        char saved = *e, mark = *colon;
        *e = *colon = 0;
        char *v = colon + 1;
        while (*v == ' ' || *v == '\t')
            ++v;
        int bad = web_equal(p, "Transfer-Encoding");
        if (web_equal(p, "Content-Length")) {
            bad |= have_length || !web_decimal(v, &length);
            have_length = 1;
        }
        *e = saved;
        *colon = mark;
        if (bad || length > 64) {
            web_reply(c, length > 64 ? 413 : 400, "{\"error\":\"unsupported request framing\"}");
            return;
        }
        p = e;
    }
    if (head + length > c->used)
        return;
    if (head + length != c->used) {
        web_reply(c, 400, "{\"error\":\"extra request bytes\"}");
        return;
    }
    char body[65];
    memcpy(body, c->request + head, (size_t)length);
    body[length] = 0;
    c->request[head] = 0;
    char *json = malloc(WEB_BODY);
    if (!json) {
        web_reply(c, 503, "{\"error\":\"out of memory\"}");
        return;
    }
    mw_buf w;
    mw_init(&w, json, WEB_BODY);
    const char *type = "application/json";
    int status = web_route(s, c->request, body, &w, &type);
    if (w.overflow) {
        status = 500;
        type = "application/json";
        strcpy(json, "{\"error\":\"response too large\"}");
    } else if (status != 200 && (w.len == 0 || json[w.len - 1] != '}'))
        snprintf(json, WEB_BODY, "{\"error\":\"request failed\",\"status\":%d}", status);
    web_send(c, status, type, json);
    free(json);
}
static int web_tick(void *context, char *error) {
    (void)error;
    web_server *s = context;
    for (unsigned i = 0; i < WEB_CLIENTS; ++i) {
        web_client *c = &s->clients[i];
        if (c->fd == WEB_BAD) {
            c->fd = accept(s->listener, NULL, NULL);
            if (c->fd == WEB_BAD)
                continue;
            if (!web_nonblock(c->fd)) {
                web_drop(c);
                continue;
            }
            c->deadline = web_now() + 3000;
        }
        if (web_now() >= c->deadline) {
            web_drop(c);
            continue;
        }
        if (!c->response) {
            int n = recv(c->fd, c->request + c->used, (int)(WEB_REQUEST - c->used), 0);
            if (!n || (n < 0 && !web_again())) {
                web_drop(c);
                continue;
            }
            if (n > 0) {
                if (memchr(c->request + c->used, 0, (size_t)n)) {
                    web_drop(c);
                    continue;
                }
                c->used += (size_t)n;
                c->request[c->used] = 0;
                web_request(s, c);
            }
        }
        if (c->response) {
            int n = send(c->fd, c->response + c->sent, (int)(c->length - c->sent), 0);
            if (n > 0)
                c->sent += (size_t)n;
            if (!n || (n < 0 && !web_again()) || c->sent == c->length)
                web_drop(c);
        }
    }
    return 0;
}
