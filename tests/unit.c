// Tests of the parts that do not need the game: settings files, duplicates, and the memory of
// `scatter`.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../src/config.h"
#include "../src/dedup.h"
#include "../src/archive.h"
#include "../src/presence.h"
#include <sys/stat.h>
#include <sys/un.h>

static void *shared_memory(size_t n) {
    return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
}

static dedup_t table(size_t size) {
    dedup_t d = {size, sizeof(int), shared_memory(size * sizeof(slot_t)),
                 shared_memory(size * sizeof(int)), shared_memory(4096)};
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

static void unmap(void *p, size_t n) {
    munmap(p, n);
}

static void archive_keeps_the_best(void) {
    archive_t a;
    archive_init(&a, 64, 1000, 10, shared_memory);
    burst_t root = {.parent = -1}, u = {.seed = 7, .parent = 0};
    a.roots = 1;
    assert(archive_burst(&a, &root) == 0);
    int b = archive_put(&a, 5, 1, 3, &u, 0);
    assert(b == 1 && a.counts->cells == 1 && a.counts->listed[3] == 1);
    assert(archive_put(&a, 5, .5, 3, &u, 0) < 0 && a.counts->bursts == 2); // worse: takes no room
    u.seed = 8;
    assert(archive_put(&a, 5, 2, 3, &u, 0) == 2 && a.counts->cells == 1 &&
           a.counts->listed[3] == 1);
    assert(a.bursts[a.cells[a.by_place[3 * PLACE_CAP]].burst].seed == 8);
}

static void archive_full(void) {
    archive_t a;
    archive_init(&a, 1024, 10, 1, shared_memory);
    burst_t u = {.parent = -1};
    for (int i = 1; i <= 10; i++)
        assert(archive_put(&a, i, 0, 0, &u, 0) >= 0);
    assert(!a.counts->full && archive_put(&a, 11, 0, 0, &u, 0) < 0);
    assert(a.counts->full && a.counts->cells == 10 && a.counts->bursts == 10);
}

// Every burst's seed is the sum of the steps to it, so a chain that got mixed up shows.
static void archive_check(const archive_t *a) {
    for (long i = 0; i < a->counts->bursts; i++) {
        const burst_t *b = &a->bursts[i];
        assert(b->parent < i);
        assert(b->seed == (b->parent < 0 ? 0 : a->bursts[b->parent].seed) + b->length);
    }
    long n = 0, listed = 0;
    for (size_t i = 0; i < a->size; i++) {
        const cell_t *c = &a->cells[i];
        if (!c->key) continue;
        n++;
        assert(c->burst >= 0 && c->burst < a->counts->bursts);
        assert(a->bursts[c->burst].check == (uint32_t)c->key);
    }
    for (int p = 0; p < a->places; p++)
        for (int k = 0; k < a->counts->listed[p]; k++, listed++)
            assert(a->cells[a->by_place[(size_t)p * PLACE_CAP + k]].place == p);
    assert(n == a->counts->cells && n == listed);
}

static void archive_cleaning(void) { // many processes fill it, then it is cleaned
    enum { PROCS = 8, PLACES = 20 };
    archive_t a;
    archive_init(&a, 1 << 16, 400000, PLACES, shared_memory);
    burst_t root = {.parent = -1};
    a.roots = 1;
    archive_burst(&a, &root);
    for (int p = 0; p < PROCS; p++)
        if (!fork()) {
            unsigned r = p + 1;
            for (int i = 0; i < 40000; i++) {
                r = r * 1664525 + 1013904223;
                int from = (r >> 8) % (i < 10 ? 1 : 1000 * p + i / 4 + 1);
                if (from >= a.counts->bursts || (from && !a.bursts[from].length)) from = 0;
                uint64_t key = hash_mix(3, (r >> 5) % 9000) | 1;
                burst_t u = {.parent = from, .length = 1 + r % 12, .check = (uint32_t)key};
                u.seed = a.bursts[from].seed + u.length;
                archive_put(&a, key, (r >> 12) % 1000, key % PLACES, &u, r >> 3);
            }
            _exit(0);
        }
    while (wait(NULL) > 0) {
    }
    archive_check(&a);
    long cells = a.counts->cells, bursts = a.counts->bursts;
    int keep[2] = {(int)bursts - 1, 0};
    uint64_t seed = a.bursts[keep[0]].seed;
    archive_clean(&a, 1, keep, 2, shared_memory, unmap);
    archive_check(&a);
    assert(a.counts->cells == cells && a.counts->bursts < bursts && a.bursts[keep[0]].seed == seed);
    assert(keep[1] == 0);
    archive_clean(&a, .5, keep, 1, shared_memory, unmap);
    archive_check(&a);
    assert(a.counts->cells > cells * .45 && a.counts->cells < cells * .55);
    assert(a.bursts[keep[0]].seed == seed);
}

static void presence_text(void) {
    char buffer[64];
    size_t n = presence_frame(buffer, 1, "{}");
    assert(n == 10 && !memcmp(buffer, "\1\0\0\0\2\0\0\0{}", 10));
    char out[64];
    assert(presence_escape(out, sizeof out, "a\"b\\c\n", 100) == 13 &&
           !strcmp(out, "a\\\"b\\\\c\\u000a"));
    assert(presence_escape(out, sizeof out, "abcdef", 3) == 3 && !strcmp(out, "abc"));
    assert(presence_escape(out, 4, "abcdef", 100) == 3); // too small: cut, still 0-ended
    assert(presence_escape(out, sizeof out, "a\xc3\xa9", 2) ==
           1); // not in the middle of an "e acute"
    char json[512];
    assert(presence_activity(json, sizeof json, 42, "route: \"x\"", "best", 1000, 7));
    assert(strstr(json, "\"pid\":42") && strstr(json, "\"details\":\"route: \\\"x\\\"\"") &&
           strstr(json, "\"start\":1000") && strstr(json, "\"nonce\":\"7-42\""));
    assert(!presence_activity(json, 20, 42, "a", "b", 0, 1)); // too small
    assert(!strcmp(presence_default_name("gfz1b/gfz1.conf"), "gfz1"));
}

// A pretend Discord: a child process listens on a socket, answers the handshake with READY, and
// passes on the first status it receives through a pipe.
static void presence_talks(void) {
    char dir[] = "/tmp/presence-test-XXXXXX", path[100];
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/discord-ipc-0", dir);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof address.sun_path, "%s", path);
    int server = socket(AF_UNIX, SOCK_STREAM, 0), pipes[2];
    assert(!bind(server, (struct sockaddr *)&address, sizeof address) && !listen(server, 1));
    assert(!pipe(pipes));
    if (!fork()) {
        int fd = accept(server, NULL, NULL);
        char buffer[2048], reply[256];
        ssize_t got = read(fd, buffer, sizeof buffer); // the handshake
        int ok = got > 8 && strstr(buffer + 8, "\"client_id\":\"1234\"");
        write(fd, reply, presence_frame(reply, 1, "{\"cmd\":\"DISPATCH\",\"evt\":\"READY\"}"));
        got = read(fd, buffer, sizeof buffer - 1); // the status
        buffer[got > 0 ? got : 0] = 0;
        write(pipes[1], ok ? buffer : "bad handshake", ok ? got : 13);
        _exit(0);
    }
    setenv("XDG_RUNTIME_DIR", dir, 1);
    presence_t p;
    presence_start(&p, "12x4");
    assert(!p.enabled); // not a number
    presence_start(&p, NULL);
    assert(!p.enabled);
    presence_start(&p, "1234");
    presence_update(&p, "route: test", "best: finish on frame 598");
    assert(p.ready && p.last_sent);
    char got[2048] = {0};
    assert(read(pipes[0], got, sizeof got - 1) > 8);
    assert(got[0] == 1 && strstr(got + 8, "SET_ACTIVITY") && strstr(got + 8, "route: test"));
    double sent = p.last_sent;
    presence_update(&p, "route: test", "again"); // too soon: nothing is sent
    assert(p.last_sent == sent);
    wait(NULL);
    unlink(path);
    rmdir(dir);
    // no Discord: it gives up quietly and does not try again at once
    presence_t q;
    presence_start(&q, "1234");
    setenv("XDG_RUNTIME_DIR", "/nonexistent", 1);
    setenv("TMPDIR", "/nonexistent", 1);
    presence_update(&q, "a", "b");
    assert(q.fd < 0 && q.retry_at > presence_clock());
    close(server);
}

int main(void) {
    assert(quantize(-.5, 16) == -1 && quantize(15.9, 16) == 0);
    config();
    keeps_the_best();
    full_table();
    many_processes();
    archive_keeps_the_best();
    archive_full();
    archive_cleaning();
    presence_text();
    presence_talks();
    puts("unit tests passed");
    return 0;
}
