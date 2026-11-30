// SPDX-License-Identifier: AGPL-3.0-or-later
// PreloadedUserSettings.guild_folders out of user_settings_proto (guild_folders.h).
#include "guild_folders.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+' || c == '-')
        return 62;
    if (c == '/' || c == '_')
        return 63;
    return -1;
}

long gf_base64(const char *in, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; in && *in && *in != '='; in++) {
        const int v = b64_value(*in);
        if (v < 0)
            return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap)
                return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (long)n;
}

// ---- protobuf wire format: just what these messages use ----
typedef struct {
    const uint8_t *p, *end;
} reader;

static int varint(reader *r, uint64_t *out)
{
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (r->p >= r->end)
            return -1;
        const uint8_t b = *r->p++;
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            *out = v;
            return 0;
        }
    }
    return -1;
}

static int fixed64(reader *r, uint64_t *out)
{
    if (r->end - r->p < 8)
        return -1;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | r->p[i]; // little endian
    r->p += 8;
    *out = v;
    return 0;
}

// The next field's number and wire type; for wire type 2 also its bytes (sub). -1 at a bad field.
static int field(reader *r, uint32_t *number, int *wire, reader *sub, uint64_t *scalar)
{
    uint64_t key;
    if (varint(r, &key) != 0 || (key >> 3) == 0 || (key >> 3) > UINT32_MAX)
        return -1;
    *number = (uint32_t)(key >> 3);
    *wire = (int)(key & 7);
    switch (*wire) {
    case 0:
        return varint(r, scalar);
    case 1:
        return fixed64(r, scalar);
    case 2: {
        uint64_t len;
        if (varint(r, &len) != 0 || len > (uint64_t)(r->end - r->p))
            return -1;
        sub->p = r->p;
        sub->end = r->p + len;
        r->p += len;
        return 0;
    }
    case 5:
        if (r->end - r->p < 4)
            return -1;
        *scalar = (uint64_t)r->p[0] | (uint64_t)r->p[1] << 8 | (uint64_t)r->p[2] << 16 | (uint64_t)r->p[3] << 24;
        r->p += 4;
        return 0;
    default:
        return -1; // groups (3, 4) are not used by these messages
    }
}

// A google.protobuf wrapper (Int64Value, UInt64Value: field 1 varint). Absent value = 0.
static int wrapped_varint(reader w, uint64_t *out)
{
    *out = 0;
    uint32_t number;
    int wire;
    reader sub;
    uint64_t v;
    while (w.p < w.end) {
        if (field(&w, &number, &wire, &sub, &v) != 0)
            return -1;
        if (number == 1 && wire == 0)
            *out = v;
    }
    return 0;
}

// StringValue: field 1 bytes.
static int wrapped_string(reader w, char *out, size_t cap)
{
    out[0] = 0;
    uint32_t number;
    int wire;
    reader sub;
    uint64_t v;
    while (w.p < w.end) {
        if (field(&w, &number, &wire, &sub, &v) != 0)
            return -1;
        if (number == 1 && wire == 2) {
            size_t n = (size_t)(sub.end - sub.p);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, sub.p, n);
            out[n] = 0;
        }
    }
    return 0;
}

static void add_id(char (*list)[GF_ID], int *n, uint64_t id)
{
    if (*n < GF_MAX_GUILDS && id)
        snprintf(list[(*n)++], GF_ID, "%" PRIu64, id);
}

// repeated fixed64: packed (wire 2) as clients write it, or one per field (wire 1).
static int ids(int wire, reader sub, uint64_t scalar, char (*list)[GF_ID], int *n)
{
    if (wire == 1) {
        add_id(list, n, scalar);
        return 0;
    }
    if (wire != 2 || (sub.end - sub.p) % 8)
        return -1;
    uint64_t v;
    while (sub.p < sub.end) {
        fixed64(&sub, &v);
        add_id(list, n, v);
    }
    return 0;
}

