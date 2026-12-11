/* Session recording, replay and exact report metrics. Shared with Rust through
 * the small C API in memgov_session.h; QNX uses it without Rust. */
#include "memgov_session.h"
#include "../common/mg_json.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <float.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#include <windows.h>
#define process_id() _getpid()
#else
#include <unistd.h>
#define mkdir_private(p) mkdir(p, 0700)
#define process_id() getpid()
#endif

#define PATH_CAP 4096
#define TOKEN_CAP 32768
#define METRIC_MAX 1000000
#ifdef _WIN32
/* Rust and our files use UTF-8, including when Windows uses a different code page. */
static int wide_path(const char *path, wchar_t out[PATH_CAP]) {
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out, PATH_CAP))
        return 1;
    errno = EINVAL;
    return 0;
}
static int mkdir_private(const char *path) {
    wchar_t wide[PATH_CAP];
    return wide_path(path, wide) ? _wmkdir(wide) : -1;
}
static FILE *open_file(const char *path, const char *mode) {
    wchar_t wide[PATH_CAP], flags[8];
    size_t n = strlen(mode);
    if (n >= sizeof flags / sizeof *flags || !wide_path(path, wide))
        return NULL;
    for (size_t i = 0; i <= n; ++i)
        flags[i] = (wchar_t)mode[i];
    return _wfopen(wide, flags);
}
#else
#define open_file fopen
#endif
typedef struct {
    mj_doc d;
    mj_tok tokens[TOKEN_CAP];
} document;
struct mgs_reader {
    FILE *file;
    char *line;
    document *doc;
    unsigned number;
};
struct mgs_recorder {
    char dir[PATH_CAP];
    FILE *stream, *system, *processes;
    document *doc;
    uint64_t records, samples, decisions, first, last;
    int failed, finished;
};
static int fail(char *error, const char *message) {
    if (error)
        snprintf(error, MGS_ERROR_MAX, "%s", message);
    return -1;
}
static char *copy_text(const char *p, size_t n) {
    char *s = malloc(n + 1);
    if (s) {
        memcpy(s, p, n);
        s[n] = 0;
    }
    return s;
}
void mgs_free(void *p) {
    free(p);
}
static int join(char out[PATH_CAP], const char *dir, const char *name) {
    int n = snprintf(out, PATH_CAP, "%s/%s", dir, name);
    return n >= 0 && n < PATH_CAP;
}
static int is_dir(const char *path) {
#ifdef _WIN32
    struct _stat64 st;
    wchar_t wide[PATH_CAP];
    return wide_path(path, wide) && _wstat64(wide, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFDIR;
#else
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
#endif
}
void mgs_stamp(uint64_t seconds, char out[32]) {
    time_t t = (time_t)seconds;
    struct tm value;
#ifdef _WIN32
    if (gmtime_s(&value, &t)) {
        out[0] = 0;
        return;
    }
#else
    if (!gmtime_r(&t, &value)) {
        out[0] = 0;
        return;
    }
#endif
    strftime(out, 32, "%Y%m%d-%H%M%S", &value);
}

/* mg_json supplies structure and tokens. Validate JSON primitives and escapes
 * here as files may be damaged; never turn malformed numbers into zero. */
static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; ++i) {
        int c = (unsigned char)p[i];
        if (!isxdigit(c))
            return -1;
        v = v * 16 + (isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
    }
    return v;
}
static int string_valid(const char *p, const char *end) {
    while (p < end) {
        unsigned c = (unsigned char)*p++;
        if (c == '\\') {
            if (p == end)
                return 0;
            c = (unsigned char)*p++;
            if (strchr("\"\\/bfnrt", (int)c))
                continue;
            if (c != 'u' || end - p < 4)
                return 0;
            int cp = hex4(p);
            p += 4;
            if (cp < 0 || (cp >= 0xdc00 && cp <= 0xdfff))
                return 0;
            if (cp >= 0xd800 && cp <= 0xdbff) {
                if (end - p < 6 || p[0] != '\\' || p[1] != 'u')
                    return 0;
                int lo = hex4(p + 2);
                p += 6;
                if (lo < 0xdc00 || lo > 0xdfff)
                    return 0;
            }
        } else if (c >= 0x80) {
            unsigned cp = c;
            int n;
            if (c >= 0xc2 && c <= 0xdf) {
                n = 1;
                cp &= 31;
            } else if (c >= 0xe0 && c <= 0xef) {
                n = 2;
                cp &= 15;
            } else if (c >= 0xf0 && c <= 0xf4) {
                n = 3;
                cp &= 7;
            } else
                return 0;
            if (end - p < n)
                return 0;
            for (int i = 0; i < n; ++i) {
                unsigned b = (unsigned char)*p++;
                if ((b & 0xc0) != 0x80)
                    return 0;
                cp = cp * 64 + (b & 63);
            }
            if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10ffff ||
                (cp >= 0xd800 && cp <= 0xdfff))
                return 0;
        }
    }
    return 1;
}
static int number_valid(const char *p, const char *end) {
    if (p < end && *p == '-')
        ++p;
    if (p == end)
        return 0;
    if (*p == '0')
        ++p;
    else {
        if (*p < '1' || *p > '9')
            return 0;
        while (p < end && isdigit((unsigned char)*p))
            ++p;
    }
    if (p < end && *p == '.') {
        ++p;
        if (p == end || !isdigit((unsigned char)*p))
            return 0;
        while (p < end && isdigit((unsigned char)*p))
            ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < end && (*p == '+' || *p == '-'))
            ++p;
        if (p == end || !isdigit((unsigned char)*p))
            return 0;
        while (p < end && isdigit((unsigned char)*p))
            ++p;
    }
    return p == end;
}
static int parse(document *doc, const char *line, int record, char *error) {
    size_t n = strlen(line);
    mj_doc *d = &doc->d;
    if (n > MGS_LINE_MAX || mj_parse(d, line, n, doc->tokens, TOKEN_CAP) < 0 ||
        d->t[0].type != MJ_OBJ)
        return fail(error, "invalid JSON object or record too large");
    for (int i = 0; i < d->n; ++i) {
        const char *p = line + d->t[i].start, *end = line + d->t[i].end;
        size_t len = (size_t)(end - p);
        if (d->t[i].type == MJ_STR && !string_valid(p, end))
            return fail(error, "invalid JSON string");
        if (d->t[i].type == MJ_PRIM &&
            !(len == 4 && (!memcmp(p, "true", 4) || !memcmp(p, "null", 4))) &&
            !(len == 5 && !memcmp(p, "false", 5)) && !number_valid(p, end))
            return fail(error, "invalid JSON number");
    }
    int type = mj_get(d, 0, "type");
    if (record && (type < 0 || d->t[type].type != MJ_STR))
        return fail(error, "missing record type");
    return 0;
}
static int uint_value(const mj_doc *d, int tok, uint64_t *value) {
    if (tok < 0 || d->t[tok].type != MJ_PRIM)
        return 0;
    const char *p = d->js + d->t[tok].start, *end = d->js + d->t[tok].end;
    uint64_t n = 0;
    if (p == end)
        return 0;
    for (; p < end; ++p) {
        if (*p < '0' || *p > '9' || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
            return 0;
        n = n * 10 + (unsigned)(*p - '0');
    }
    *value = n;
    return 1;
}
static uint64_t num(const mj_doc *d, int obj, const char *key) {
    uint64_t n = 0;
    uint_value(d, mj_get(d, obj, key), &n);
    return n;
}
static int eq(const mj_doc *d, int obj, const char *key, const char *value) {
    return mj_eq(d, mj_get(d, obj, key), value);
}
static int flag(const mj_doc *d, int obj, const char *key) {
    return mj_bool(d, mj_get(d, obj, key), 0);
}

/* Decode UTF-8 strings, including JSON surrogate pairs, without truncation. */
static char *string(const mj_doc *d, int tok, const char *fallback) {
    if (tok < 0 || d->t[tok].type != MJ_STR)
        return copy_text(fallback, strlen(fallback));
    const char *p = d->js + d->t[tok].start, *end = d->js + d->t[tok].end;
    char *s = malloc((size_t)(end - p) + 1), *out = s;
    if (!s)
        return NULL;
    while (p < end) {
        if (*p != '\\') {
            *out++ = *p++;
            continue;
        }
        ++p;
        char c = *p++;
        if (c != 'u') {
            const char *keys = "bfnrt", *v = strchr(keys, c);
            *out++ = v ? "\b\f\n\r\t"[v - keys] : c;
            continue;
        }
        unsigned cp = (unsigned)hex4(p);
        p += 4;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            cp = 0x10000 + (cp - 0xd800) * 1024 + (unsigned)hex4(p + 2) - 0xdc00;
            p += 6;
        }
        /* Embedded NUL cannot be represented in a C path/name. Keep its escape. */
        if (!cp) {
            memcpy(out, "\\u0000", 6);
            out += 6;
        } else if (cp < 0x80)
            *out++ = (char)cp;
        else if (cp < 0x800) {
            *out++ = (char)(0xc0 | (cp >> 6));
            *out++ = (char)(0x80 | (cp & 63));
        } else if (cp < 0x10000) {
            *out++ = (char)(0xe0 | (cp >> 12));
            *out++ = (char)(0x80 | ((cp >> 6) & 63));
            *out++ = (char)(0x80 | (cp & 63));
        } else {
            *out++ = (char)(0xf0 | (cp >> 18));
            *out++ = (char)(0x80 | ((cp >> 12) & 63));
            *out++ = (char)(0x80 | ((cp >> 6) & 63));
            *out++ = (char)(0x80 | (cp & 63));
        }
    }
    *out = 0;
    return s;
}
static int csv(FILE *f, const mj_doc *d, int obj, const char *key) {
    char *s = string(d, mj_get(d, obj, key), "");
    if (!s)
        return -1;
    int quote = strpbrk(s, ",\"\r\n") != NULL;
    if (quote)
        fputc('"', f);
    for (const char *p = s; *p; ++p) {
        if (*p == '"')
            fputc('"', f);
        fputc(*p, f);
    }
    if (quote)
        fputc('"', f);
    free(s);
    return ferror(f) ? -1 : 0;
}
static int next_line(FILE *f, char *line, char *error) {
    size_t n = 0;
    int ch;
    while ((ch = fgetc(f)) != EOF && ch != '\n') {
        if (!ch || n == MGS_LINE_MAX)
            return fail(error, "record contains NUL or exceeds 256 KiB");
        line[n++] = (char)ch;
    }
    if (ferror(f))
        return fail(error, "cannot read recording");
    if (n && line[n - 1] == '\r')
        --n;
    line[n] = 0;
    return n || ch != EOF ? 1 : 0;
}
mgs_reader *mgs_read_open(const char *path, char *error) {
    char file[PATH_CAP];
    if (is_dir(path)) {
        if (!join(file, path, "stream.ndjson")) {
            fail(error, "path too long");
            return NULL;
        }
        path = file;
    }
    mgs_reader *r = calloc(1, sizeof *r);
    if (r) {
        r->line = malloc(MGS_LINE_MAX + 1);
        r->doc = malloc(sizeof *r->doc);
        r->file = open_file(path, "rb");
    }
    if (!r || !r->line || !r->doc || !r->file) {
        fail(error, "cannot open recording");
        mgs_read_close(r);
        return NULL;
    }
    return r;
}
int mgs_read_next(mgs_reader *r, const char **line, uint64_t *t_ns, char *error) {
    int code;
    while ((code = next_line(r->file, r->line, error)) > 0) {
        ++r->number;
        const char *p = r->line;
        while (isspace((unsigned char)*p))
            ++p;
        if (!*p)
            continue;
        if (parse(r->doc, r->line, 1, error)) {
            char reason[MGS_ERROR_MAX];
            snprintf(reason, sizeof reason, "%s", error);
            snprintf(error, MGS_ERROR_MAX, "stream line %u: %.200s", r->number, reason);
            return -1;
        }
        *line = r->line;
        if (t_ns)
            *t_ns = num(&r->doc->d, 0, "t_ns");
        return 1;
    }
    return code;
}
void mgs_read_close(mgs_reader *r) {
    if (r) {
        if (r->file)
            fclose(r->file);
        free(r->line);
        free(r->doc);
        free(r);
    }
}
uint64_t mgs_replay_delay(uint64_t previous, uint64_t current, double speed) {
    if (!previous || current <= previous || !(speed > 0 && speed <= DBL_MAX))
        return 0;
    double ms = (double)(current - previous) / 1000000.0 / speed;
    return (uint64_t)(ms > 2000 ? 2000 : ms);
}
static FILE *open_in(const char *dir, const char *name) {
    char path[PATH_CAP];
    return join(path, dir, name) ? open_file(path, "wb") : NULL;
}
mgs_recorder *mgs_record_open(const char *base, const char *name, const char *meta, char *error) {
    mgs_recorder *r = calloc(1, sizeof *r);
    char stamp[32], safe[128], leaf[180];
    size_t n = 0;
    if (!r || !(r->doc = malloc(sizeof *r->doc)))
        goto failed;
    if (parse(r->doc, meta, 0, error)) {
        mgs_record_close(r);
        return NULL;
    }
    if (mkdir_private(base) != 0 && !is_dir(base))
        goto failed;
    for (; *name && n < sizeof safe - 1; ++name) {
        unsigned char c = (unsigned char)*name;
        safe[n++] = (c < 128 && (isalnum(c) || c == '-' || c == '_')) ? (char)c : '-';
    }
    if (!n)
        safe[n++] = 's';
    safe[n] = 0;
    mgs_stamp((uint64_t)time(NULL), stamp);
    int made = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        if (!i)
            snprintf(leaf, sizeof leaf, "%s-%s", stamp, safe);
        else
            snprintf(leaf, sizeof leaf, "%s-%s-%d-%u", stamp, safe, (int)process_id(), i);
        if (!join(r->dir, base, leaf))
            goto failed;
        if (mkdir_private(r->dir) == 0) {
            made = 1;
            break;
        }
        if (errno != EEXIST)
            goto failed;
    }
    if (!made)
        goto failed;
    FILE *f = open_in(r->dir, "meta.json");
    if (!f)
        goto failed;
    int bad = fputs(meta, f) == EOF;
    if (fclose(f))
        bad = 1;
    if (bad)
        goto failed;
    r->stream = open_in(r->dir, "stream.ndjson");
    r->system = open_in(r->dir, "system.csv");
    r->processes = open_in(r->dir, "processes.csv");
    if (!r->stream || !r->system || !r->processes)
        goto failed;
    fputs("t_ns,seq,total_bytes,free_bytes,level,dry_run,tier_normal,tier_background,memgov_cpu_ns,"
          "memgov_private_bytes\n",
          r->system);
    fputs("t_ns,seq,pid,name,class,private_bytes,cap_bytes,tier,leak,protected\n", r->processes);
    if (fflush(r->system) || fflush(r->processes))
        goto failed;
    return r;
