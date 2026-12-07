// Plays a movie from power-on, without savestates, and reports what happened: the final check of a
// result before it goes into Chimera.
//
//   play <work> <movie.bin> [first frame to print] [last]
#include "engine.h"

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: play <work> <movie.bin> [first frame to print] [last]\n");
        return 1;
    }
    int n, from = argc > 3 ? atoi(argv[3]) : 1 << 30, to = argc > 4 ? atoi(argv[4]) : 1 << 30;
    input_t *m = load_movie(argv[2], &n);
    start_game(argv[1]);
    int map = 0, was_exiting = 0, bad = 0;
    for (int f = 0; f < n; f++) {
        if (!legal(m[f])) bad++;
        step(m[f]);
        pstate_t s = player_state();
        if (gamestate == GS_LEVEL && gamemap != map && leveltime > 0) {
            map = gamemap;
            dprintf(1, "frame %d: map %d runs (frame - level time = %d)\n", f + 1, map,
                    f + 1 - (int)leveltime);
        }
        if (s.exiting && !was_exiting)
            dprintf(1, "frame %d: map %d finished, level time %d\n", f + 1, gamemap,
                    (int)leveltime);
        was_exiting = s.exiting;
        if (f + 1 >= from && f + 1 <= to)
            dprintf(1, "%d map %d lt %d pos %.2f %.2f %.2f mom %.2f %.2f %.2f flags %x\n", f + 1,
                    gamemap, (int)leveltime, s.x, s.y, s.z, s.mx, s.my, s.mz, s.flags);
    }
    dprintf(1, "%d frames, %d inputs outside the legal circle, digest %016llx\n", n, bad,
            (unsigned long long)chimera_state_digest());
    _exit(bad != 0);
}
