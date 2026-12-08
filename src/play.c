// Plays a movie from power-on, without savestates, and reports when each stage starts and ends and
// how many inputs are not legal. This is the final check of a result before it goes into Chimera.
//
//   play <work> <movie.bin> [first frame to print] [last]
//
// With frame numbers, it also prints the player's position and momentum on those frames.
#include "engine.h"

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: play <work> <movie.bin> [first frame to print] [last]\n");
        return 1;
    }
    int n, from = argc > 3 ? atoi(argv[3]) : 1 << 30, to = argc > 4 ? atoi(argv[4]) : 1 << 30;
    input_t *movie = load_movie(argv[2], &n);
    start_game(argv[1]);
    int map = 0, was_exiting = 0, illegal = 0;
    for (int frame = 0; frame < n; frame++) {
        if (!legal(movie[frame])) illegal++;
        play_frame(movie[frame]);
        player_state_t state = player_state();
        if (gamestate == GS_LEVEL && gamemap != map && leveltime > 0) {
            map = gamemap;
            dprintf(1, "frame %d: map %d runs (frame - level time = %d)\n", frame + 1, map,
                    frame + 1 - (int)leveltime);
        }
        if (state.exiting && !was_exiting)
            dprintf(1, "frame %d: map %d finished, level time %d\n", frame + 1, gamemap,
                    (int)leveltime);
        was_exiting = state.exiting;
        if (frame + 1 >= from && frame + 1 <= to)
            dprintf(1, "%d map %d lt %d pos %.2f %.2f %.2f mom %.2f %.2f %.2f flags %x\n",
                    frame + 1, gamemap, (int)leveltime, state.x, state.y, state.z, state.momx,
                    state.momy, state.momz, state.flags);
    }
    dprintf(1, "%d frames, %d inputs outside the legal circle, digest %016llx\n", n, illegal,
            (unsigned long long)chimera_state_digest());
    _exit(illegal != 0);
}