failed:
    fail(error, "cannot create session (parent must exist and be writable)");
    mgs_record_close(r);
    return NULL;
}
const char *mgs_record_dir(const mgs_recorder *r) {
    return r->dir;
}
int mgs_record_write(mgs_recorder *r, const char *line, char *error) {
    if (r->failed || r->finished)
        return fail(error, "recording is closed or failed");
    if (parse(r->doc, line, 1, error)) {
        r->failed = 1;
        return -1;
    }
    mj_doc *d = &r->doc->d;
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        --n;
    if (fwrite(line, 1, n, r->stream) != n || fputc('\n', r->stream) == EOF || fflush(r->stream))
        goto failed;
    ++r->records;
    uint64_t t = num(d, 0, "t_ns"), seq = num(d, 0, "seq");
    if (t) {
        if (!r->first)
            r->first = t;
        if (t > r->last)
            r->last = t;
    }
    if (eq(d, 0, "type", "decision"))
        ++r->decisions;
    if (!eq(d, 0, "type", "sample"))
        return 0;
    ++r->samples;
    int tiers = mj_get(d, 0, "tiers"), mg = mj_get(d, 0, "memgov");
    FILE *f = r->system;
    fprintf(f, "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",", t, seq, num(d, 0, "total"),
            num(d, 0, "free"));
    if (csv(f, d, 0, "level"))
        goto failed;
    fprintf(f, ",%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", flag(d, 0, "dry_run"),
            num(d, tiers, "normal"), num(d, tiers, "background"), num(d, mg, "cpu_ns"),
            num(d, mg, "private"));
    int arr = mj_get(d, 0, "procs");
    f = r->processes;
    for (int p = arr + 1, i = 0; i < mj_len(d, arr); ++i, p = mj_skip(d, p)) {
        fprintf(f, "%" PRIu64 ",%" PRIu64 ",%lld,", t, seq, mj_int(d, mj_get(d, p, "pid"), 0));
        if (csv(f, d, p, "name"))
            goto failed;
        fputc(',', f);
        if (csv(f, d, p, "class"))
            goto failed;
        fprintf(f, ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%lld,%lld\n", num(d, p, "private"),
                num(d, p, "cap"), num(d, p, "tier"), mj_int(d, mj_get(d, p, "leak"), 0),
                mj_int(d, mj_get(d, p, "protected"), 0));
    }
    /* Flush each sample: a stopped/crashed recorder still leaves usable CSVs. */
    if (fflush(r->system) || fflush(r->processes))
        goto failed;
    return 0;
failed:
    r->failed = 1;
    return fail(error, "cannot write session files");
}
int mgs_record_finish(mgs_recorder *r, const char *extra, char *error) {
    if (r->failed || r->finished)
        return fail(error, "recording is closed or failed");
    if (parse(r->doc, extra, 0, error))
        return -1;
    if (fflush(r->stream) || fflush(r->system) || fflush(r->processes))
        return fail(error, "cannot flush session files");
    FILE *f = open_in(r->dir, "summary.json");
    if (!f)
        return fail(error, "cannot write summary");
    char stamp[32];
    mgs_stamp((uint64_t)time(NULL), stamp);
    int bad = fprintf(f,
                      "{\"records\":%" PRIu64 ",\"samples\":%" PRIu64 ",\"decisions\":%" PRIu64
                      ",\"first_t_ns\":%" PRIu64 ",\"last_t_ns\":%" PRIu64
                      ",\"duration_ns\":%" PRIu64 ",\"ended_utc\":\"%s\",\"extra\":%s}\n",
                      r->records, r->samples, r->decisions, r->first, r->last,
                      r->last >= r->first ? r->last - r->first : 0, stamp, extra) < 0;
    if (fclose(f))
        bad = 1;
    r->finished = 1;
    return bad ? fail(error, "cannot finish summary") : 0;
}
void mgs_record_close(mgs_recorder *r) {
    if (!r)
        return;
    if (r->stream)
        fclose(r->stream);
    if (r->system)
        fclose(r->system);
    if (r->processes)
        fclose(r->processes);
    free(r->doc);
    free(r);
}

