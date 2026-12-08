// Removes duplicates ("dedup"). Many attempts end in almost the same state. Keeping them all would
// fill the search with copies of one idea, so of each group only the best is kept.
//
// Every result gets a key: a number made from its rounded position, momentum and so on. Results
// with the same key count as the same. The table has one slot per key and is shared by all workers.
#ifndef DEDUP_H
#define DEDUP_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#define DEDUP_PROBE 64 // slots to try before giving up

// Tells the processor that this loop is only waiting for another worker.
static inline void cpu_relax(void) {
#ifdef __x86_64__
    __builtin_ia32_pause();
#else
    __asm__ volatile("yield");
#endif
}

typedef struct {
    volatile int lock;     // 1 while a worker changes this slot
    volatile uint64_t key; // 0: empty
    float reward;          // how good the result in it is; higher is better
} slot_t;

typedef struct {
    size_t size; // number of slots, a power of two
    size_t item; // bytes per result
    slot_t *slots;
    char *items;            // the results themselves, in the order of the slots
    volatile long *dropped; // results lost because the table was too full
} dedup_t;

// Mixes one more value into a key. Different values almost always give different keys.
static inline uint64_t hash_mix(uint64_t h, int64_t v) {
    h ^= (uint64_t)v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdULL;
    return h ^ (h >> 32);
}

// Rounds down to a multiple of `step`, and returns which multiple. With a step of 16, everything
// from 32 up to 48 gives 2, so positions that close together count as the same.
static inline int64_t quantize(double v, double step) {
    return (int64_t)floor(v / step);
}

static void dedup_clear(dedup_t *table) {
    memset(table->slots, 0, table->size * sizeof *table->slots);
    *table->dropped = 0;
}

// Offers a result to the table. Returns 1 when it is now in there, 0 when one that is as good or
// better already is. A key's slot may be taken by another key; then the next ones are tried.
static int dedup_put(dedup_t *table, uint64_t key, float reward, const void *item) {
    if (!key) key = 1;
    size_t i = key & (table->size - 1);
    for (int tries = 0; tries < DEDUP_PROBE; tries++, i = (i + 1) & (table->size - 1)) {
        slot_t *slot = &table->slots[i];
        if (slot->key && slot->key != key) continue;
        while (__sync_lock_test_and_set(&slot->lock, 1))
            cpu_relax();
        int mine = !slot->key || slot->key == key, better = !slot->key || reward > slot->reward;
        if (mine && better) {
            memcpy(table->items + i * table->item, item, table->item);
            slot->reward = reward;
            __sync_synchronize();
            slot->key = key;
        }
        __sync_lock_release(&slot->lock);
        if (mine) return better;
    }
    __sync_fetch_and_add(table->dropped, 1);
    return 0;
}
#endif
