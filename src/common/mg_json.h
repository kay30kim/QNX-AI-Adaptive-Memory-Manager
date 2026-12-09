/*
 * mg_json.h - a small, bounded JSON reader and writer (portable C99, no allocation).
 *
 * Reader: tokenizes one document into a caller-supplied token array (jsmn style). Tokens are in
 * document order; an object's tokens are key, value, key, value... Every lookup is linear and
 * bounded by the token count. Strings are not unescaped until mj_str() copies one out.
 * Writer: an snprintf-based buffer that stops cleanly when full (overflow flag).
 *
 * Used by memgov-agent and memgov-supervisor for the controller protocol (docs/protocol.md), where
 * every message is one line of JSON from a peer that is authenticated but still not trusted.
 */
#ifndef MG_JSON_H
#define MG_JSON_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MJ_OBJ = 1, MJ_ARR, MJ_STR, MJ_PRIM };

typedef struct { int type, start, end, size, parent; } mj_tok;
typedef struct { const char *js; const mj_tok *t; int n; } mj_doc;

/* Parses js[0..len). Returns the token count (>= 1) or -1 (malformed, too deep, too many tokens).
 * Strict about structure: an object is key ':' value pairs separated by ','; an array is values
 * separated by ','; one value at the top and nothing after it. */
enum { MJ_S_OKEY_END, MJ_S_COLON, MJ_S_OVAL, MJ_S_OCOMMA_END, MJ_S_OKEY, MJ_S_AVAL_END, MJ_S_ACOMMA_END, MJ_S_AVAL, MJ_S_TOP, MJ_S_DONE };

/* The state of the enclosing container after it consumed a value (or a key): -1 if not allowed. */
static inline int mj_take(int *st, int is_string) {
    switch (*st) {
    case MJ_S_OKEY_END: case MJ_S_OKEY: if (!is_string) return -1; *st = MJ_S_COLON; return 0;
    case MJ_S_OVAL: *st = MJ_S_OCOMMA_END; return 0;
    case MJ_S_AVAL_END: case MJ_S_AVAL: *st = MJ_S_ACOMMA_END; return 0;
    case MJ_S_TOP: *st = MJ_S_DONE; return 0;
    default: return -1;
    }
}

static inline int mj_parse(mj_doc *d, const char *js, size_t len, mj_tok *t, int cap) {
    int n = 0, parent = -1, depth = 0;
    int st[34];
    st[0] = MJ_S_TOP;
    d->js = js; d->t = t; d->n = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = js[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == ':') { if (st[depth] != MJ_S_COLON) return -1; st[depth] = MJ_S_OVAL; continue; }
        if (c == ',') {
            if (st[depth] == MJ_S_OCOMMA_END) st[depth] = MJ_S_OKEY;
            else if (st[depth] == MJ_S_ACOMMA_END) st[depth] = MJ_S_AVAL;
            else return -1;
            continue;
        }
        if (c == '{' || c == '[') {
            if (n >= cap || depth + 1 > 32 || mj_take(&st[depth], 0) < 0) return -1;
            if (parent >= 0) t[parent].size++;
            t[n].type = c == '{' ? MJ_OBJ : MJ_ARR; t[n].start = (int)i; t[n].end = -1; t[n].size = 0; t[n].parent = parent;
            parent = n++;
            st[++depth] = c == '{' ? MJ_S_OKEY_END : MJ_S_AVAL_END;
        } else if (c == '}' || c == ']') {
            if (parent < 0 || t[parent].type != (c == '}' ? MJ_OBJ : MJ_ARR)) return -1;
            if (c == '}' && st[depth] != MJ_S_OKEY_END && st[depth] != MJ_S_OCOMMA_END) return -1;
            if (c == ']' && st[depth] != MJ_S_AVAL_END && st[depth] != MJ_S_ACOMMA_END) return -1;
            t[parent].end = (int)i + 1;
            parent = t[parent].parent;
            depth--;
        } else if (c == '"') {
            size_t j = i + 1;
            for (; j < len && js[j] != '"'; ++j) {
                if ((unsigned char)js[j] < 0x20) return -1;
                if (js[j] == '\\') { if (++j >= len) return -1; }
            }
            if (j >= len || n >= cap || mj_take(&st[depth], 1) < 0) return -1;
            if (parent >= 0) t[parent].size++;
            t[n].type = MJ_STR; t[n].start = (int)i + 1; t[n].end = (int)j; t[n].size = 0; t[n].parent = parent;
            n++;
            i = j;
        } else {
            size_t j = i;
            while (j < len && js[j] != ',' && js[j] != '}' && js[j] != ']' && js[j] != ' ' && js[j] != '\n' && js[j] != '\r' && js[j] != '\t' && js[j] != ':') {
                char k = js[j];
                if (!((k >= '0' && k <= '9') || k == '-' || k == '+' || k == '.' || k == 'e' || k == 'E' || (k >= 'a' && k <= 'z'))) return -1;
                j++;
            }
            if (n >= cap || mj_take(&st[depth], 0) < 0) return -1;
            if (parent >= 0) t[parent].size++;
            t[n].type = MJ_PRIM; t[n].start = (int)i; t[n].end = (int)j; t[n].size = 0; t[n].parent = parent;
            n++;
            i = j - 1;
        }
    }
    if (parent >= 0 || n == 0 || depth != 0 || st[0] != MJ_S_DONE) return -1;
    for (int k = 0; k < n; ++k) if (t[k].end < 0) return -1;
    d->n = n;
    return n;
}

