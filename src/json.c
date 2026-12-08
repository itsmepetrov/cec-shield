/*
 * Minimal zero-dependency JSON parser & serializer for config.json and webOS luna-send output.
 */
#define _POSIX_C_SOURCE 200809L

#include "cec_shield.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    const char *p;
    int depth;
} jparse_t;

static void skip_ws(jparse_t *jp)
{
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\n' || *jp->p == '\r')
        jp->p++;
}

static json_val_t *alloc_val(json_type_t t)
{
    json_val_t *v = (json_val_t *)calloc(1, sizeof(*v));
    if (v) v->type = t;
    return v;
}

void json_free(json_val_t *v)
{
    if (!v) return;
    if (v->type == JSON_STR) {
        free(v->u.str);
    } else if (v->type == JSON_ARR) {
        for (size_t i = 0; i < v->u.arr.len; i++)
            json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == JSON_OBJ) {
        for (size_t i = 0; i < v->u.obj.len; i++) {
            free(v->u.obj.pairs[i].key);
            json_free(v->u.obj.pairs[i].val);
        }
        free(v->u.obj.pairs);
    }
    free(v);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *parse_string_raw(jparse_t *jp)
{
    if (*jp->p != '"')
        return NULL;
    jp->p++;

    size_t cap = 64, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;

    while (*jp->p && *jp->p != '"') {
        if (len + 8 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        unsigned char c = (unsigned char)*jp->p++;
        if (c == '\\') {
            char e = *jp->p++;
            if (!e) { free(buf); return NULL; }
            switch (e) {
                case '"':  buf[len++] = '"';  break;
                case '\\': buf[len++] = '\\'; break;
                case '/':  buf[len++] = '/';  break;
                case 'b':  buf[len++] = '\b'; break;
                case 'f':  buf[len++] = '\f'; break;
                case 'n':  buf[len++] = '\n'; break;
                case 'r':  buf[len++] = '\r'; break;
                case 't':  buf[len++] = '\t'; break;
                case 'u': {
                    int h0 = hex_nibble(jp->p[0]);
                    int h1 = h0 >= 0 ? hex_nibble(jp->p[1]) : -1;
                    int h2 = h1 >= 0 ? hex_nibble(jp->p[2]) : -1;
                    int h3 = h2 >= 0 ? hex_nibble(jp->p[3]) : -1;
                    if (h3 < 0) { free(buf); return NULL; }
                    jp->p += 4;
                    unsigned cp = (unsigned)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    if (cp < 0x80) {
                        buf[len++] = (char)cp;
                    } else if (cp < 0x800) {
                        buf[len++] = (char)(0xC0 | (cp >> 6));
                        buf[len++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        buf[len++] = (char)(0xE0 | (cp >> 12));
                        buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        buf[len++] = (char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default:
                    buf[len++] = e;
                    break;
            }
        } else {
            buf[len++] = (char)c;
        }
    }
    if (*jp->p != '"') {
        free(buf);
        return NULL;
    }
    jp->p++;
    buf[len] = '\0';
    return buf;
}

static json_val_t *parse_value(jparse_t *jp);

static json_val_t *parse_array(jparse_t *jp)
{
    jp->p++; /* '[' */
    json_val_t *arr = alloc_val(JSON_ARR);
    if (!arr) return NULL;
    skip_ws(jp);
    if (*jp->p == ']') {
        jp->p++;
        return arr;
    }
    for (;;) {
        skip_ws(jp);
        json_val_t *item = parse_value(jp);
        if (!item) { json_free(arr); return NULL; }
        if (arr->u.arr.len >= arr->u.arr.cap) {
            size_t nc = arr->u.arr.cap ? arr->u.arr.cap * 2 : 8;
            json_val_t **ni = (json_val_t **)realloc(arr->u.arr.items, nc * sizeof(*ni));
            if (!ni) { json_free(item); json_free(arr); return NULL; }
            arr->u.arr.items = ni;
            arr->u.arr.cap = nc;
        }
        arr->u.arr.items[arr->u.arr.len++] = item;
        skip_ws(jp);
        if (*jp->p == ',') {
            jp->p++;
        } else if (*jp->p == ']') {
            jp->p++;
            return arr;
        } else {
            json_free(arr);
            return NULL;
        }
    }
}

static json_val_t *parse_object(jparse_t *jp)
{
    jp->p++; /* '{' */
    json_val_t *obj = alloc_val(JSON_OBJ);
    if (!obj) return NULL;
    skip_ws(jp);
    if (*jp->p == '}') {
        jp->p++;
        return obj;
    }
    for (;;) {
        skip_ws(jp);
        char *key = parse_string_raw(jp);
        if (!key) { json_free(obj); return NULL; }
        skip_ws(jp);
        if (*jp->p != ':') { free(key); json_free(obj); return NULL; }
        jp->p++;
        skip_ws(jp);
        json_val_t *val = parse_value(jp);
        if (!val) { free(key); json_free(obj); return NULL; }

        if (obj->u.obj.len >= obj->u.obj.cap) {
            size_t nc = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
            json_pair_t *np = (json_pair_t *)realloc(obj->u.obj.pairs, nc * sizeof(*np));
            if (!np) { free(key); json_free(val); json_free(obj); return NULL; }
            obj->u.obj.pairs = np;
            obj->u.obj.cap = nc;
        }
        obj->u.obj.pairs[obj->u.obj.len].key = key;
        obj->u.obj.pairs[obj->u.obj.len].val = val;
        obj->u.obj.len++;

        skip_ws(jp);
        if (*jp->p == ',') {
            jp->p++;
        } else if (*jp->p == '}') {
            jp->p++;
            return obj;
        } else {
            json_free(obj);
            return NULL;
        }
    }
}

int32_t parse_fixed_milli(const char *s, int *ok)
{
    if (ok) *ok = 0;
    if (!s) return 0;
    while (*s && isspace((unsigned char)*s)) s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') { s++; }
    if (!(*s >= '0' && *s <= '9') && *s != '.')
        return 0;

    int32_t ipart = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
        if (ipart < 2000000) ipart = ipart * 10 + (*s - '0');
        s++;
        digits = 1;
    }
    int32_t fpart = 0;
    int fmul = 100;
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            if (fmul >= 1) {
                fpart += (*s - '0') * fmul;
                fmul = (fmul == 100) ? 10 : (fmul == 10) ? 1 : 0;
            }
            s++;
            digits = 1;
        }
    }
    if (!digits) return 0;
    if (ok) *ok = 1;
    int32_t res = ipart * 1000 + fpart;
    return neg ? -res : res;
}

static json_val_t *parse_number(jparse_t *jp)
{
    const char *start = jp->p;
    if (*jp->p == '-') jp->p++;
    if (!(*jp->p >= '0' && *jp->p <= '9')) return NULL;
    while (*jp->p >= '0' && *jp->p <= '9') jp->p++;
    if (*jp->p == '.') {
        jp->p++;
        while (*jp->p >= '0' && *jp->p <= '9') jp->p++;
    }
    if (*jp->p == 'e' || *jp->p == 'E') {
        jp->p++;
        if (*jp->p == '+' || *jp->p == '-') jp->p++;
        while (*jp->p >= '0' && *jp->p <= '9') jp->p++;
    }
    size_t len = (size_t)(jp->p - start);
    json_val_t *v = alloc_val(JSON_NUM);
    if (!v) return NULL;
    size_t clen = (len < sizeof(v->u.num.raw) - 1) ? len : (sizeof(v->u.num.raw) - 1);
    memcpy(v->u.num.raw, start, clen);
    v->u.num.raw[clen] = '\0';
    v->u.num.i64 = strtoll(v->u.num.raw, NULL, 10);
    v->u.num.milli = parse_fixed_milli(v->u.num.raw, NULL);
    return v;
}

static json_val_t *parse_value(jparse_t *jp)
{
    if (jp->depth > 32)
        return NULL;
    skip_ws(jp);
    char c = *jp->p;
    if (!c) return NULL;

    if (c == '{') {
        jp->depth++;
        json_val_t *r = parse_object(jp);
        jp->depth--;
        return r;
    }
    if (c == '[') {
        jp->depth++;
        json_val_t *r = parse_array(jp);
        jp->depth--;
        return r;
    }
    if (c == '"') {
        char *s = parse_string_raw(jp);
        if (!s) return NULL;
        json_val_t *v = alloc_val(JSON_STR);
        if (!v) { free(s); return NULL; }
        v->u.str = s;
        return v;
    }
    if (strncmp(jp->p, "true", 4) == 0) {
        jp->p += 4;
        json_val_t *v = alloc_val(JSON_BOOL);
        if (v) v->u.b = 1;
        return v;
    }
    if (strncmp(jp->p, "false", 5) == 0) {
        jp->p += 5;
        json_val_t *v = alloc_val(JSON_BOOL);
        if (v) v->u.b = 0;
        return v;
    }
    if (strncmp(jp->p, "null", 4) == 0) {
        jp->p += 4;
        return alloc_val(JSON_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        return parse_number(jp);
    }
    return NULL;
}

json_val_t *json_parse(const char *src)
{
    if (!src) return NULL;
    jparse_t jp = { src, 0 };
    return parse_value(&jp);
}

const json_val_t *json_obj_get(const json_val_t *obj, const char *key)
{
    if (!obj || obj->type != JSON_OBJ || !key)
        return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.pairs[i].key, key) == 0)
            return obj->u.obj.pairs[i].val;
    }
    return NULL;
}

const json_val_t *json_path_get(const json_val_t *root, const char *dot_path)
{
    if (!root || !dot_path || !dot_path[0])
        return NULL;
    const json_val_t *cur = root;
    const char *p = dot_path;
    while (cur && *p) {
        const char *dot = strchr(p, '.');
        char seg[128];
        size_t slen = dot ? (size_t)(dot - p) : strlen(p);
        if (slen == 0 || slen >= sizeof(seg))
            return NULL;
        memcpy(seg, p, slen);
        seg[slen] = '\0';

        if (cur->type == JSON_OBJ) {
            cur = json_obj_get(cur, seg);
        } else if (cur->type == JSON_ARR) {
            char *end = NULL;
            long idx = strtol(seg, &end, 10);
            if (*end != '\0' || idx < 0 || (size_t)idx >= cur->u.arr.len)
                return NULL;
            cur = cur->u.arr.items[idx];
        } else {
            return NULL;
        }
        p = dot ? (dot + 1) : (p + slen);
    }
    return cur;
}

const char *json_as_str(const json_val_t *v, const char *def)
{
    return (v && v->type == JSON_STR && v->u.str) ? v->u.str : def;
}

int json_as_int(const json_val_t *v, int def)
{
    if (!v) return def;
    if (v->type == JSON_NUM) return (int)v->u.num.i64;
    if (v->type == JSON_BOOL) return v->u.b ? 1 : 0;
    if (v->type == JSON_STR && v->u.str) return atoi(v->u.str);
    return def;
}

int32_t json_as_milli(const json_val_t *v, int32_t def)
{
    if (!v) return def;
    if (v->type == JSON_NUM) return v->u.num.milli;
    if (v->type == JSON_BOOL) return v->u.b ? 1000 : 0;
    if (v->type == JSON_STR && v->u.str) {
        int ok = 0;
        int32_t m = parse_fixed_milli(v->u.str, &ok);
        return ok ? m : def;
    }
    return def;
}

int json_as_bool(const json_val_t *v, int def)
{
    if (!v) return def;
    if (v->type == JSON_BOOL) return v->u.b ? 1 : 0;
    if (v->type == JSON_NUM) return (v->u.num.i64 != 0 || v->u.num.milli != 0) ? 1 : 0;
    if (v->type == JSON_STR && v->u.str) {
        const char *s = v->u.str;
        if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0 ||
            strcasecmp(s, "on") == 0 || strcasecmp(s, "yes") == 0 ||
            strcasecmp(s, "muted") == 0)
            return 1;
        return 0;
    }
    return def;
}

