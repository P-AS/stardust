// Does snap_load() bring back the exact state? Plays random inputs in a fresh process, then again
// and again after a restore, and compares the game's digest on every frame.
//
//   snapshot <work> <movie.bin> <frame>
#include <sys/wait.h>
#include "../src/engine.h"

enum { FRAMES = 120, SETS = 8 };

static void make(input_t *in, int set, const input_t *own) {
    if (!set) {
        memcpy(in, own, FRAMES * sizeof *in);
        return;
    }
    rng_seed(777 + set);
    for (int i = 0; i < FRAMES; i++)
        in[i] = (input_t){irand(0, 50), 0, i % 7 ? 0 : (short)rnd(), 0,
                          (i / 9 % 3 ? 0 : B_JUMP) | (i / 20 % 5 ? 0 : B_SPIN)};
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    if (argc < 4) {
        fprintf(stderr, "usage: snapshot <work> <movie.bin> <frame>\n");
        return 1;
    }
    int n, at = atoi(argv[3]), *bad = shared(4096);
    input_t *m = load_movie(argv[2], &n), *in = shared(sizeof *in * FRAMES);
    if (at + FRAMES > n) {
        fprintf(stderr, "the movie ends too early\n");
        return 1;
    }
    UINT64 *want = shared(sizeof *want * SETS * FRAMES);
    start_game(argv[1]);
    while (g_frame < at && g_frame < n)
        step(m[g_frame]);
    headless();
    for (int s = 0; s < SETS; s++) {
        make(in, s, m + at);
        if (!fork()) {
            for (int i = 0; i < FRAMES; i++)
                step(in[i]), want[s * FRAMES + i] = chimera_state_digest();
            _exit(0);
        }
        wait(NULL);
    }
    snap_alloc();
    snap_take();
    for (int r = 0; r < 3 * SETS; r++) {
        int s = r * 5 % SETS;
        make(in, s, m + at);
        for (int i = 0; i < FRAMES; i++) {
            step(in[i]);
            if (chimera_state_digest() != want[s * FRAMES + i]) {
                dprintf(1, "restore %d: differs after %d frames\n", r, i + 1);
                ++*bad;
                break;
            }
        }
        snap_load();
    }
    dprintf(1, *bad ? "snapshot test FAILED at frame %d\n" : "snapshot test passed at frame %d\n",
            at);
    _exit(*bad != 0);
}
