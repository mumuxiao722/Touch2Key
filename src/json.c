/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "json.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct parser {
    const char *s;
    size_t pos;
    char *err;
    size_t errlen;
    int depth;
};

static void set_err(struct parser *p, const char *msg)
{
    if (p->err && p->errlen && p->err[0] == '\0') {
        size_t line = 1, col = 1;
        for (size_t i = 0; i < p->pos && p->s[i]; i++) {
            if (p->s[i] == '\n') { line++; col = 1; } else col++;
        }
        snprintf(p->err, p->errlen, "JSON line %zu col %zu: %s", line, col, msg);
    }
}

static void skip_ws(struct parser *p)
{
    while (p->s[p->pos]) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static struct json_value *new_value(enum json_type t)
{
    struct json_value *v = calloc(1, sizeof(*v));
    if (v) v->type = t;
    return v;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int append_utf8(char **buf, size_t *len, size_t *cap, unsigned cp)
{
    char tmp[4];
    int n = 0;
    if (cp <= 0x7f) tmp[n++] = (char)cp;
    else if (cp <= 0x7ff) {
        tmp[n++] = (char)(0xc0 | (cp >> 6));
        tmp[n++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp <= 0xffff) {
        tmp[n++] = (char)(0xe0 | (cp >> 12));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[n++] = (char)(0x80 | (cp & 0x3f));
    } else {
        tmp[n++] = (char)(0xf0 | (cp >> 18));
        tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3f));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[n++] = (char)(0x80 | (cp & 0x3f));
    }
    if (*len + (size_t)n + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 32;
        while (nc < *len + (size_t)n + 1) nc *= 2;
        char *nb = realloc(*buf, nc);
        if (!nb) return -1;
        *buf = nb;
        *cap = nc;
    }
    memcpy(*buf + *len, tmp, (size_t)n);
    *len += (size_t)n;
    (*buf)[*len] = '\0';
    return 0;
}

static int parse_hex4(struct parser *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(p->s[p->pos]);
        if (h < 0) return -1;
        v = (v << 4) | (unsigned)h;
        p->pos++;
    }
    *out = v;
    return 0;
}

static char *parse_string_raw(struct parser *p)
{
    if (p->s[p->pos] != '"') { set_err(p, "expected string"); return NULL; }
    p->pos++;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    if (append_utf8(&buf, &len, &cap, 0) < 0) return NULL; /* allocate empty */
    len = 0;
    buf[0] = '\0';
    while (p->s[p->pos]) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') return buf;
        if (c < 0x20) { set_err(p, "control character in string"); free(buf); return NULL; }
        if (c == '\\') {
            char e = p->s[p->pos++];
            switch (e) {
            case '"': case '\\': case '/': if (append_utf8(&buf, &len, &cap, (unsigned char)e) < 0) goto oom; break;
            case 'b': if (append_utf8(&buf, &len, &cap, '\b') < 0) goto oom; break;
            case 'f': if (append_utf8(&buf, &len, &cap, '\f') < 0) goto oom; break;
            case 'n': if (append_utf8(&buf, &len, &cap, '\n') < 0) goto oom; break;
            case 'r': if (append_utf8(&buf, &len, &cap, '\r') < 0) goto oom; break;
            case 't': if (append_utf8(&buf, &len, &cap, '\t') < 0) goto oom; break;
            case 'u': {
                unsigned cp = 0;
                if (parse_hex4(p, &cp) < 0) { set_err(p, "bad unicode escape"); free(buf); return NULL; }
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                        p->pos += 2;
                        unsigned lo = 0;
                        if (parse_hex4(p, &lo) < 0 || lo < 0xdc00 || lo > 0xdfff) {
                            set_err(p, "bad unicode surrogate");
                            free(buf); return NULL;
                        }
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    } else {
                        set_err(p, "lone high surrogate");
                        free(buf); return NULL;
                    }
                }
                if (cp >= 0xdc00 && cp <= 0xdfff) {
                    set_err(p, "lone low surrogate");
                    free(buf);
                    return NULL;
                }
                if (append_utf8(&buf, &len, &cap, cp) < 0) goto oom;
                break;
            }
            default:
                set_err(p, "bad escape");
                free(buf);
                return NULL;
            }
        } else {
            /* Raw JSON already contains UTF-8. Decode one complete scalar,
             * not one Latin-1 character per byte of a multibyte label. */
            unsigned cp = c;
            if (c >= 0x80) {
                if (c < 0xc2 || c > 0xf4) goto invalid_utf8;
                int more = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                cp &= 0x7f >> (more + 1);
                for (int i = 0; i < more; i++) {
                    unsigned char next = (unsigned char)p->s[p->pos];
                    if ((next & 0xc0) != 0x80) goto invalid_utf8;
                    p->pos++;
                    cp = (cp << 6) | (next & 0x3f);
                }
                if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
                    (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
                    goto invalid_utf8;
            }
            if (append_utf8(&buf, &len, &cap, cp) < 0) goto oom;
        }
    }
    set_err(p, "unterminated string");
    free(buf);
    return NULL;