/* Each ring has a byte limit as well as a count limit. Long sessions cannot
 * grow the viewer's memory indefinitely; recording to disk is independent. */
typedef struct {
    char **lines;
    size_t cap, head, count, bytes, budget;
    uint64_t base;
} ring;
struct mgs_store {
    ring records, samples;
    char *hello, *start;
    uint64_t time;
    document *doc;
};
static void ring_drop(ring *r) {
    char *p = r->lines[r->head];
    r->bytes -= strlen(p) + 1;
    free(p);
    r->head = (r->head + 1) % r->cap;
    --r->count;
    ++r->base;
}
static void ring_push(ring *r, char *p) {
    size_t n = strlen(p) + 1;
    while (r->count && (r->count == r->cap || r->bytes + n > r->budget))
        ring_drop(r);
    r->lines[(r->head + r->count++) % r->cap] = p;
    r->bytes += n;
}
mgs_store *mgs_store_new(void) {
    mgs_store *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->records.cap = 200000;
    s->records.budget = 16 * 1024 * 1024;
    s->samples.cap = 360;
    s->samples.budget = 8 * 1024 * 1024;
    s->records.lines = calloc(s->records.cap, sizeof(char *));
    s->samples.lines = calloc(s->samples.cap, sizeof(char *));
    s->doc = malloc(sizeof *s->doc);
    if (!s->records.lines || !s->samples.lines || !s->doc) {
        mgs_store_free(s);
        return NULL;
    }
    return s;
}
void mgs_store_free(mgs_store *s) {
    if (!s)
        return;
    while (s->records.count)
        ring_drop(&s->records);
    while (s->samples.count)
        ring_drop(&s->samples);
    free(s->records.lines);
    free(s->samples.lines);
    free(s->hello);
    free(s->start);
    free(s->doc);
    free(s);
}
int mgs_store_push(mgs_store *s, const char *line, char *error) {
    if (parse(s->doc, line, 1, error))
        return -1;
    mj_doc *d = &s->doc->d;
    size_t n = strlen(line);
    while (n && isspace((unsigned char)line[n - 1]))
        --n;
    int sample = eq(d, 0, "type", "sample"), hello = eq(d, 0, "type", "hello"),
        start = eq(d, 0, "type", "event") && eq(d, 0, "kind", "start");
    char *raw = copy_text(line, n), *extra = (sample || hello || start) ? copy_text(line, n) : NULL;
    if (!raw || ((sample || hello || start) && !extra)) {
        free(raw);
        free(extra);
        return fail(error, "out of memory");
    }
    ring_push(&s->records, raw);
    if (sample) {
        ring_push(&s->samples, extra);
        s->time = num(d, 0, "t_ns");
    } else if (hello) {
        free(s->hello);
        s->hello = extra;
    } else if (start) {
        free(s->start);
        s->start = extra;
    }
    return 0;
}
uint64_t mgs_store_base(const mgs_store *s) {
    return s->records.base;
}
uint64_t mgs_store_end(const mgs_store *s) {
    return s->records.base + s->records.count;
}
const char *mgs_store_at(const mgs_store *s, uint64_t i) {
    return i < s->records.base || i >= mgs_store_end(s)
               ? NULL
               : s->records
                     .lines[(s->records.head + (size_t)(i - s->records.base)) % s->records.cap];
}
size_t mgs_store_samples(const mgs_store *s) {
    return s->samples.count;
}
const char *mgs_store_sample(const mgs_store *s, size_t i) {
    return i >= s->samples.count ? NULL : s->samples.lines[(s->samples.head + i) % s->samples.cap];
}
const char *mgs_store_hello(const mgs_store *s) {
    return s->hello;
}
const char *mgs_store_start(const mgs_store *s) {
    return s->start;
}
uint64_t mgs_store_time(const mgs_store *s) {
    return s->time;
}

