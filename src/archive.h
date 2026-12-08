// The memory of a `scatter` search: for every kind of state found so far, anywhere in the stage,
// the best way to get there. Shared by all workers.
//
// Cell: one kind of state. States that round to the same position, momentum and time share a cell,
// and it remembers only the best of them.
//
// Burst: a few frames of random inputs. Every way through the stage is a chain of bursts, each
// starting where the one before (its parent) ends. Only the random seed of a burst is stored, not
// its inputs, which saves a lot of memory: the same seed in the same state gives the same inputs
// again.
//
// Place: one frame of the movie's line. The cells are also listed by place, so that the search can
// choose where in the stage to go on.
//
// New bursts go at the end of the list, so a parent always comes before the bursts that start from
// it. archive_clean() removes those that no cell needs any more.
#ifndef ARCHIVE_H
#define ARCHIVE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dedup.h"

#define PLACE_CAP                                                                                  \
    (1 << 15) // most cells listed for one place; after that, new ones replace random ones

typedef struct {
    uint64_t seed;
    int parent;     // the burst before it. -1 - N: none, it starts after the movie's first N frames
    float line_pos; // where along the movie's line it ends, in frames
    uint32_t check; // a fingerprint of the state it ends in, to check replays with
    uint16_t length; // its frames
    uint16_t total;  // all frames since the start, with those of the bursts before it
} burst_t;

typedef struct {
    volatile uint64_t key; // which kind of state, see state_key(). 0: empty
    volatile float reward; // how promising its state is; higher is better
    int burst;             // the burst that ends in it
    int place;
    volatile int picks; // how often the search has gone on from here
    volatile int lock;  // 1 while a worker changes it
} cell_t;

typedef struct {
    volatile long bursts, cells; // how many are stored
    volatile long dropped;       // states lost because the table was too full
    volatile int full;           // 1: time for archive_clean()
    volatile int listed[];       // how many cells are listed, by place
} counts_t;

typedef struct {
    size_t size;     // room for cells, a power of two
    long max_bursts; // room for bursts, below 2^31
    int places;
    int roots; // the first bursts are the movie's own line; this many are never removed
    cell_t *cells;
    cell_t *spare; // a second table, for archive_clean()
    burst_t *bursts;
    int *by_place; // the lists: PLACE_CAP cell numbers for every place
    counts_t *counts;
} archive_t;

// Makes an empty archive. `alloc` gives zeroed memory that all workers share.
static void archive_init(archive_t *archive, size_t size, long max_bursts, int places,
                         void *(*alloc)(size_t)) {
    *archive = (archive_t){.size = size, .max_bursts = max_bursts, .places = places};
    archive->cells = alloc(size * sizeof *archive->cells);
    archive->spare = alloc(size * sizeof *archive->spare);
    archive->bursts = alloc(max_bursts * sizeof *archive->bursts);
    archive->by_place = alloc((size_t)places * PLACE_CAP * sizeof *archive->by_place);
    archive->counts = alloc(sizeof *archive->counts + places * sizeof(int));
}

// Adds a burst. Returns its number, or -1 when there is no room.
static int archive_burst(archive_t *archive, const burst_t *burst) {
    if (archive->counts->bursts >= archive->max_bursts) {
        archive->counts->full = 1;
        return -1;
    }
    long number = __sync_fetch_and_add(&archive->counts->bursts, 1);
    if (number >= archive->max_bursts) {
        __sync_fetch_and_sub(&archive->counts->bursts, 1);
        archive->counts->full = 1;
        return -1;
    }
    archive->bursts[number] = *burst;
    return (int)number;
}

// Adds a cell to the list of its place. `random` decides which one it replaces when the list is
// full.
static void archive_list(archive_t *archive, int place, int cell, unsigned random) {
    int position = archive->counts->listed[place];
    if (position < PLACE_CAP) position = __sync_fetch_and_add(&archive->counts->listed[place], 1);
    if (position >= PLACE_CAP) {
        archive->counts->listed[place] = PLACE_CAP;
        position = random % PLACE_CAP;
    }
    archive->by_place[(size_t)place * PLACE_CAP + position] = cell;
}