invalid_utf8:
    set_err(p, "invalid UTF-8 in string");
    free(buf);
    return NULL;
oom:
    set_err(p, "out of memory");
    free(buf);
    return NULL;
}

static struct json_value *parse_value(struct parser *p);

static struct json_value *parse_array(struct parser *p)
{
    p->pos++; /* [ */
    struct json_value *arr = new_value(JSON_ARRAY);
    if (!arr) { set_err(p, "out of memory"); return NULL; }
    skip_ws(p);
    if (p->s[p->pos] == ']') { p->pos++; return arr; }
    for (;;) {
        skip_ws(p);
        struct json_value *v = parse_value(p);
        if (!v) { json_free(arr); return NULL; }
        if (arr->u.array.count == arr->u.array.cap) {
            size_t nc = arr->u.array.cap ? arr->u.array.cap * 2 : 4;
            struct json_value **ni = realloc(arr->u.array.items, nc * sizeof(*ni));
            if (!ni) { json_free(v); json_free(arr); set_err(p, "out of memory"); return NULL; }
            arr->u.array.items = ni;
            arr->u.array.cap = nc;
        }
        arr->u.array.items[arr->u.array.count++] = v;
        skip_ws(p);
        char c = p->s[p->pos];
        if (c == ',') { p->pos++; continue; }
        if (c == ']') { p->pos++; return arr; }
        set_err(p, "expected ',' or ']'");
        json_free(arr);
        return NULL;
    }
}

