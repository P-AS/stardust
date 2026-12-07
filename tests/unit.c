// Tests of the parts that do not need the game.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../src/config.h"
#include "../src/dedup.h"

static void *shared(size_t n) {
    return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
}

static dedup_t table(size_t size) {
    dedup_t d = {size, sizeof(int), shared(size * sizeof(slot_t)), shared(size * sizeof(int)),
                 shared(4096)};
    return d;
}

static void config(void) {
    config_t c = {0};
    assert(cfg_line(&c, "  beam = 200   # kept\n"));
    assert(cfg_line(&c, "# only a comment\n") && cfg_line(&c, "\n"));
    assert(!cfg_line(&c, "no equals sign\n"));
    assert(cfg_num(&c, "beam", 1) == 200 && cfg_num(&c, "chunk", 12) == 12);
    assert(cfg_line(&c, "beam=300") && cfg_num(&c, "beam", 1) == 300); // the later one wins
    assert(!cfg_unknown(&c));
    assert(cfg_line(&c, "baem = 5") && cfg_unknown(&c) == 1);
}

static void keeps_the_best(void) {
    dedup_t d = table(64);
    int a = 1, b = 2, c = 3;
    assert(dedup_put(&d, 5, 1.0f, &a));
    assert(!dedup_put(&d, 5, .5f, &b)); // worse
    assert(dedup_put(&d, 5, 2.0f, &c)); // better
    assert(*(int *)(d.items + 5 * d.item) == 3);
    assert(dedup_put(&d, 5 + 64, 0, &a)); // another key for the same slot gets its own
    assert(*(int *)(d.items + 6 * d.item) == 1);
    dedup_clear(&d);
    assert(dedup_put(&d, 5, -9, &b));
}

static void full_table(void) {
    dedup_t d = table(64);
    for (int i = 1; i <= 64; i++)
        assert(dedup_put(&d, i, 0, &i));
    int x = 0;
    assert(!dedup_put(&d, 1000, 9, &x) && *d.dropped == 1);
}

static void many_processes(void) { // every process offers every key; the best offer must win
    enum { KEYS = 500, PROCS = 8 };
    dedup_t d = table(4096);
    for (int p = 0; p < PROCS; p++)
        if (!fork()) {
            for (int r = 0; r < 50; r++)
                for (int k = 1; k <= KEYS; k++) {
                    int v = (k * 7 + p * 13 + r * 31) % 1000;
                    dedup_put(&d, hash_mix(1, k), v, &v);
                }
            _exit(0);
        }
    while (wait(NULL) > 0) {
    }
    int n = 0;
    for (size_t i = 0; i < d.size; i++) {
        if (!d.slots[i].key) continue;
        n++;
        assert((int)d.slots[i].reward == *(int *)(d.items + i * d.item));
    }
    assert(n == KEYS);
    for (int k = 1; k <= KEYS; k++) {
        int best = 0;
        for (int p = 0; p < PROCS; p++)
            for (int r = 0; r < 50; r++) {
                int v = (k * 7 + p * 13 + r * 31) % 1000;
                if (v > best) best = v;
            }
        assert(!dedup_put(&d, hash_mix(1, k), best, &best));
        assert(*d.dropped == 0);
    }
}

int main(void) {
    assert(quantize(-.5, 16) == -1 && quantize(15.9, 16) == 0);
    config();
    keeps_the_best();
    full_table();
    many_processes();
    puts("unit tests passed");
    return 0;
}
