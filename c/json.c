#include "json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- string builder ---------------------------------------------------- */

void sb_init(sbuf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void sb_free(sbuf *b) {
    free(b->data);
    sb_init(b);
}

static void sb_reserve(sbuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t want = b->cap ? b->cap : 128;
    while (want < b->len + extra + 1) want *= 2;
    char *p = realloc(b->data, want);
    if (!p) {
        /* Out of memory in a local IDE server: die loudly rather than keep
         * serving truncated JSON that the page would choke on. */
        fprintf(stderr, "muse-server: out of memory\n");
        abort();
    }
    b->data = p;
    b->cap = want;
    if (b->len == 0) b->data[0] = '\0';
}

void sb_putc(sbuf *b, char c) {
    sb_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void sb_putn(sbuf *b, const char *s, size_t n) {
    sb_reserve(b, n);
    if (n) memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void sb_puts(sbuf *b, const char *s) {
    sb_putn(b, s, strlen(s));
}

void sb_printf(sbuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) {
        sb_putn(b, tmp, (size_t)n);
        return;
    }
    char *big = malloc((size_t)n + 1);
    if (!big) abort();
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_putn(b, big, (size_t)n);
    free(big);
}

static void sb_jesc(sbuf *b, const char *s, size_t n) {
    /* Escape the two mandatory characters plus everything < 0x20. Python's
     * json.dumps also escapes 0x7f and non-ASCII; that is cosmetic -- JSON
     * allows raw UTF-8 and the page's JSON.parse handles both. */
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sb_puts(b, "\\\""); break;
        case '\\': sb_puts(b, "\\\\"); break;
        case '\b': sb_puts(b, "\\b"); break;
        case '\f': sb_puts(b, "\\f"); break;
        case '\n': sb_puts(b, "\\n"); break;
        case '\r': sb_puts(b, "\\r"); break;
        case '\t': sb_puts(b, "\\t"); break;
        default:
            if (c < 0x20) {
                char u[7] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15], 0};
                sb_putn(b, u, 6);
            } else {
                sb_putc(b, (char)c);
            }
        }
    }
}

void sb_json_str(sbuf *b, const char *s, size_t n) {
    sb_putc(b, '"');
    sb_jesc(b, s, n);
    sb_putc(b, '"');
}

void sb_json_cstr(sbuf *b, const char *s) {
    if (!s) s = "";
    sb_json_str(b, s, strlen(s));
}

/* ---- parser ------------------------------------------------------------ */

typedef struct {
    const char *p;
    const char *end;
    int depth;
    int err;
} jparse;

static void skip_ws(jparse *jp) {
    while (jp->p < jp->end) {
        char c = *jp->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') jp->p++;
        else break;
    }
}

static json *jnew(json_type t) {
    json *v = calloc(1, sizeof *v);
    if (!v) {
        fprintf(stderr, "muse-server: out of memory\n");
        abort();
    }
    v->type = t;
    return v;
}

void json_free(json *v) {
    if (!v) return;
    switch (v->type) {
    case JSON_STR:
        free(v->str);
        break;
    case JSON_ARR:
        for (size_t i = 0; i < v->count; i++) json_free(v->items[i]);
        free(v->items);
        break;
    case JSON_OBJ:
        for (size_t i = 0; i < v->count; i++) {
            free(v->keys[i]);
            json_free(v->vals[i]);
        }
        free(v->keys);
        free(v->vals);
        break;
    default:
        break;
    }
    free(v);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int read_u4(jparse *jp, unsigned *out) {
    if (jp->end - jp->p < 4) return 0;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(jp->p[i]);
        if (h < 0) return 0;
        v = (v << 4) | (unsigned)h;
    }
    jp->p += 4;
    *out = v;
    return 1;
}