/* Reports retain numbers, not every JSON document. Percentiles use exact
 * nearest ranks. Bounds fail explicitly instead of silently dropping evidence. */
typedef struct {
    uint64_t *v;
    size_t n, cap;
} numbers;
typedef struct {
    char *key;
    uint64_t value;
} entry;
typedef struct {
    entry *v;
    size_t n, cap;
} counter_map;
typedef struct {
    uint64_t t, free;
} reading;
typedef struct {
    uint64_t t, horizon, predicted;
} prediction;
typedef struct {
    numbers latency, reaction, free_latency, opt_us;
    counter_map counts, peaks, held, fails, cap_process, cap_class, cap_source, planners;
    reading *samples;
    size_t n, capacity;
    prediction *predictions;
    size_t np, pc;
    uint64_t first, last, min_free, total, noncritical, mg_private, interval, low, critical, gaps;
    uint64_t pid, cpu_first, cpu_last, cpu_sum, lifetimes, leaker_seen, freeze_t;
    uint64_t named_peaks[3];
    int cpu_valid, have_pid, dry, mode, last_level, have_leaker, have_freeze, have_total,
        have_hello;
    char *cluster, *platform_event, *platform_hello;
} report;
static int grow(void **p, size_t *cap, size_t count, size_t width) {
    if (count < *cap)
        return 1;
    if (count >= METRIC_MAX)
        return 0;
    size_t next = *cap ? *cap * 2 : 32;
    if (next > METRIC_MAX)
        next = METRIC_MAX;
    void *q = realloc(*p, next * width);
    if (!q)
        return 0;
    *p = q;
    *cap = next;
    return 1;
}
static int append(numbers *v, uint64_t n) {
    if (!grow((void **)&v->v, &v->cap, v->n, sizeof *v->v))
        return 0;
    v->v[v->n++] = n;
    return 1;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}