static struct json_value *parse_object(struct parser *p)
{
    p->pos++; /* { */
    struct json_value *obj = new_value(JSON_OBJECT);
    if (!obj) { set_err(p, "out of memory"); return NULL; }
    skip_ws(p);
    if (p->s[p->pos] == '}') { p->pos++; return obj; }
    for (;;) {
        skip_ws(p);
        char *key = parse_string_raw(p);
        if (!key) { json_free(obj); return NULL; }
        skip_ws(p);
        if (p->s[p->pos] != ':') {
            set_err(p, "expected ':'");
            free(key);
            json_free(obj);
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        size_t value_start = p->pos;
        struct json_value *v = parse_value(p);
        if (!v) { free(key); json_free(obj); return NULL; }
        if (obj->u.object.count == obj->u.object.cap) {
            size_t nc = obj->u.object.cap ? obj->u.object.cap * 2 : 8;
            struct json_pair *np = realloc(obj->u.object.pairs, nc * sizeof(*np));
            if (!np) {
                free(key); json_free(v); json_free(obj);
                set_err(p, "out of memory");
                return NULL;
            }
            obj->u.object.pairs = np;
            obj->u.object.cap = nc;
        }
        obj->u.object.pairs[obj->u.object.count].key = key;
        obj->u.object.pairs[obj->u.object.count].value = v;
        obj->u.object.pairs[obj->u.object.count].value_start = value_start;
        obj->u.object.pairs[obj->u.object.count].value_end = p->pos;
        obj->u.object.count++;
        skip_ws(p);
        char c = p->s[p->pos];
        if (c == ',') { p->pos++; continue; }
        if (c == '}') { p->pos++; return obj; }
        set_err(p, "expected ',' or '}'");
        json_free(obj);
        return NULL;
    }
}

static struct json_value *parse_value(struct parser *p)
{
    if (p->depth > 64) { set_err(p, "nesting too deep"); return NULL; }
    skip_ws(p);
    char c = p->s[p->pos];
    if (!c) { set_err(p, "unexpected end of input"); return NULL; }
    if (c == '{') { p->depth++; struct json_value *v = parse_object(p); p->depth--; return v; }
    if (c == '[') { p->depth++; struct json_value *v = parse_array(p); p->depth--; return v; }
    if (c == '"') {
        char *s = parse_string_raw(p);
        if (!s) return NULL;
        struct json_value *v = new_value(JSON_STRING);
        if (!v) { free(s); set_err(p, "out of memory"); return NULL; }
        v->u.string = s;
        return v;
    }
    if (strncmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        struct json_value *v = new_value(JSON_BOOL);
        if (v) v->u.boolean = true;
        return v;
    }
    if (strncmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        struct json_value *v = new_value(JSON_BOOL);
        if (v) v->u.boolean = false;
        return v;
    }
    if (strncmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return new_value(JSON_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        const char *start = p->s + p->pos;
        char *end = NULL;
        errno = 0;
        double d = strtod(start, &end);
        if (end == start || errno == ERANGE || !isfinite(d)) {
            set_err(p, "bad number");
            return NULL;
        }
        p->pos = (size_t)(end - p->s);
        struct json_value *v = new_value(JSON_NUMBER);
        if (v) v->u.number = d;
        return v;
    }
    set_err(p, "unexpected character");
    return NULL;
}

struct json_value *json_parse(const char *text, char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    if (!text) {
        if (err && errlen) snprintf(err, errlen, "null input");
        return NULL;
    }
    struct parser p = { .s = text, .pos = 0, .err = err, .errlen = errlen, .depth = 0 };
    skip_ws(&p);
    struct json_value *v = parse_value(&p);
    if (!v) return NULL;
    skip_ws(&p);
    if (p.s[p.pos] != '\0') {
        set_err(&p, "trailing data after JSON value");
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(struct json_value *v)
{
    if (!v) return;
    switch (v->type) {
    case JSON_STRING:
        free(v->u.string);
        break;
    case JSON_ARRAY:
        for (size_t i = 0; i < v->u.array.count; i++) json_free(v->u.array.items[i]);
        free(v->u.array.items);
        break;
    case JSON_OBJECT:
        for (size_t i = 0; i < v->u.object.count; i++) {
            free(v->u.object.pairs[i].key);
            json_free(v->u.object.pairs[i].value);
        }
        free(v->u.object.pairs);
        break;
    default:
        break;
    }
    free(v);
}

const struct json_value *json_object_get(const struct json_value *obj, const char *key)
{
    if (!obj || obj->type != JSON_OBJECT || !key) return NULL;
    for (size_t i = 0; i < obj->u.object.count; i++) {
        if (strcmp(obj->u.object.pairs[i].key, key) == 0)
            return obj->u.object.pairs[i].value;
    }
    return NULL;
}

const char *json_get_string(const struct json_value *obj, const char *key)
{
    const struct json_value *v = json_object_get(obj, key);
    if (!v || v->type != JSON_STRING) return NULL;
    return v->u.string;
}

bool json_get_number(const struct json_value *obj, const char *key, double *out)
{
    const struct json_value *v = json_object_get(obj, key);
    if (!v || v->type != JSON_NUMBER) return false;
    if (out) *out = v->u.number;
    return true;
}

bool json_get_bool(const struct json_value *obj, const char *key, bool *out)
{
    const struct json_value *v = json_object_get(obj, key);
    if (!v || v->type != JSON_BOOL) return false;
    if (out) *out = v->u.boolean;
    return true;
}

bool json_get_int(const struct json_value *obj, const char *key, int *out)
{
    double d = 0;
    if (!json_get_number(obj, key, &d)) return false;
    if (d != floor(d) || d < -2147483648.0 || d > 2147483647.0) return false;
    if (out) *out = (int)d;
    return true;
}