static void utf8_put(sbuf *b, unsigned cp) {
    if (cp < 0x80) {
        sb_putc(b, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(b, (char)(0xc0 | (cp >> 6)));
        sb_putc(b, (char)(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        sb_putc(b, (char)(0xe0 | (cp >> 12)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_putc(b, (char)(0x80 | (cp & 0x3f)));
    } else {
        sb_putc(b, (char)(0xf0 | (cp >> 18)));
        sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3f)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_putc(b, (char)(0x80 | (cp & 0x3f)));
    }
}

static char *parse_string_raw(jparse *jp, size_t *outlen) {
    if (jp->p >= jp->end || *jp->p != '"') {
        jp->err = 1;
        return NULL;
    }
    jp->p++;
    sbuf b;
    sb_init(&b);
    while (jp->p < jp->end) {
        unsigned char c = (unsigned char)*jp->p++;
        if (c == '"') {
            *outlen = b.len;
            if (!b.data) {
                b.data = malloc(1);
                if (!b.data) abort();
                b.data[0] = '\0';
            }
            return b.data;
        }
        if (c != '\\') {
            sb_putc(&b, (char)c);
            continue;
        }
        if (jp->p >= jp->end) break;
        char e = *jp->p++;
        switch (e) {
        case '"': sb_putc(&b, '"'); break;
        case '\\': sb_putc(&b, '\\'); break;
        case '/': sb_putc(&b, '/'); break;
        case 'b': sb_putc(&b, '\b'); break;
        case 'f': sb_putc(&b, '\f'); break;
        case 'n': sb_putc(&b, '\n'); break;
        case 'r': sb_putc(&b, '\r'); break;
        case 't': sb_putc(&b, '\t'); break;
        case 'u': {
            unsigned cp;
            if (!read_u4(jp, &cp)) { jp->err = 1; sb_free(&b); return NULL; }
            if (cp >= 0xd800 && cp <= 0xdbff && jp->end - jp->p >= 6 &&
                jp->p[0] == '\\' && jp->p[1] == 'u') {
                const char *save = jp->p;
                jp->p += 2;
                unsigned lo;
                if (read_u4(jp, &lo) && lo >= 0xdc00 && lo <= 0xdfff) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                } else {
                    jp->p = save; /* lone high surrogate: emit it as-is */
                }
            }
            utf8_put(&b, cp);
            break;
        }
        default:
            jp->err = 1;
            sb_free(&b);
            return NULL;
        }
    }
    jp->err = 1;
    sb_free(&b);
    return NULL;
}

static json *parse_value(jparse *jp);

static json *parse_object(jparse *jp) {
    json *v = jnew(JSON_OBJ);
    jp->p++; /* { */
    skip_ws(jp);
    if (jp->p < jp->end && *jp->p == '}') {
        jp->p++;
        return v;
    }
    for (;;) {
        skip_ws(jp);
        size_t klen = 0;
        char *key = parse_string_raw(jp, &klen);
        if (!key) { json_free(v); return NULL; }
        skip_ws(jp);
        if (jp->p >= jp->end || *jp->p != ':') {
            free(key);
            json_free(v);
            jp->err = 1;
            return NULL;
        }
        jp->p++;
        json *val = parse_value(jp);
        if (!val) {
            free(key);
            json_free(v);
            return NULL;
        }
        /* Duplicate keys: last one wins, like Python's json.loads. */
        size_t count = v->count;
        v->keys = realloc(v->keys, (count + 1) * sizeof *v->keys);
        v->vals = realloc(v->vals, (count + 1) * sizeof *v->vals);
        if (!v->keys || !v->vals) abort();
        v->keys[count] = key;
        v->vals[count] = val;
        v->count = count + 1;
        skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            continue;
        }
        if (jp->p < jp->end && *jp->p == '}') {
            jp->p++;
            return v;
        }
        jp->err = 1;
        json_free(v);
        return NULL;
    }
}

static json *parse_array(jparse *jp) {
    json *v = jnew(JSON_ARR);
    jp->p++; /* [ */
    skip_ws(jp);
    if (jp->p < jp->end && *jp->p == ']') {
        jp->p++;
        return v;
    }
    for (;;) {
        json *item = parse_value(jp);
        if (!item) { json_free(v); return NULL; }
        size_t count = v->count;
        v->items = realloc(v->items, (count + 1) * sizeof *v->items);
        if (!v->items) abort();
        v->items[count] = item;
        v->count = count + 1;
        skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            continue;
        }
        if (jp->p < jp->end && *jp->p == ']') {
            jp->p++;
            return v;
        }
        jp->err = 1;
        json_free(v);
        return NULL;
    }
}

static json *parse_value(jparse *jp) {
    skip_ws(jp);
    if (jp->p >= jp->end) {
        jp->err = 1;
        return NULL;
    }
    if (++jp->depth > 200) {
        /* opencode answers are small; anything deeper is malformed or hostile.
         * Bounded recursion keeps a bad answer from blowing the stack. */
        jp->err = 1;
        return NULL;
    }
    json *out = NULL;
    char c = *jp->p;
    if (c == '{') {
        out = parse_object(jp);
    } else if (c == '[') {
        out = parse_array(jp);
    } else if (c == '"') {
        size_t len = 0;
        char *s = parse_string_raw(jp, &len);
        if (s) {
            out = jnew(JSON_STR);
            out->str = s;
            out->str_len = len;
        }
    } else if (c == 't' && jp->end - jp->p >= 4 && !memcmp(jp->p, "true", 4)) {
        jp->p += 4;
        out = jnew(JSON_BOOL);
        out->boolean = 1;
    } else if (c == 'f' && jp->end - jp->p >= 5 && !memcmp(jp->p, "false", 5)) {
        jp->p += 5;
        out = jnew(JSON_BOOL);
        out->boolean = 0;
    } else if (c == 'n' && jp->end - jp->p >= 4 && !memcmp(jp->p, "null", 4)) {
        jp->p += 4;
        out = jnew(JSON_NULL);
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        const char *start = jp->p;
        char *numend = NULL;
        double d = strtod(start, &numend);
        if (numend == start || numend > jp->end) {
            jp->err = 1;
        } else {
            jp->p = numend;
            out = jnew(JSON_NUM);
            out->num = d;
        }
    } else {
        jp->err = 1;
    }
    jp->depth--;
    if (jp->err) {
        json_free(out);
        return NULL;
    }
    return out;
}

json *json_parse(const char *src, size_t len) {
    jparse jp = {src, src + len, 0, 0};
    json *v = parse_value(&jp);
    if (!v) return NULL;
    skip_ws(&jp);
    if (jp.p != jp.end) {
        json_free(v);
        return NULL;
    }
    return v;
}

/* ---- lookups ----------------------------------------------------------- */

json *json_get(const json *v, const char *key) {
    if (!v || v->type != JSON_OBJ || !key) return NULL;
    /* Search backwards so duplicate keys behave like Python's dict (last
     * occurrence wins) even though parse_object already keeps both. */
    for (size_t i = v->count; i > 0; i--) {
        if (!strcmp(v->keys[i - 1], key)) return v->vals[i - 1];
    }
    return NULL;
}

const char *json_get_str(const json *v, const char *key) {
    json *f = json_get(v, key);
    if (!f || f->type != JSON_STR) return NULL;
    return f->str;
}

json *json_get_arr(const json *v, const char *key) {
    json *f = json_get(v, key);
    if (!f || f->type != JSON_ARR) return NULL;
    return f;
}

int json_get_int(const json *v, const char *key, int def) {
    json *f = json_get(v, key);
    if (!f || f->type != JSON_NUM) return def;
    return (int)f->num;
}

/* ---- dump -------------------------------------------------------------- */

void sb_json_dump(sbuf *b, const json *v) {
    if (!v) {
        sb_puts(b, "null");
        return;
    }
    switch (v->type) {
    case JSON_NULL:
        sb_puts(b, "null");
        break;
    case JSON_BOOL:
        sb_puts(b, v->boolean ? "true" : "false");
        break;
    case JSON_NUM:
        if (v->num == (double)(long long)v->num && v->num < 1e15 && v->num > -1e15)
            sb_printf(b, "%lld", (long long)v->num);
        else
            sb_printf(b, "%.17g", v->num);
        break;
    case JSON_STR:
        sb_json_str(b, v->str, v->str_len);
        break;
    case JSON_ARR:
        sb_putc(b, '[');
        for (size_t i = 0; i < v->count; i++) {
            if (i) sb_putc(b, ',');
            sb_json_dump(b, v->items[i]);
        }
        sb_putc(b, ']');
        break;
    case JSON_OBJ:
        sb_putc(b, '{');
        for (size_t i = 0; i < v->count; i++) {
            if (i) sb_putc(b, ',');
            sb_json_cstr(b, v->keys[i]);
            sb_putc(b, ':');
            sb_json_dump(b, v->vals[i]);
        }
        sb_putc(b, '}');
        break;
    }
}