// Offers a state, which is the end of `new_burst`. If it is new or better than the one in its cell,
// it is stored, and the number of its burst is returned; otherwise -1.
static int archive_put(archive_t *archive, uint64_t key, float reward, int place,
                       const burst_t *new_burst, unsigned random) {
    if (!key) key = 1;
    size_t i = key & (archive->size - 1);
    for (int tries = 0; tries < DEDUP_PROBE; tries++, i = (i + 1) & (archive->size - 1)) {
        cell_t *cell = &archive->cells[i];
        uint64_t seen = cell->key;
        if (seen && seen != key) continue;
        if (seen && reward <= cell->reward) return -1;
        while (__sync_lock_test_and_set(&cell->lock, 1))
            cpu_relax();
        int mine = !cell->key || cell->key == key, is_new = !cell->key, burst = -1;
        if (mine && (is_new || reward > cell->reward)) burst = archive_burst(archive, new_burst);
        if (burst >= 0) {
            cell->burst = burst;
            cell->reward = reward;
            cell->picks = 0;
            if (is_new) cell->place = place;
            __sync_synchronize();
            cell->key = key;
        }
        __sync_lock_release(&cell->lock);
        if (!mine) continue;
        if (burst >= 0 && is_new) {
            // a crowded table is slow and loses states: time to clean
            if (__sync_add_and_fetch(&archive->counts->cells, 1) > (long)(archive->size / 4 * 3))
                archive->counts->full = 1;
            archive_list(archive, place, (int)i, random);
        }
        return burst;
    }
    __sync_fetch_and_add(&archive->counts->dropped, 1);
    return -1;
}

// For sorting: by place, and the best reward first.
static int archive_by_place(const void *x, const void *y) {
    const cell_t *a = x, *b = y;
    if (a->place != b->place) return (a->place > b->place) - (a->place < b->place);
    return (a->reward < b->reward) - (a->reward > b->reward);
}

// Makes room. Keeps the best `share` of the cells in every place (1 keeps them all), then removes
// the bursts nothing needs. No workers may be running. `keep` lists the numbers of other bursts
// that are still needed. Removing bursts changes the numbers of the rest, so `keep` gets the new
// ones.
static void archive_clean(archive_t *archive, double share, int *keep, int nkeep,
                          void *(*alloc)(size_t), void (*release)(void *, size_t)) {
    size_t cells = 0;
    long bursts = archive->counts->bursts, kept_bursts = 0;
    // `spare` holds a plain list of the cells for a moment, and later becomes the new table
    for (size_t i = 0; i < archive->size; i++)
        if (archive->cells[i].key) archive->spare[cells++] = archive->cells[i];
    size_t cell_bytes = (cells + 1) * sizeof(cell_t), number_bytes = (bursts + 1) * sizeof(int);
    cell_t *sorted = alloc(cell_bytes);
    int *new_number =
        alloc(number_bytes); // by burst. First 1: needed, 0: not. Later its new number + 1
    memcpy(sorted, archive->spare, cells * sizeof *sorted);
    memset(archive->spare, 0, archive->size * sizeof *archive->spare);
    if (share < 1) {
        qsort(sorted, cells, sizeof *sorted, archive_by_place);
        size_t kept = 0;
        for (size_t i = 0, end; i < cells; i = end) {
            for (end = i; end < cells && sorted[end].place == sorted[i].place; end++) {
            }
            size_t limit = (size_t)((end - i) * share) + 1;
            for (size_t from = i; from < end && from < i + limit; from++)
                sorted[kept++] = sorted[from];
        }
        cells = kept;
    }

    // which bursts are needed? Those a cell or `keep` uses, and all that come before them
    for (long i = 0; i < archive->roots; i++)
        new_number[i] = 1;
    for (size_t i = 0; i < cells; i++)
        new_number[sorted[i].burst] = 1;
    for (int i = 0; i < nkeep; i++)
        new_number[keep[i]] = 1;
    for (long i = bursts - 1; i >= 0; i--) // backwards, as a parent comes first
        if (new_number[i] && archive->bursts[i].parent >= 0)
            new_number[archive->bursts[i].parent] = 1;
    // move them together and give them their new numbers
    for (long i = 0; i < bursts; i++) {
        if (!new_number[i]) continue;
        burst_t burst = archive->bursts[i];
        if (burst.parent >= 0) burst.parent = new_number[burst.parent] - 1;
        archive->bursts[kept_bursts] = burst;
        new_number[i] = (int)++kept_bursts;
    }
    for (int i = 0; i < nkeep; i++)
        keep[i] = new_number[keep[i]] - 1;

    // build the new table of cells, and the lists
    cell_t *old = archive->cells;
    archive->cells = archive->spare;
    archive->spare = old;
    archive->counts->bursts = kept_bursts;
    archive->counts->cells = 0;
    archive->counts->full = 0;
    memset((void *)archive->counts->listed, 0, archive->places * sizeof(int));
    unsigned random = 1;
    for (size_t i = 0; i < cells; i++) {
        size_t slot = sorted[i].key & (archive->size - 1);
        int tries = 0;
        while (tries < DEDUP_PROBE && archive->cells[slot].key)
            slot = (slot + 1) & (archive->size - 1), tries++;
        if (tries == DEDUP_PROBE) {
            archive->counts->dropped++;
            continue;
        }
        archive->cells[slot] = sorted[i];
        archive->cells[slot].burst = new_number[sorted[i].burst] - 1;
        archive->cells[slot].lock = 0;
        archive->counts->cells++;
        random = random * 1664525 + 1013904223;
        archive_list(archive, sorted[i].place, (int)slot, random >> 8);
    }
    release(sorted, cell_bytes);
    release(new_number, number_bytes);
}
#endif