/* Index of the token after tok's whole subtree. */
static inline int mj_skip(const mj_doc *d, int tok) {
    int end = d->t[tok].end, j = tok + 1;
    while (j < d->n && d->t[j].start < end) j++;
    return j;
}

static inline int mj_eq(const mj_doc *d, int tok, const char *s) {
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_STR) return 0;
    size_t n = (size_t)(d->t[tok].end - d->t[tok].start);
    return strlen(s) == n && strncmp(d->js + d->t[tok].start, s, n) == 0;
}

/* Value token of key in object obj, or -1. */
static inline int mj_get(const mj_doc *d, int obj, const char *key) {
    if (obj < 0 || obj >= d->n || d->t[obj].type != MJ_OBJ) return -1;
    int k = obj + 1;
    for (int i = 0; i < d->t[obj].size / 2 && k < d->n; ++i) {
        int v = k + 1;
        if (v >= d->n) return -1;
        if (mj_eq(d, k, key)) return v;
        k = mj_skip(d, v);
    }
    return -1;
}

/* k-th element of array arr (or value of the k-th pair of an object), -1 past the end. */
static inline int mj_at(const mj_doc *d, int arr, int k) {
    if (arr < 0 || arr >= d->n || d->t[arr].type != MJ_ARR || k < 0 || k >= d->t[arr].size) return -1;
    int j = arr + 1;
    for (int i = 0; i < k; ++i) j = mj_skip(d, j);
    return j < d->n ? j : -1;
}

static inline int mj_len(const mj_doc *d, int tok) { return tok >= 0 && tok < d->n && d->t[tok].type == MJ_ARR ? d->t[tok].size : 0; }

static inline long long mj_int(const mj_doc *d, int tok, long long def) {
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_PRIM) return def;
    char buf[32];
    int n = d->t[tok].end - d->t[tok].start;
    if (n <= 0 || n >= (int)sizeof buf) return def;
    memcpy(buf, d->js + d->t[tok].start, (size_t)n);
    buf[n] = 0;
    char *end;
    long long v = strtoll(buf, &end, 10);
    if (*end == '.' || *end == 'e' || *end == 'E') return (long long)strtod(buf, NULL);
    return *end ? def : v;
}

