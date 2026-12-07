// The memory of a scatter search: the best way found so far to reach each kind of state ("cell"),
// for the whole stage at once. Shared by all workers.
//
// A way is a chain of bursts. A burst is kept as its random seed, not its inputs: playing it again
// from the same state gives the same inputs. Bursts are only added, always after the one they start
// from; archive_clean() removes those that no cell needs any more.
#ifndef ARCHIVE_H
#define ARCHIVE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dedup.h"

#define PLACE_CAP (1 << 15) // cells listed for one place on the route; more replace random ones

typedef struct {
    uint64_t seed;
    int parent;      // the burst before it, or -1 - N: the movie's first N frames
    float prog;      // where on the movie's line it ends
    uint32_t check;  // of the state it ends in
    uint16_t n;      // frames of it that are used
    uint16_t frames; // in all, since the start
} burst_t;

typedef struct {
    volatile uint64_t key; // 0 = empty
    volatile float reward;
    int burst;
    int place;
    volatile int picks, lock;
} cell_t;

typedef struct {
    volatile long bursts, cells, dropped;
    volatile int full;
    volatile int listed[]; // by place
} counts_t;

typedef struct {
    size_t size;       // cells, a power of two
    long max_bursts;   // below 2^31
    int places, roots; // the first `roots` bursts are never removed
    cell_t *cells, *spare;
    burst_t *bursts;
    int *list;
    counts_t *c;
} archive_t;

// `alloc` gives zeroed memory that all workers share.
static void archive_init(archive_t *a, size_t size, long max_bursts, int places,
                         void *(*alloc)(size_t)) {
    *a = (archive_t){.size = size, .max_bursts = max_bursts, .places = places};
    a->cells = alloc(size * sizeof *a->cells);
    a->spare = alloc(size * sizeof *a->spare);
    a->bursts = alloc(max_bursts * sizeof *a->bursts);
    a->list = alloc((size_t)places * PLACE_CAP * sizeof *a->list);
    a->c = alloc(sizeof *a->c + places * sizeof(int));
}

// Returns its number, or -1 when there is no room.
static int archive_burst(archive_t *a, const burst_t *b) {
    if (a->c->bursts >= a->max_bursts) {
        a->c->full = 1;
        return -1;
    }
    long i = __sync_fetch_and_add(&a->c->bursts, 1);
    if (i >= a->max_bursts) {
        __sync_fetch_and_sub(&a->c->bursts, 1);
        a->c->full = 1;
        return -1;
    }
    a->bursts[i] = *b;
    return (int)i;
}

static void archive_list(archive_t *a, int place, int cell, unsigned random) {
    int n = a->c->listed[place];
    if (n < PLACE_CAP) n = __sync_fetch_and_add(&a->c->listed[place], 1);
    if (n >= PLACE_CAP) {
        a->c->listed[place] = PLACE_CAP;
        n = random % PLACE_CAP;
    }
    a->list[(size_t)place * PLACE_CAP + n] = cell;
}

// Offers a state. Returns the number of its burst when it is new or better than the one in its
// cell, else -1.
static int archive_put(archive_t *a, uint64_t key, float reward, int place, const burst_t *b,
                       unsigned random) {
    if (!key) key = 1;
    size_t i = key & (a->size - 1);
    for (int p = 0; p < DEDUP_PROBE; p++, i = (i + 1) & (a->size - 1)) {
        cell_t *c = &a->cells[i];
        uint64_t k = c->key;
        if (k && k != key) continue;
        if (k && reward <= c->reward) return -1;
        while (__sync_lock_test_and_set(&c->lock, 1))
            cpu_relax();
        int mine = !c->key || c->key == key, is_new = !c->key, n = -1;
        if (mine && (is_new || reward > c->reward)) n = archive_burst(a, b);
        if (n >= 0) {
            c->burst = n;
            c->reward = reward;
            c->picks = 0;
            if (is_new) c->place = place;
            __sync_synchronize();
            c->key = key;
        }
        __sync_lock_release(&c->lock);
        if (!mine) continue;
        if (n >= 0 && is_new) {
            // a crowded table is slow and loses states: time to clean
            if (__sync_add_and_fetch(&a->c->cells, 1) > (long)(a->size / 4 * 3)) a->c->full = 1;
            archive_list(a, place, (int)i, random);
        }
        return n;
    }
    __sync_fetch_and_add(&a->c->dropped, 1);
    return -1;
}