/* Compact serializer for HTTP request bodies */
typedef struct {
    char  *buf;
    size_t cap;
    size_t pos;
    int    err;
} jout_t;

static void jout_ch(jout_t *o, char c)
{
    if (o->err) return;
    if (o->pos + 1 >= o->cap) { o->err = 1; return; }
    o->buf[o->pos++] = c;
}

static void jout_raw(jout_t *o, const char *s)
{
    while (*s && !o->err) jout_ch(o, *s++);
}

static void jout_str(jout_t *o, const char *s)
{
    jout_ch(o, '"');
    for (; *s && !o->err; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { jout_ch(o, '\\'); jout_ch(o, (char)c); }
        else if (c == '\n') jout_raw(o, "\\n");
        else if (c == '\r') jout_raw(o, "\\r");
        else if (c == '\t') jout_raw(o, "\\t");
        else jout_ch(o, (char)c);
    }
    jout_ch(o, '"');
}

static void jout_val(jout_t *o, const json_val_t *v)
{
    if (!v || o->err) { jout_raw(o, "null"); return; }
    switch (v->type) {
        case JSON_NULL: jout_raw(o, "null"); break;
        case JSON_BOOL: jout_raw(o, v->u.b ? "true" : "false"); break;
        case JSON_NUM:
            jout_raw(o, v->u.num.raw[0] ? v->u.num.raw : "0");
            break;
        case JSON_STR: jout_str(o, v->u.str ? v->u.str : ""); break;
        case JSON_ARR:
            jout_ch(o, '[');
            for (size_t i = 0; i < v->u.arr.len; i++) {
                if (i) jout_ch(o, ',');
                jout_val(o, v->u.arr.items[i]);
            }
            jout_ch(o, ']');
            break;
        case JSON_OBJ:
            jout_ch(o, '{');
            for (size_t i = 0; i < v->u.obj.len; i++) {
                if (i) jout_ch(o, ',');
                jout_str(o, v->u.obj.pairs[i].key);
                jout_ch(o, ':');
                jout_val(o, v->u.obj.pairs[i].val);
            }
            jout_ch(o, '}');
            break;
    }
}

int json_stringify(const json_val_t *v, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz < 2) return -1;
    jout_t o = { dst, dst_sz, 0, 0 };
    jout_val(&o, v);
    if (o.err) return -1;
    o.buf[o.pos] = '\0';
    return (int)o.pos;
}