static void sort(numbers *v) {
    if (v->n)
        qsort(v->v, v->n, sizeof *v->v, cmp_u64);
}
static uint64_t percentile(const numbers *v, unsigned percent) {
    return v->v[(v->n * percent + 99) / 100 - 1];
}
static uint64_t get_count(const counter_map *m, const char *key) {
    for (size_t i = 0; i < m->n; ++i)
        if (!strcmp(m->v[i].key, key))
            return m->v[i].value;
    return 0;
}
static int put(counter_map *m, const char *key, uint64_t value, int add) {
    for (size_t i = 0; i < m->n; ++i)
        if (!strcmp(m->v[i].key, key)) {
            if (add) {
                if (UINT64_MAX - m->v[i].value < value)
                    return 0;
                m->v[i].value += value;
            } else if (value > m->v[i].value)
                m->v[i].value = value;
            return 1;
        }
    if (!grow((void **)&m->v, &m->cap, m->n, sizeof *m->v))
        return 0;
    char *name = copy_text(key, strlen(key));
    if (!name)
        return 0;
    m->v[m->n++] = (entry){name, value};
    return 1;
}
static void map_free(counter_map *m) {
    for (size_t i = 0; i < m->n; ++i)
        free(m->v[i].key);
    free(m->v);
}
static char *raw_copy(const mj_doc *d, int tok) {
    const char *p;
    int n;
    return mj_raw(d, tok, &p, &n) ? copy_text(p, (size_t)n) : copy_text("null", 4);
}
static int retain(char **dest, const mj_doc *d, int tok) {
    char *p = raw_copy(d, tok);
    if (!p)
        return 0;
    free(*dest);
    *dest = p;
    return 1;
}
static int account_cpu(report *r) {
    if (r->cpu_last < r->cpu_first || UINT64_MAX - r->cpu_sum < r->cpu_last - r->cpu_first)
        return 0;
    r->cpu_sum += r->cpu_last - r->cpu_first;
    return 1;
}
static int sample_report(report *r, const mj_doc *d, char *error) {
    uint64_t t, free_bytes;
    int level = eq(d, 0, "level", "ok")         ? 0
                : eq(d, 0, "level", "low")      ? 1
                : eq(d, 0, "level", "critical") ? 2
                                                : -1;
    if (!uint_value(d, mj_get(d, 0, "t_ns"), &t) ||
        !uint_value(d, mj_get(d, 0, "free"), &free_bytes) || level < 0)
        return fail(error, "system sample has invalid time, free memory or pressure level");
    if (r->n && t < r->last)
        return fail(error, "system sample time went backwards");
    if (!grow((void **)&r->samples, &r->capacity, r->n, sizeof *r->samples))
        return fail(error, "too many samples or out of memory");
    r->samples[r->n] = (reading){t, free_bytes};
    if (!r->n)
        r->first = t;
    else {
        uint64_t dt = t - r->last;
        if (r->interval && r->interval <= UINT64_MAX / 3 && dt > r->interval * 3)
            r->gaps += dt;
        else if (r->last_level == 1)
            r->low += dt;
        else if (r->last_level == 2)
            r->critical += dt;
    }
    int mode = mj_bool(d, mj_get(d, 0, "dry_run"), -1);
    if (!r->n)
        r->mode = mode;
    else if (r->mode != mode)
        r->mode = -1;
    if (mode == 1)
        r->dry = 1;
    ++r->n;
    r->last = t;
    r->last_level = level;
    if (free_bytes < r->min_free)
        r->min_free = free_bytes;
    uint64_t total;
    if (uint_value(d, mj_get(d, 0, "total"), &total)) {
        r->have_total = 1;
        if (total > r->total)
            r->total = total;
    }
    int mg = mj_get(d, 0, "memgov");
    uint64_t pid, cpu, priv = num(d, mg, "private");
    if (priv > r->mg_private)
        r->mg_private = priv;
    if (r->cpu_valid) {
        if (!uint_value(d, mj_get(d, mg, "pid"), &pid) ||
            !uint_value(d, mj_get(d, mg, "cpu_ns"), &cpu))
            r->cpu_valid = 0;
        else {
            if (!r->have_pid || r->pid != pid) {
                if (r->have_pid && !account_cpu(r))
                    r->cpu_valid = 0;
                r->have_pid = 1;
                r->pid = pid;
                r->cpu_first = cpu;
                ++r->lifetimes;
            }
            r->cpu_last = cpu;
        }
    }
    uint64_t nc = 0;
    int arr = mj_get(d, 0, "procs");
    for (int p = arr + 1, i = 0; i < mj_len(d, arr); ++i, p = mj_skip(d, p)) {
        priv = num(d, p, "private");
        const char *names[] = {"media-indexer", "ota-update", "nav-cache"};
        for (unsigned k = 0; k < 3; ++k)
            if (eq(d, p, "name", names[k]) && priv > r->named_peaks[k])
                r->named_peaks[k] = priv;
        if (mj_int(d, mj_get(d, p, "protected"), 0) != 0)
            continue;
        if (eq(d, p, "class", "normal") || eq(d, p, "class", "background")) {
            if (UINT64_MAX - nc < priv)
                return fail(error, "process memory sum overflow");
            nc += priv;
        }
        if (!eq(d, p, "class", "unmanaged") && uint_value(d, mj_get(d, p, "private"), &priv)) {
            char *name = string(d, mj_get(d, p, "name"), "?");
            int ok = name && put(&r->peaks, name, priv, 0);
            free(name);
            if (!ok)
                return fail(error, "too many process names or out of memory");
        }
    }
    if (nc > r->noncritical)
        r->noncritical = nc;
    return 0;
}
static int ingest_report(report *r, const mj_doc *d, char *error) {
#define COUNT(key, n)                                                                              \
    do {                                                                                           \
        if (!put(&r->counts, key, n, 1))                                                           \
            goto memory;                                                                           \
    } while (0)
    if (eq(d, 0, "type", "sample"))
        return sample_report(r, d, error);
    if (eq(d, 0, "type", "hello")) {
        if (!r->have_hello) {
            r->have_hello = 1;
            uint64_t ms = num(d, 0, "interval_ms");
            if (ms <= UINT64_MAX / 1000000)
                r->interval = ms * 1000000;
        }
        int p = mj_get(d, 0, "platform");
        if (p >= 0 && d->t[p].type == MJ_OBJ && !retain(&r->platform_hello, d, p))
            goto memory;
    }
    if (eq(d, 0, "type", "decision")) {
        COUNT("decisions", 1);
        if (flag(d, 0, "applied"))
            COUNT("decisions_applied", 1);
        if (flag(d, 0, "rejected"))
            COUNT("decisions_refused", 1);
        const char *actions[] = {"tier", "cap", "uncap", "terminate", "level", "class_tier"};
        const char *keys[] = {"tier_assignments", "caps",          "uncaps",
                              "terminations",     "level_changes", "tier_changes_by_request"};
        for (unsigned i = 0; i < 6; ++i)
            if (eq(d, 0, "action", actions[i]))
                COUNT(keys[i], 1);
        int latency = mj_get(d, 0, "latency_ns");
        uint64_t n = num(d, 0, "latency_ns");
        if (!eq(d, 0, "trigger", "request") && latency >= 0 && !append(&r->latency, n))
            goto memory;
        if (eq(d, 0, "trigger", "free_trigger") && !append(&r->free_latency, n))
            goto memory;
        if ((eq(d, 0, "trigger", "free_trigger") || eq(d, 0, "trigger", "growth_trigger")) &&
            uint_value(d, latency, &n) && !append(&r->reaction, n))
            goto memory;
        if (!r->have_freeze && eq(d, 0, "name", "media-indexer") && eq(d, 0, "action", "cap")) {
            r->freeze_t = num(d, 0, "t_ns");
            r->have_freeze = 1;
        }
        if (eq(d, 0, "action", "cap") && (flag(d, 0, "applied") || flag(d, 0, "dry_run")) &&
            !flag(d, 0, "rejected")) {
            counter_map *maps[] = {&r->cap_process, &r->cap_class, &r->cap_source};
            const char *fields[] = {"name", "class", "source"};
            for (unsigned i = 0; i < 3; ++i) {
                char *key = string(d, mj_get(d, 0, fields[i]), "?");
                int ok = key && put(maps[i], key, 1, 1);
                free(key);
                if (!ok)
                    goto memory;
            }
        }
    }
    if (eq(d, 0, "type", "control")) {
        if (eq(d, 0, "event", "fallback"))
            COUNT("control_fallbacks", 1);
        if (eq(d, 0, "event", "recovered"))
            COUNT("control_recoveries", 1);
    }
    if (eq(d, 0, "type", "event")) {
        if (eq(d, 0, "kind", "platform") &&
            !retain(&r->platform_event, d, mj_get(d, 0, "platform")))
            goto memory;
        if (eq(d, 0, "kind", "fallback"))
            COUNT("lease_fallbacks", 1);
        if (eq(d, 0, "kind", "start") && mj_get(d, 0, "restart_note") >= 0)
            COUNT("memgov_restarts", 1);
        if (eq(d, 0, "kind", "stale_limits_cleared"))
            COUNT("stale_limits_cleared", num(d, 0, "cleared"));
        if (eq(d, 0, "name", "media-indexer")) {
            uint64_t t = num(d, 0, "t_ns");
            if (!r->have_leaker || t < r->leaker_seen)
                r->leaker_seen = t;
            r->have_leaker = 1;
        }
        if (eq(d, 0, "kind", "report")) {
            int items = mj_get(d, 0, "items"), name_tok = mj_get(d, 0, "subscriber");
            if (name_tok < 0 || d->t[name_tok].type != MJ_STR)
                name_tok = mj_get(d, 0, "name");
            char *name = string(d, name_tok, "?");
            if (!name)
                goto memory;
            uint64_t value;
            int ok = 1;
            if (uint_value(d, mj_get(d, items, "held_bytes"), &value))
                ok = put(&r->held, name, value, 0);
            if (uint_value(d, mj_get(d, items, "fails"), &value) ||
                uint_value(d, mj_get(d, items, "alloc_fail"), &value))
                ok = put(&r->fails, name, value, 0) && ok;
            free(name);
            if (!ok)
                goto memory;
            if ((eq(d, 0, "subscriber", "cluster") || eq(d, 0, "name", "cluster")) &&
                !retain(&r->cluster, d, items))
                goto memory;
        }
    }
    if (eq(d, 0, "kind", "report")) {
        int items = mj_get(d, 0, "items");
        if (eq(d, 0, "subscriber", "nav-cache")) {
            COUNT("nav_cache_released_bytes", num(d, 0, "released"));
            if (!put(&r->counts, "nav_cache_drops", num(d, items, "drops"), 0))
                goto memory;
        }
        if (eq(d, 0, "subscriber", "ota-update") &&
            !put(&r->counts, "ota_update_failed_allocations", num(d, items, "fails"), 0))
            goto memory;
        if (eq(d, 0, "subscriber", "media-indexer") &&
            !put(&r->counts, "media_indexer_failed_allocations", num(d, items, "fails"), 0))
            goto memory;
    }
    if (eq(d, 0, "type", "optimizer")) {
        COUNT("optimizer_cycles", 1);
        if (!append(&r->opt_us, num(d, 0, "elapsed_us")))
            goto memory;
        char *planner = string(d, mj_get(d, 0, "planner"), "grid");
        int ok = planner && put(&r->planners, planner, 1, 1);
        free(planner);
        if (!ok)
            goto memory;
        int props = mj_get(d, 0, "proposals"), sent = 0;
        COUNT("optimizer_proposals", (uint64_t)mj_len(d, props));
        for (int p = props + 1, i = 0; i < mj_len(d, props); ++i, p = mj_skip(d, p))
            if (eq(d, p, "verdict", "sent")) {
                sent = 1;
                COUNT("optimizer_sent", 1);
            }
        int pred = mj_get(d, mj_get(d, 0, "predicted"), sent ? "best" : "current");
        uint64_t value;
        if (uint_value(d, mj_get(d, pred, "min_free"), &value)) {
            uint64_t h = 30;
            uint_value(d, mj_get(d, 0, "horizon_s"), &h);
            if (h <= UINT64_MAX / 1000000000) {
                if (!grow((void **)&r->predictions, &r->pc, r->np, sizeof *r->predictions))
                    goto memory;
                r->predictions[r->np++] = (prediction){num(d, 0, "t_ns"), h * 1000000000, value};
            }
        }
    }
    return 0;
memory:
    return fail(error, "report metric limit exceeded, overflow or out of memory");
#undef COUNT
}
static void json_string(mw_buf *w, const char *s) {
    mw(w, "\"");
    for (; s && *s; ++s) {
        unsigned c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            mw(w, "\\%c", c);
        else if (c < 32)
            mw(w, "\\u%04x", c);
        else
            mw(w, "%c", c);
    }
    mw(w, "\"");
}
static void field(mw_buf *w, const char *key) {
    mw(w, ",");
    json_string(w, key);
    mw(w, ":");
}
static void value(mw_buf *w, const char *key, uint64_t n) {
    field(w, key);
    mw(w, "%" PRIu64, n);
}
static void optional(mw_buf *w, const char *key, uint64_t n, int have) {
    field(w, key);
    if (have)
        mw(w, "%" PRIu64, n);
    else
        mw(w, "null");
}
static void raw(mw_buf *w, const mj_doc *d, int tok) {
    const char *p;
    int n;
    if (mj_raw(d, tok, &p, &n))
        mw_raw(w, p, (size_t)n);
    else
        mw(w, "null");
}
static void json_map(mw_buf *w, const char *key, const counter_map *m) {
    field(w, key);
    mw(w, "{");
    for (size_t i = 0; i < m->n; ++i) {
        if (i)
            mw(w, ",");
        json_string(w, m->v[i].key);
        mw(w, ":%" PRIu64, m->v[i].value);
    }
    mw(w, "}");
}
static void percentiles(mw_buf *w, numbers *v, const char *a, const char *b, const char *c) {
    sort(v);
    optional(w, a, v->n ? percentile(v, 50) : 0, v->n != 0);
    if (b)
        optional(w, b, v->n ? percentile(v, 99) : 0, v->n != 0);
    if (c)
        optional(w, c, v->n ? v->v[v->n - 1] : 0, v->n != 0);
}
static char *small_file(const char *path) {
    FILE *f = open_file(path, "rb");
    if (!f)
        return NULL;
    char *s = malloc(MGS_LINE_MAX + 1);
    if (!s) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(s, 1, MGS_LINE_MAX, f);
    int bad = ferror(f) || fgetc(f) != EOF;
    fclose(f);
    if (bad || memchr(s, 0, n)) {
        free(s);
        return NULL;
    }
    s[n] = 0;
    return s;
}
static void platform_json(mw_buf *w, report *r, const char *path, document *doc) {
    char file[PATH_CAP], ignored[MGS_ERROR_MAX], *meta = NULL;
    if (is_dir(path) && join(file, path, "meta.json"))
        meta = small_file(file);
    char *profile = NULL, *platform = NULL;
    if (meta && !parse(doc, meta, 0, ignored)) {
        profile = string(&doc->d, mj_get(&doc->d, 0, "target_profile"), "not recorded");
        int p = mj_get(&doc->d, 0, "platform");
        if (p >= 0 && doc->d.t[p].type == MJ_OBJ)
            platform = raw_copy(&doc->d, p);
    }
    field(w, "target_profile");
    json_string(w, profile ? profile : "not recorded");
    free(profile);
    free(meta);
    const char *p = r->platform_event   ? r->platform_event
                    : r->platform_hello ? r->platform_hello
                                        : platform;
    field(w, "platform");
    if (!p || parse(doc, p, 0, ignored))
        mw(w, "{\"detected\":\"not recorded\"}");
    else {
        mj_doc *d = &doc->d;
        char *detected = string(d, mj_get(d, 0, "detected"), "unknown");
        mw(w, "{\"detected\":");
        json_string(w, detected ? detected : "unknown");
        free(detected);
        field(w, "reasons");
        raw(w, d, mj_get(d, 0, "reasons"));
        int arr = mj_get(d, 0, "indicators");
        field(w, "indicators");
        if (arr < 0 || d->t[arr].type != MJ_ARR)
            mw(w, "null");
        else {
            mw(w, "[");
            int count = 0;
            for (int i = 0, t = arr + 1; i < mj_len(d, arr); ++i, t = mj_skip(d, t)) {
                int v = mj_get(d, t, "text");
                if (v >= 0 && d->t[v].type == MJ_STR) {
                    if (count++)
                        mw(w, ",");
                    raw(w, d, v);
                }
            }
            mw(w, "]");
        }
        int evidence = mj_get(d, 0, "evidence");
        field(w, "cpu");
        raw(w, d, mj_get(d, mj_get(d, evidence, "cpuid"), "brand"));
        field(w, "cpus");
        raw(w, d, mj_get(d, mj_get(d, evidence, "syspage"), "cpus"));
        mw(w, "}");
    }
    free(platform);
}
typedef struct {
    uint64_t n[4], span;
    int have[4], have_span, from_log, prealloc;
} cluster_counts;
static int cluster_log(const char *path, const char *stream, cluster_counts *c, document *doc,
                       char *error) {
    const char *keys[] = {"frames", "missed", "alloc_fail", "late"};
    if (stream && !parse(doc, stream, 0, error))
        for (unsigned i = 0; i < 4; ++i)
            c->have[i] = uint_value(&doc->d, mj_get(&doc->d, 0, keys[i]), &c->n[i]);
    if (!is_dir(path))
        return 0;
    char file[PATH_CAP];
    if (!join(file, path, "cluster.log"))
        return fail(error, "path too long");
    FILE *f = open_file(file, "rb");
    if (!f)
        return errno == ENOENT ? 0 : fail(error, "cannot read cluster.log");
    char *line = malloc(MGS_LINE_MAX + 1), *last = NULL;
    int code = 0;
    uint64_t first = 0, last_t = 0;
    int have_time = 0;
    if (!line) {
        fclose(f);
        return fail(error, "out of memory");
    }
    while ((code = next_line(f, line, error)) > 0) {
        if (strstr(line, "preallocated FAILED"))
            c->prealloc = 1;
        if (!strncmp(line, "@@C t_ns=", 9)) {
            char *end;
            errno = 0;
            uint64_t t = strtoull(line + 9, &end, 10);
            if (!errno && end != line + 9 && (!*end || isspace((unsigned char)*end))) {
                if (!have_time)
                    first = t;
                have_time = 1;
                last_t = t;
            }
        }
        const char *p = line;
        while (isspace((unsigned char)*p))
            ++p;
        if (*p) {
            free(last);
            last = copy_text(line, strlen(line));
            if (!last) {
                code = -1;
                break;
            }
        }
    }
    free(line);
    fclose(f);
    if (code < 0) {
        free(last);
        return fail(error, "cannot read cluster counters");
    }
    if (!last || strncmp(last, "cluster: done ", 14)) {
        free(last);
        return fail(error, "cluster.log is missing its terminal counters");
    }
    uint64_t n[4] = {0};
    int found[4] = {0};
    for (char *p = last + 14; *p;) {
        while (isspace((unsigned char)*p))
            ++p;
        if (!*p)
            break;
        char *end = p;
        while (*end && !isspace((unsigned char)*end))
            ++end;
        char save = *end;
        *end = 0;
        for (unsigned i = 0; i < 4; ++i)
            if (!found[i] && !strncmp(p, keys[i], strlen(keys[i])) && p[strlen(keys[i])] == '=') {
                char *v = p + strlen(keys[i]) + 1, *tail;
                errno = 0;
                n[i] = strtoull(v, &tail, 10);
                found[i] = *v >= '0' && *v <= '9' && !*tail && !errno;
            }
        *end = save;
        p = end;
    }
    free(last);
    for (unsigned i = 0; i < 4; ++i)
        if (!found[i] || (c->have[i] && c->n[i] > n[i]))
            return fail(error, "invalid or backwards cluster terminal counters");
    if (!n[0] || UINT64_MAX - n[2] < n[3] || n[2] + n[3] != n[1] || n[1] > n[0] ||
        (c->have[0] && c->have[1] && n[1] - c->n[1] > n[0] - c->n[0]) ||
        (have_time && last_t < first))
        return fail(error, "inconsistent cluster terminal counters");
    memcpy(c->n, n, sizeof n);
    for (unsigned i = 0; i < 4; ++i)
        c->have[i] = 1;
    c->from_log = 1;
    c->have_span = have_time;
    c->span = last_t - first;
    return 0;
}
/* floor(n * 100000 / d), with no floating point or intermediate overflow. */
static int cpu_ratio(uint64_t n, uint64_t d, uint64_t *out) {
    if (!d || n / d > UINT64_MAX / 100000)
        return 0;
    uint64_t q = n / d, rem = n % d;
    for (int i = 0; i < 5; ++i) {
        uint64_t next = 0, digit = 0;
        for (int j = 0; j < 10; ++j) {
            if (next >= d - rem) {
                ++digit;
                next -= d - rem;
            } else
                next += rem;
        }
        if (q > (UINT64_MAX - digit) / 10)
            return 0;
        q = q * 10 + digit;
        rem = next;
    }
    *out = q;
    return 1;
}
char *mgs_report(const char *path, char *error) {
    mgs_reader *reader = mgs_read_open(path, error);
    if (!reader)
        return NULL;
    report r = {0};
    r.min_free = UINT64_MAX;
    r.cpu_valid = 1;
    const char *line;
    int code;
    char *json = NULL;
    numbers abs_error = {0}, signed_error = {0};
    while ((code = mgs_read_next(reader, &line, NULL, error)) > 0)
        if (ingest_report(&r, &reader->doc->d, error))
            goto done;
    if (code < 0)
        goto done;
    if (!r.n) {
        fail(error, "recording has no system samples");
        goto done;
    }
    if (r.cpu_valid && r.have_pid)
        r.cpu_valid = account_cpu(&r);
    for (size_t i = 0; i < r.np; ++i) {
        prediction p = r.predictions[i];
        if (!p.t || p.horizon > UINT64_MAX - p.t || p.t + p.horizon > r.last)
            continue;
        uint64_t actual = UINT64_MAX;
        int found = 0;
        /* Binary search the start, then visit only this forecast's window. */
        size_t lo = 0, hi = r.n;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (r.samples[mid].t <= p.t)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (size_t k = lo; k < r.n && r.samples[k].t <= p.t + p.horizon; ++k) {
            if (r.samples[k].free < actual)
                actual = r.samples[k].free;
            found = 1;
        }
        if (!found)
            continue;
        uint64_t magnitude = p.predicted >= actual ? p.predicted - actual : actual - p.predicted;
        if (magnitude > INT64_MAX || !append(&abs_error, magnitude) ||
            !append(&signed_error,
                    (uint64_t)(p.predicted >= actual ? (int64_t)magnitude : -(int64_t)magnitude))) {
            fail(error, "forecast range exceeded");
            goto done;
        }
    }
    cluster_counts cluster = {0};
    if (cluster_log(path, r.cluster, &cluster, reader->doc, error))
        goto done;
    json = malloc(MGS_LINE_MAX);
    if (!json) {
        fail(error, "out of memory");
        goto done;
    }
    mw_buf w;
    mw_init(&w, json, MGS_LINE_MAX);
    const char *name = path;
    for (const char *p = path; *p; ++p)
        if ((*p == '/' || *p == '\\') && p[1])
            name = p + 1;
    mw(&w, "{\"session\":");
    json_string(&w, name);
    platform_json(&w, &r, path, reader->doc);
    field(&w, "observed_dry_run");
    mw(&w, r.mode < 0 ? "null" : r.mode ? "true" : "false");
    field(&w, "memgov_mode");
    json_string(&w, r.dry ? "dry-run (observe only)" : "enforcing");
    value(&w, "duration_ns", r.last - r.first);
    value(&w, "samples", r.n);
    value(&w, "min_free_bytes", r.min_free);
    optional(&w, "total_bytes", r.total, r.have_total);
    optional(&w, "peak_used_bytes", r.total >= r.min_free ? r.total - r.min_free : 0, r.have_total);
    value(&w, "peak_noncritical_private_bytes", r.noncritical);
    optional(&w, "time_unobserved_ns", r.gaps, r.interval != 0);
    value(&w, "time_low_ns", r.low);
    value(&w, "time_critical_ns", r.critical);
    value(&w, "memgov_private_bytes_max", r.mg_private);
    optional(&w, "memgov_cpu_ns", r.cpu_sum, r.cpu_valid);
    uint64_t ratio = 0;
    int have_ratio = r.cpu_valid && cpu_ratio(r.cpu_sum, r.last - r.first, &ratio);
    optional(&w, "memgov_cpu_percent_x1000", ratio, have_ratio);
    value(&w, "memgov_lifetimes", r.lifetimes);
    optional(&w, "leak_frozen_after_ns",
             r.freeze_t >= r.leaker_seen ? r.freeze_t - r.leaker_seen : 0,
             r.have_freeze && r.have_leaker);
    value(&w, "peak_private_media_indexer", r.named_peaks[0]);
    value(&w, "peak_private_ota_update", r.named_peaks[1]);
    value(&w, "peak_private_nav_cache", r.named_peaks[2]);
    const char *counts[] = {"decisions",
                            "decisions_applied",
                            "decisions_refused",
                            "tier_assignments",
                            "caps",
                            "uncaps",
                            "terminations",
                            "level_changes",
                            "tier_changes_by_request",
                            "control_fallbacks",
                            "control_recoveries",
                            "lease_fallbacks",
                            "memgov_restarts",
                            "stale_limits_cleared",
                            "optimizer_cycles",
                            "optimizer_proposals",
                            "optimizer_sent",
                            "nav_cache_released_bytes",
                            "nav_cache_drops",
                            "ota_update_failed_allocations",
                            "media_indexer_failed_allocations"};
    for (unsigned i = 0; i < sizeof counts / sizeof *counts; ++i)
        value(&w, counts[i], get_count(&r.counts, counts[i]));
    percentiles(&w, &r.latency, "decision_latency_p50_ns", "decision_latency_p99_ns",
                "decision_latency_max_ns");
    percentiles(&w, &r.reaction, "reaction_latency_p50_ns", "reaction_latency_p99_ns",
                "reaction_latency_max_ns");
    sort(&r.free_latency);
    optional(&w, "free_trigger_latency_max_ns",
             r.free_latency.n ? r.free_latency.v[r.free_latency.n - 1] : 0, r.free_latency.n != 0);
    value(&w, "reaction_decisions", r.reaction.n);
    percentiles(&w, &r.opt_us, "optimizer_median_us", NULL, NULL);
    sort(&abs_error);
    if (signed_error.n)
        qsort(signed_error.v, signed_error.n, sizeof(uint64_t), cmp_i64);
    value(&w, "forecast_checks", abs_error.n);
    optional(&w, "forecast_abs_error_median_bytes", abs_error.n ? percentile(&abs_error, 50) : 0,
             abs_error.n != 0);
    optional(&w, "forecast_abs_error_p90_bytes", abs_error.n ? percentile(&abs_error, 90) : 0,
             abs_error.n != 0);
    field(&w, "forecast_bias_median_bytes");
    if (signed_error.n)
        mw(&w, "%" PRId64, (int64_t)signed_error.v[(signed_error.n - 1) / 2]);
    else
        mw(&w, "null");
    json_map(&w, "peak_private", &r.peaks);
    json_map(&w, "peak_reported_held", &r.held);
    json_map(&w, "failed_allocations", &r.fails);
    json_map(&w, "caps_by_process", &r.cap_process);
    json_map(&w, "caps_by_class", &r.cap_class);
    json_map(&w, "caps_by_source", &r.cap_source);
    json_map(&w, "planners", &r.planners);
    optional(&w, "cluster_frames", cluster.n[0], cluster.have[0]);
    optional(&w, "cluster_frames_lost_to_memory", cluster.n[2], cluster.have[2]);
    optional(&w, "cluster_frames_late", cluster.n[3], cluster.have[3]);
    int have_on = cluster.have[0] && cluster.have[2] && cluster.have[3] &&
                  cluster.n[0] >= cluster.n[2] && cluster.n[0] - cluster.n[2] >= cluster.n[3];
    uint64_t on = have_on ? cluster.n[0] - cluster.n[2] - cluster.n[3] : 0;
    optional(&w, "cluster_frames_on_time", on, have_on);
    field(&w, "cluster_on_time_percent");
    if (have_on && cluster.n[0])
        mw(&w, "%.17g", 100.0 * (double)on / (double)cluster.n[0]);
    else
        mw(&w, "null");
    field(&w, "cluster_counter_source");
    json_string(&w, cluster.from_log ? "cluster.log" : "stream");
    uint64_t streamed = 0;
    int have_stream = r.cluster && !parse(reader->doc, r.cluster, 0, error) &&
                      uint_value(&reader->doc->d, mj_get(&reader->doc->d, 0, "frames"), &streamed);
    optional(&w, "cluster_stream_frames", streamed, have_stream);
    optional(&w, "cluster_report_span_ns", cluster.span, cluster.have_span);
    value(&w, "cluster_prealloc_failed", (uint64_t)cluster.prealloc);
    mw(&w, "}");
    if (w.overflow) {
        free(json);
        json = NULL;
        fail(error, "report output exceeds 256 KiB");
    }
done:
    free(r.samples);
    free(r.predictions);
    free(r.cluster);
    free(r.platform_event);
    free(r.platform_hello);
    free(r.latency.v);
    free(r.reaction.v);
    free(r.free_latency.v);
    free(r.opt_us.v);
    free(abs_error.v);
    free(signed_error.v);
    counter_map *maps[] = {&r.counts,      &r.peaks,     &r.held,       &r.fails,
                           &r.cap_process, &r.cap_class, &r.cap_source, &r.planners};
    for (unsigned i = 0; i < sizeof maps / sizeof *maps; ++i)
        map_free(maps[i]);
    mgs_read_close(reader);
    return json;
}
