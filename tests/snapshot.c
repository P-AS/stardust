// Does loading a savestate bring back exactly the same game? Plays some sets of inputs without
// savestates first. Then it plays them again, loading the savestate before each, and compares the
// game's digest (a number made from its whole state) on every frame.
//
//   snapshot <work> <movie.bin> <frame to take the savestate on>
#include <sys/wait.h>
#include "../src/engine.h"

enum { FRAMES = 120, SETS = 8 }; // frames per set of inputs, and number of sets

// Set 0 is the movie's own inputs; the others are random.
static void make_inputs(input_t *inputs, int set, const input_t *movie) {
    if (!set) {
        memcpy(inputs, movie, FRAMES * sizeof *inputs);
        return;
    }
    random_seed(777 + set);
    for (int i = 0; i < FRAMES; i++)
        inputs[i] = (input_t){random_int(0, 50), 0, i % 7 ? 0 : (short)random_bits(), 0,
                              (i / 9 % 3 ? 0 : B_JUMP) | (i / 20 % 5 ? 0 : B_SPIN)};
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    if (argc < 4) {
        fprintf(stderr, "usage: snapshot <work> <movie.bin> <frame>\n");
        return 1;
    }
    int n, at = atoi(argv[3]), *failed = shared_memory(4096);
    input_t *movie = load_movie(argv[2], &n), *inputs = shared_memory(sizeof *inputs * FRAMES);
    if (at + FRAMES > n) {
        fprintf(stderr, "the movie ends too early\n");
        return 1;
    }
    UINT64 *want = shared_memory(sizeof *want * SETS * FRAMES);
    start_game(argv[1]);
    while (g_frame < at && g_frame < n)
        play_frame(movie[g_frame]);
    go_headless();
    for (int set = 0; set < SETS; set++) {
        make_inputs(inputs, set, movie + at);
        if (!fork()) {
            for (int i = 0; i < FRAMES; i++)
                play_frame(inputs[i]), want[set * FRAMES + i] = chimera_state_digest();
            _exit(0);
        }
        wait(NULL);
    }
    snap_alloc();
    snap_take();
    for (int load = 0; load < 3 * SETS; load++) {
        int set = load * 5 % SETS;
        make_inputs(inputs, set, movie + at);
        for (int i = 0; i < FRAMES; i++) {
            play_frame(inputs[i]);
            if (chimera_state_digest() != want[set * FRAMES + i]) {
                dprintf(1, "restore %d: differs after %d frames\n", load, i + 1);
                ++*failed;
                break;
            }
        }
        snap_load();
    }
    dprintf(1,
            *failed ? "snapshot test FAILED at frame %d\n" : "snapshot test passed at frame %d\n",
            at);
    _exit(*failed != 0);
}
