#include "vtdec_plist.h"

#include <stdlib.h>
#include <string.h>

static HvPVal *alloc(HvPKind kind) {
    HvPVal *v = calloc(1, sizeof *v);
    if (v) v->kind = kind;
    return v;
}

HvPVal *hv_p_bool(int b) {
    HvPVal *v = alloc(HV_P_BOOL);
    if (v) v->b = !!b;
    return v;
}

HvPVal *hv_p_int(int64_t i) {
    HvPVal *v = alloc(HV_P_INT);
    if (v) v->i = i;
    return v;
}

HvPVal *hv_p_str(const char *s) {
    HvPVal *v = alloc(HV_P_STR);
    if (v) v->s = s, v->s_len = (uint32_t)strlen(s);
    return v;
}

HvPVal *hv_p_arr(const HvPVal **items, uint32_t n) {
    HvPVal *v = alloc(HV_P_ARR);
    if (!v) return NULL;
    if (n) {
        v->items = malloc(n * sizeof *v->items);
        if (!v->items) {
            free(v);
            return NULL;
        }
        memcpy(v->items, items, n * sizeof *v->items);
    }
    v->n = n;
    return v;
}

HvPVal *hv_p_dict(const HvPEntry *e, uint32_t n) {
    HvPVal *v = alloc(HV_P_DICT);
    if (!v) return NULL;
    if (n) {
        v->keys = malloc(n * sizeof *v->keys);
        v->vals = malloc(n * sizeof *v->vals);
        if (!v->keys || !v->vals) {
            free(v->keys), free(v->vals), free(v);
            return NULL;
        }
        for (uint32_t i = 0; i < n; i++) v->keys[i] = e[i].k, v->vals[i] = e[i].v;
    }
    v->n = n;
    return v;
}

void hv_p_free(HvPVal *v) {
    if (!v) return;
    if (v->kind == HV_P_ARR)
        for (uint32_t i = 0; i < v->n; i++) hv_p_free((HvPVal *)v->items[i]);
    if (v->kind == HV_P_DICT)
        for (uint32_t i = 0; i < v->n; i++) hv_p_free((HvPVal *)v->vals[i]);
    free(v->items), free(v->keys), free(v->vals), free(v);
}

/* The writer. */

typedef struct {
    HvPKind kind;
    int b;
    int64_t i;
    const char *s;
    uint32_t s_len;
    uint32_t *child; /* an array's values, a dictionary's keys then its values, by number */
    uint32_t nchild;
} PObj;

typedef struct {
    PObj *o;
    uint32_t n, cap;
    int err;
} PObjs;

static uint32_t push_obj(PObjs *os, const PObj *o) {
    if (os->err) return 0;
    if (os->n == os->cap) {
        uint32_t cap = os->cap ? os->cap * 2 : 16;
        PObj *made = realloc(os->o, cap * sizeof *made);
        if (!made) {
            os->err = 1;
            return 0;
        }
        os->o = made, os->cap = cap;
    }
    os->o[os->n] = *o;
    return os->n++;
}

static uint32_t push_str(PObjs *os, const char *s) {
    PObj o = {.kind = HV_P_STR, .s = s, .s_len = (uint32_t)strlen(s)};
    return push_obj(os, &o);
}

static uint32_t flatten(const HvPVal *v, PObjs *os) {
    PObj o;
    memset(&o, 0, sizeof o);
    o.kind = v->kind;
    if (v->kind == HV_P_BOOL) o.b = v->b;
    else if (v->kind == HV_P_INT) o.i = v->i;
    else if (v->kind == HV_P_STR) o.s = v->s, o.s_len = v->s_len;
    else {
        /* the container is numbered before what it holds; its children's numbers are patched in
           once the walk below has numbered them */
        uint32_t num = push_obj(os, &o);
        if (os->err) return num;
        uint32_t *child = malloc(v->n ? v->n * 2 * sizeof *child : sizeof *child);
        if (!child) {
            os->err = 1;
            return num;
        }
        if (v->kind == HV_P_ARR) {
            for (uint32_t k = 0; k < v->n; k++) child[k] = flatten(v->items[k], os);
            o.nchild = v->n;
        } else {
            for (uint32_t k = 0; k < v->n; k++) child[k] = push_str(os, v->keys[k]);
            for (uint32_t k = 0; k < v->n; k++) child[v->n + k] = flatten(v->vals[k], os);
            o.nchild = v->n * 2;
        }
        if (!os->err) os->o[num].child = child, os->o[num].nchild = o.nchild;
        else free(child); /* the walk failed: nothing reads this tree's numbers */
        return num;
    }
    return push_obj(os, &o);
}

