/* Minimal JSON parser/writer for muse-server.
 *
 * No dependencies on purpose: the IDE server ships as a single C binary and
 * must build offline with nothing but libc. Only what the HTTP API needs:
 * objects, arrays, strings (full \uXXXX + surrogate handling), numbers,
 * bools, null, plus an escaping string builder for responses.
 */
#ifndef MUSE_JSON_H
#define MUSE_JSON_H

#include <stddef.h>

typedef enum {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} json_type;

typedef struct json json;
struct json {
    json_type type;
    int boolean;          /* JSON_BOOL */
    double num;           /* JSON_NUM */
    char *str;            /* JSON_STR: UTF-8, NUL terminated */
    size_t str_len;
    json **items;         /* JSON_ARR */
    size_t count;         /* JSON_ARR / JSON_OBJ element count */
    char **keys;          /* JSON_OBJ */
    json **vals;          /* JSON_OBJ */
};

json *json_parse(const char *src, size_t len);
void json_free(json *v);

/* Object lookups. json_get returns NULL when the key is missing or v is not an
 * object. The *_str / *_arr / *_int helpers also reject a wrong value type so
 * callers never have to type-check. */
json *json_get(const json *v, const char *key);
const char *json_get_str(const json *v, const char *key);
json *json_get_arr(const json *v, const char *key);
int json_get_int(const json *v, const char *key, int def);

/* Growable byte buffer with JSON helpers. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_putc(sbuf *b, char c);
void sb_putn(sbuf *b, const char *s, size_t n);
void sb_puts(sbuf *b, const char *s);
void sb_printf(sbuf *b, const char *fmt, ...);

/* Appends s as a quoted, escaped JSON string. Invalid UTF-8 bytes pass through
 * unchanged -- the browser's decoder replaces them, and refusing to answer
 * because a source file had a stray byte would be worse than the stray byte. */
void sb_json_str(sbuf *b, const char *s, size_t n);
void sb_json_cstr(sbuf *b, const char *s);

/* Serializes a parsed value (compact, no whitespace). Used for the chat error
 * detail field, which Python produced with json.dumps. */
void sb_json_dump(sbuf *b, const json *v);

#endif
