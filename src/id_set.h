// ps5-discord - A throwaway set of id strings (open addressing), for passes over the account tree
// that would otherwise look each id up in a linked list: cJSON_GetObjectItem and a scan of an array
// cost as much as the list is long, which a server with hundreds of people in voice multiplies.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The set keeps pointers, not copies: build it, use it and free it under the lock that keeps the
// strings alive. Out of memory, ok is 0 and the set is incomplete: the caller decides what is safe.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char **slot;
    size_t cap, n; // cap: a power of two, 0 before the first id
    int ok;
} id_set;

static inline uint64_t idset_hash(const char *s)
{
    uint64_t h = 1469598103934665603ull; // FNV-1a
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return h ^ (h >> 29);
}

static inline void idset_init(id_set *s)
{
    memset(s, 0, sizeof *s);
    s->ok = 1;
}

static inline void idset_free(id_set *s)
{
    free(s->slot);
    memset(s, 0, sizeof *s);
}

static inline int idset_has(const id_set *s, const char *id)
{
    if (!id || !s->cap)
        return 0;
    for (size_t i = (size_t)idset_hash(id) & (s->cap - 1); s->slot[i]; i = (i + 1) & (s->cap - 1))
        if (strcmp(s->slot[i], id) == 0)
            return 1;
    return 0;
}

// 1 when id is new to the set.
static inline int idset_add(id_set *s, const char *id)
{
    if (!id || idset_has(s, id))
        return 0;
    if ((s->n + 1) * 2 > s->cap) {
        const size_t cap = s->cap ? s->cap * 2 : 256;
        const char **slot = calloc(cap, sizeof *slot);
        if (!slot) {
            s->ok = 0;
            return 0;
        }
        for (size_t k = 0; k < s->cap; k++)
            if (s->slot[k]) {
                size_t i = (size_t)idset_hash(s->slot[k]) & (cap - 1);
                while (slot[i])
                    i = (i + 1) & (cap - 1);
                slot[i] = s->slot[k];
            }
        free(s->slot);
        s->slot = slot;
        s->cap = cap;
    }
    size_t i = (size_t)idset_hash(id) & (s->cap - 1);
    while (s->slot[i])
        i = (i + 1) & (s->cap - 1);
    s->slot[i] = id;
    s->n++;
    return 1;
}