typedef struct {
    uint8_t *b;
    uint32_t cap, len;
    int err;
} Buf;

static void put(Buf *b, const void *p, uint32_t n) {
    if (b->err) return;
    if (n > b->cap - b->len) {
        b->err = 1;
        return;
    }
    memcpy(b->b + b->len, p, n);
    b->len += n;
}

static void put_be(Buf *b, uint64_t v, unsigned w) {
    uint8_t t[8];
    for (unsigned i = 0; i < w; i++) t[i] = (uint8_t)(v >> (8 * (w - 1 - i)));
    put(b, t, w);
}

/* The fewest bytes of 1, 2, 4 and 8 that hold v unsigned. */
static unsigned width(uint64_t v) {
    return v <= 0xff ? 1 : v <= 0xffff ? 2 : v <= 0xffffffffull ? 4 : 8;
}

static void put_int_obj(Buf *b, int64_t i) {
    if (i < 0) {
        put_be(b, 0x13, 1);
        put_be(b, (uint64_t)i, 8);
        return;
    }
    uint64_t u = (uint64_t)i;
    unsigned w = width(u);
    put_be(b, 0x10 | (w == 1 ? 0 : w == 2 ? 1 : w == 4 ? 2 : 3), 1);
    put_be(b, u, w);
}

/* A marker of kind for count items: in the marker under 15, else an integer object after it. */
static void put_count(Buf *b, uint8_t kind, uint32_t count) {
    if (count < 15) {
        put_be(b, kind | count, 1);
        return;
    }
    put_be(b, kind | 0xf, 1);
    put_int_obj(b, count);
}

static int all_ascii(const char *s, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        if ((unsigned char)s[i] >= 0x80) return 0;
    return 1;
}

/* The UTF-16 units s's bytes encode. */
static uint32_t utf16_units(const char *s, uint32_t len) {
    uint32_t units = 0;
    for (uint32_t i = 0; i < len;) {
        unsigned char c = (unsigned char)s[i];
        unsigned take = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        units += take == 4 ? 2 : 1;
        i += take;
    }
    return units;
}

static void put_obj(Buf *b, const PObj *o, unsigned ref_w) {
    switch (o->kind) {
    case HV_P_BOOL:
        put_be(b, o->b ? 0x09 : 0x08, 1);
        return;
    case HV_P_INT:
        put_int_obj(b, o->i);
        return;
    case HV_P_STR:
        if (all_ascii(o->s, o->s_len)) {
            put_count(b, 0x50, o->s_len);
            put(b, o->s, o->s_len);
            return;
        }
        put_count(b, 0x60, utf16_units(o->s, o->s_len));
        /* every parameter here is ASCII; the UTF-16 walk is for a string that is not */
        for (uint32_t i = 0; i < o->s_len;) {
            unsigned char c = (unsigned char)o->s[i];
            if (c < 0x80) {
                put_be(b, c, 2);
                i++;
            } else {
                /* one 2-byte sequence or a surrogate pair, as UTF-8's leading byte says */
                uint32_t cp = c < 0xe0 ? (c & 0x1f) : c < 0xf0 ? (c & 0x0f) : (c & 0x07);
                unsigned take = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
                for (unsigned k = 1; k < take && i + k < o->s_len; k++)
                    cp = cp << 6 | ((unsigned char)o->s[i + k] & 0x3f);
                i += take;
                if (cp < 0x10000) {
                    put_be(b, cp, 2);
                } else {
                    cp -= 0x10000;
                    put_be(b, 0xd800 | (cp >> 10), 2);
                    put_be(b, 0xdc00 | (cp & 0x3ff), 2);
                }
            }
        }
        return;
    case HV_P_ARR:
        put_count(b, 0xa0, o->nchild);
        for (uint32_t k = 0; k < o->nchild; k++) put_be(b, o->child[k], ref_w);
        return;
    case HV_P_DICT:
        put_count(b, 0xd0, o->nchild / 2);
        for (uint32_t k = 0; k < o->nchild; k++) put_be(b, o->child[k], ref_w);
        return;
    }
}

static void free_objs(PObjs *os) {
    for (uint32_t i = 0; i < os->n; i++) free(os->o[i].child);
    free(os->o);
}