static int archive_by_place(const void *x, const void *y) {
    const cell_t *a = x, *b = y;
    if (a->place != b->place) return (a->place > b->place) - (a->place < b->place);
    return (a->reward < b->reward) - (a->reward > b->reward);
}

// With no workers running. Keeps the best `share` of every place's cells, then removes the bursts
// nothing needs. `keep` are burst numbers that are needed too; they are changed to the new ones.
static void archive_clean(archive_t *a, double share, int *keep, int nkeep, void *(*alloc)(size_t),
                          void (*release)(void *, size_t)) {
    size_t n = 0;
    long nb = a->c->bursts, left = 0;
    for (size_t i = 0; i < a->size; i++) // spare: first a plain list, then the new table
        if (a->cells[i].key) a->spare[n++] = a->cells[i];
    size_t bytes = (n + 1) * sizeof(cell_t), bytes_to = (nb + 1) * sizeof(int);
    cell_t *v = alloc(bytes);
    int *to = alloc(bytes_to); // 0: not needed. After counting: the new number + 1
    memcpy(v, a->spare, n * sizeof *v);
    memset(a->spare, 0, a->size * sizeof *a->spare);
    if (share < 1) {
        qsort(v, n, sizeof *v, archive_by_place);
        size_t k = 0;
        for (size_t i = 0, j; i < n; i = j) {
            for (j = i; j < n && v[j].place == v[i].place; j++) {
            }
            size_t most = (size_t)((j - i) * share) + 1;
            for (size_t m = i; m < j && m < i + most; m++)
                v[k++] = v[m];
        }
        n = k;
    }

    for (long i = 0; i < a->roots; i++)
        to[i] = 1;
    for (size_t i = 0; i < n; i++)
        to[v[i].burst] = 1;
    for (int i = 0; i < nkeep; i++)
        to[keep[i]] = 1;
    for (long i = nb - 1; i >= 0; i--) // a parent is always older
        if (to[i] && a->bursts[i].parent >= 0) to[a->bursts[i].parent] = 1;
    for (long i = 0; i < nb; i++) {
        if (!to[i]) continue;
        burst_t b = a->bursts[i];
        if (b.parent >= 0) b.parent = to[b.parent] - 1;
        a->bursts[left] = b;
        to[i] = (int)++left;
    }
    for (int i = 0; i < nkeep; i++)
        keep[i] = to[keep[i]] - 1;

    cell_t *old = a->cells;
    a->cells = a->spare;
    a->spare = old;
    a->c->bursts = left;
    a->c->cells = 0;
    a->c->full = 0;
    memset((void *)a->c->listed, 0, a->places * sizeof(int));
    unsigned random = 1;
    for (size_t i = 0; i < n; i++) {
        size_t s = v[i].key & (a->size - 1);
        int p = 0;
        while (p < DEDUP_PROBE && a->cells[s].key)
            s = (s + 1) & (a->size - 1), p++;
        if (p == DEDUP_PROBE) {
            a->c->dropped++;
            continue;
        }
        a->cells[s] = v[i];
        a->cells[s].burst = to[v[i].burst] - 1;
        a->cells[s].lock = 0;
        a->c->cells++;
        random = random * 1664525 + 1013904223;
        archive_list(a, v[i].place, (int)s, random >> 8);
    }
    release(v, bytes);
    release(to, bytes_to);
}
#endif
