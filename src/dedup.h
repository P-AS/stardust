// A table shared by all workers that keeps the best candidate for each key. Two candidates have the
// same key when their rounded states match, so near-copies of one line cannot fill the beam.
#ifndef DEDUP_H
#define DEDUP_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#define DEDUP_PROBE 64

// In a loop that waits for another worker.
static inline void cpu_relax(void) {
#ifdef __x86_64__
    __builtin_ia32_pause();
#else
    __asm__ volatile("yield");
#endif
}

typedef struct {
    volatile int lock;
    volatile uint64_t key; // 0 = empty
    float reward;
} slot_t;

typedef struct {
    size_t size, item; // slots (a power of two), bytes per item
    slot_t *slots;
    char *items;
    volatile long *dropped; // candidates lost because the table was too full
} dedup_t;

static inline uint64_t hash_mix(uint64_t h, int64_t v) {
    h ^= (uint64_t)v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdULL;
    return h ^ (h >> 32);
}

static inline int64_t quantize(double v, double step) {
    return (int64_t)floor(v / step);
}

static void dedup_clear(dedup_t *d) {
    memset(d->slots, 0, d->size * sizeof *d->slots);
    *d->dropped = 0;
}

// Returns 1 when the item is now in the table, 0 when an equal or better one is already there.
static int dedup_put(dedup_t *d, uint64_t key, float reward, const void *item) {
    if (!key) key = 1;
    size_t i = key & (d->size - 1);
    for (int p = 0; p < DEDUP_PROBE; p++, i = (i + 1) & (d->size - 1)) {
        slot_t *s = &d->slots[i];
        if (s->key && s->key != key) continue;
        while (__sync_lock_test_and_set(&s->lock, 1))
            cpu_relax();
        int mine = !s->key || s->key == key, better = !s->key || reward > s->reward;
        if (mine && better) {
            memcpy(d->items + i * d->item, item, d->item);
            s->reward = reward;
            __sync_synchronize();
            s->key = key;
        }
        __sync_lock_release(&s->lock);
        if (mine) return better;
    }
    __sync_fetch_and_add(d->dropped, 1);
    return 0;
}
#endif