static inline unsigned long long mj_u64(const mj_doc *d, int tok, unsigned long long def) {
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_PRIM) return def;
    char buf[32];
    int n = d->t[tok].end - d->t[tok].start;
    if (n <= 0 || n >= (int)sizeof buf || d->js[d->t[tok].start] == '-') return def;
    memcpy(buf, d->js + d->t[tok].start, (size_t)n);
    buf[n] = 0;
    char *end;
    unsigned long long v = strtoull(buf, &end, 10);
    return *end ? def : v;
}

static inline double mj_num(const mj_doc *d, int tok, double def) {
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_PRIM) return def;
    char buf[48];
    int n = d->t[tok].end - d->t[tok].start;
    if (n <= 0 || n >= (int)sizeof buf) return def;
    memcpy(buf, d->js + d->t[tok].start, (size_t)n);
    buf[n] = 0;
    char *end;
    double v = strtod(buf, &end);
    return *end ? def : v;
}

static inline int mj_bool(const mj_doc *d, int tok, int def) {
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_PRIM) return def;
    if (!strncmp(d->js + d->t[tok].start, "true", 4)) return 1;
    if (!strncmp(d->js + d->t[tok].start, "false", 5)) return 0;
    return def;
}

/* Copies string token tok into out (unescaped; \uXXXX outside ASCII becomes '?'). Returns 1, or 0
 * when tok is not a string or does not fit (out then holds a truncated copy). */
static inline int mj_str(const mj_doc *d, int tok, char *out, size_t n) {
    if (!n) return 0;
    out[0] = 0;
    if (tok < 0 || tok >= d->n || d->t[tok].type != MJ_STR) return 0;
    size_t k = 0;
    for (int i = d->t[tok].start; i < d->t[tok].end; ++i) {
        char c = d->js[i];
        if (c == '\\' && i + 1 < d->t[tok].end) {
            char e = d->js[++i];
            c = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
            if (e == 'u') {
                unsigned v = 0;
                for (int h = 0; h < 4 && i + 1 < d->t[tok].end; ++h) {
                    char x = d->js[++i];
                    v = v * 16 + (unsigned)(x >= '0' && x <= '9' ? x - '0' : x >= 'a' && x <= 'f' ? x - 'a' + 10 : x >= 'A' && x <= 'F' ? x - 'A' + 10 : 0);
                }
                c = v < 0x80 ? (char)v : '?';
            }
        }
        if (k + 1 >= n) { out[k] = 0; return 0; }
        out[k++] = c;
    }
    out[k] = 0;
    return 1;
}

/* Raw text of any token (objects and arrays included), for forwarding. */
static inline int mj_raw(const mj_doc *d, int tok, const char **p, int *len) {
    if (tok < 0 || tok >= d->n) return 0;
    int s = d->t[tok].start, e = d->t[tok].end;
    if (d->t[tok].type == MJ_STR) { s--; e++; }
    *p = d->js + s;
    *len = e - s;
    return 1;
}

/* ---------- writer ---------- */

typedef struct { char *buf; size_t cap, len; int overflow; } mw_buf;

static inline void mw_init(mw_buf *w, char *buf, size_t cap) { w->buf = buf; w->cap = cap; w->len = 0; w->overflow = 0; if (cap) buf[0] = 0; }

static inline void mw(mw_buf *w, const char *fmt, ...) {
    if (w->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(w->buf + w->len, w->cap - w->len, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= w->cap - w->len) { w->overflow = 1; w->buf[w->len] = 0; return; }
    w->len += (size_t)r;
}

static inline void mw_str(mw_buf *w, const char *s) {
    mw(w, "\"");
    for (; s && *s && !w->overflow; ++s) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') mw(w, "\\%c", ch);
        else if (ch == '\n') mw(w, "\\n");
        else if (ch < 0x20 || ch >= 0x7f) mw(w, "\\u%04x", ch);
        else mw(w, "%c", ch);
    }
    mw(w, "\"");
}

static inline void mw_raw(mw_buf *w, const char *s, size_t n) {
    if (w->overflow) return;
    if (n >= w->cap - w->len) { w->overflow = 1; return; }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = 0;
}

#endif