static int folder(reader r, gf_settings *out)
{
    if (out->nfolders >= GF_MAX_FOLDERS)
        return 0; // ponytail: past 128 folders the rest keep READY's order
    gf_folder *f = &out->folders[out->nfolders];
    memset(f, 0, sizeof *f);
    f->first = out->nguilds;
    uint32_t number;
    int wire;
    reader sub = {0};
    uint64_t v = 0;
    while (r.p < r.end) {
        if (field(&r, &number, &wire, &sub, &v) != 0)
            return -1;
        if (number == 1 && ids(wire, sub, v, out->guilds, &out->nguilds) != 0)
            return -1;
        if (number == 2 && wire == 2) {
            if (wrapped_varint(sub, &v) != 0)
                return -1;
            f->has_id = 1;
            f->id = (int64_t)v;
        }
        if (number == 3 && wire == 2) {
            if (wrapped_string(sub, f->name, sizeof f->name) != 0)
                return -1;
            f->has_name = 1;
        }
        if (number == 4 && wire == 2) {
            if (wrapped_varint(sub, &v) != 0)
                return -1;
            f->has_color = 1;
            f->color = (uint32_t)(v & 0xffffff);
        }
    }
    f->count = out->nguilds - f->first;
    out->nfolders++;
    return 0;
}

int gf_parse(const uint8_t *proto, size_t n, gf_settings *out)
{
    memset(out, 0, sizeof *out);
    reader r = {proto, proto + n};
    uint32_t number;
    int wire, found = 0;
    reader sub = {0};
    uint64_t v = 0;
    while (r.p < r.end) {
        if (field(&r, &number, &wire, &sub, &v) != 0)
            return -1;
        if (number != 14 || wire != 2)
            continue; // other settings
        found = 1;
        reader g = sub;
        reader item = {0};
        while (g.p < g.end) {
            if (field(&g, &number, &wire, &item, &v) != 0)
                return -1;
            if (number == 1 && wire == 2 && folder(item, out) != 0)
                return -1;
            if (number == 2 && ids(wire, item, v, out->positions, &out->npositions) != 0)
                return -1;
        }
    }
    return found;
}

int gf_parse_base64(const char *b64, gf_settings *out)
{
    if (!b64)
        return 0;
    const size_t cap = strlen(b64) * 3 / 4 + 3;
    uint8_t *bin = malloc(cap);
    if (!bin)
        return -1;
    const long n = gf_base64(b64, bin, cap);
    const int r = n < 0 ? -1 : gf_parse(bin, (size_t)n, out);
    free(bin);
    return r;
}

cJSON *gf_json(const gf_settings *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *folders = cJSON_AddArrayToObject(o, "folders");
    char id[32];
    for (int i = 0; i < s->nfolders; i++) {
        const gf_folder *f = &s->folders[i];
        cJSON *of = cJSON_CreateObject();
        if (f->has_id) {
            snprintf(id, sizeof id, "%" PRId64, f->id);
            cJSON_AddStringToObject(of, "id", id);
        } else
            cJSON_AddNullToObject(of, "id");
        if (f->has_name && f->name[0])
            cJSON_AddStringToObject(of, "name", f->name);
        else
            cJSON_AddNullToObject(of, "name");
        if (f->has_color)
            cJSON_AddNumberToObject(of, "color", f->color);
        else
            cJSON_AddNullToObject(of, "color");
        cJSON *guilds = cJSON_AddArrayToObject(of, "guilds");
        for (int g = f->first; g < f->first + f->count; g++)
            cJSON_AddItemToArray(guilds, cJSON_CreateString(s->guilds[g]));
        cJSON_AddItemToArray(folders, of);
    }
    cJSON *positions = cJSON_AddArrayToObject(o, "positions");
    for (int i = 0; i < s->npositions; i++)
        cJSON_AddItemToArray(positions, cJSON_CreateString(s->positions[i]));
    return o;
}