uint32_t hv_p_encode(const HvPVal *top, uint8_t *out, uint32_t cap) {
    PObjs os = {0};
    flatten(top, &os); /* the top value is object 0; the count is what the walk made */
    uint32_t count = os.n;
    if (os.err) {
        free_objs(&os);
        return 0;
    }
    Buf b = {out, cap, 0, 0};
    put(&b, "bplist00", 8);
    uint32_t *offsets = malloc(count * sizeof *offsets);
    if (!offsets) {
        free_objs(&os);
        return 0;
    }
    unsigned ref_w = width(count ? count - 1 : 0);
    for (uint32_t i = 0; i < count; i++) {
        offsets[i] = b.len;
        put_obj(&b, &os.o[i], ref_w);
    }
    uint32_t table = b.len;
    unsigned off_w = width(table);
    for (uint32_t i = 0; i < count; i++) put_be(&b, offsets[i], off_w);
    static const uint8_t zeros[6] = {0};
    put(&b, zeros, 6);
    put_be(&b, off_w, 1);
    put_be(&b, ref_w, 1);
    put_be(&b, count, 8);
    put_be(&b, 0, 8); /* the top object's number */
    put_be(&b, table, 8);
    free(offsets);
    free_objs(&os);
    return b.err ? 0 : b.len;
}

/* The reader: only as much as the device needs of a bplist00, which is the top value where it is
   a string (the protocol's `,key` and `,val`). */

static uint64_t read_be(const uint8_t *p, unsigned w) {
    uint64_t v = 0;
    for (unsigned i = 0; i < w; i++) v = v << 8 | p[i];
    return v;
}

/* The integer object at p: its value and the bytes it takes, in *used. 0 when it is not one. */
static int read_int(const uint8_t *p, uint32_t avail, uint64_t *out, uint32_t *used) {
    if (!avail) return 0;
    unsigned w;
    switch (p[0]) {
    case 0x10: w = 1; break;
    case 0x11: w = 2; break;
    case 0x12: w = 4; break;
    case 0x13: w = 8; break;
    case 0x08: w = 0; break; /* false */
    case 0x09: w = 0; break; /* true */
    default: return 0;
    }
    if (p[0] == 0x10 || p[0] == 0x11 || p[0] == 0x12 || p[0] == 0x13) {
        if (avail < 1 + w) return 0;
        *out = read_be(p + 1, w);
        *used = 1 + w;
        return 1;
    }
    *out = p[0] == 0x09;
    *used = 1;
    return 1;
}

/* A string object at p: its bytes as text in out (a NUL added), its own length in *used. */
static int read_str(const uint8_t *p, uint32_t avail, char *out, uint32_t cap, uint32_t *used) {
    if (!avail) return 0;
    int utf16;
    if ((p[0] & 0xf0) == 0x50) utf16 = 0;
    else if ((p[0] & 0xf0) == 0x60) utf16 = 1;
    else return 0;
    uint32_t at = 1;
    uint64_t n = p[0] & 0xf;
    if (n == 0xf) { /* an integer object after the marker holds the length */
        uint64_t big;
        uint32_t used;
        if (at > avail || !read_int(p + at, avail - at, &big, &used)) return 0;
        n = big, at += used;
        if (at > avail) return 0;
    }
    if (n > UINT64_MAX / (utf16 ? 2u : 1u)) return 0;
    uint64_t bytes = utf16 ? n * 2 : n;
    if (bytes > (uint64_t)avail - at) return 0;
    uint32_t o = 0;
    for (uint64_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned c;
        if (utf16) {
            c = (unsigned)(p[at + 2 * i] << 8 | p[at + 2 * i + 1]);
            /* outside ASCII is written as `?`: the properties are ASCII, and a key that is not
               reads as no key */
            out[o++] = c < 0x80 ? (char)c : '?';
        } else {
            out[o++] = (char)p[at + i];
        }
    }
    out[o] = 0;
    *used = (uint32_t)(at + bytes);
    return 1;
}

int hv_p_top_string(const uint8_t *bytes, uint32_t len, char *out, uint32_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!bytes || len < 8 + 32 || memcmp(bytes, "bplist00", 8)) return 0;
    const uint8_t *t = bytes + len - 32; /* the trailer: 6 unused, 2 widths, 3 u64s */
    unsigned off_w = t[6], ref_w = t[7];
    if (off_w < 1 || off_w > 8 || ref_w < 1 || ref_w > 8) return 0;
    uint64_t objs = read_be(t + 8, 8), top = read_be(t + 16, 8), table = read_be(t + 24, 8);
    if (top >= objs || table >= len) return 0;
    if (top == UINT64_MAX || top + 1 > UINT64_MAX / off_w) return 0;
    uint64_t table_bytes = (top + 1) * off_w;
    if (table_bytes > (uint64_t)len - table) return 0;
    uint64_t at = read_be(bytes + table + top * off_w, off_w);
    if (at >= len) return 0;
    uint32_t used;
    return read_str(bytes + at, (uint32_t)(len - at), out, cap, &used);
}
