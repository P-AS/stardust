// Runs SRB2 inside our own program: start the game, play one frame of input, look at the player.
//
// This is the same game code that Chimera runs, so the same inputs give the same result there.
#ifndef ENGINE_H
#define ENGINE_H
#include <math.h>
#include <time.h>
#include "snap.h"
#include "files.h"
#include "doomdef.h"
#include "doomstat.h"
#include "p_local.h"
#include "p_tick.h"
#include "g_game.h"
#include "r_state.h"
#include "r_skins.h"
#include "s_sound.h"
#include "i_sound.h"
#include "srb2-driver.h"
#include "srb2-input.h"

extern int Init(void);
extern const char *GetLoadError(void);
extern UINT64 chimera_state_digest(void);
// The core calls this every frame to fill Chimera's memory views. Not needed here, so it does
// nothing.
void __wrap_srb2_world_update(void) {}

#define NBUTTON 24      // buttons in a Chimera movie of this core
#define B_JUMP (1 << 8) // Jump is button 8, counted from 0
#define B_SPIN (1 << 9)

// SRB2 stores positions and speeds as whole numbers, 65536 for one map unit. This gives map units.
#define UNITS(v) ((v) / 65536.0)

// One frame of input, as in a Chimera movie. A movie.bin file is a list of these.
typedef struct {
    int forward, side; // -50 to 50
    int turn, aim;     // how far the view turns on this frame; a full circle is 65536
    int buttons;       // one bit per button, such as B_JUMP
} input_t;

static volatile int g_frame; // frames played since power-on

// The time in seconds, for measuring how long something took. It asks the kernel directly, because
// the usual clock_gettime() reads memory that snap_take() has made read-only.
static double now(void) {
    struct timespec t;
    snap_syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&t, 0);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

// Plays one frame of the game with this input.
static void play_frame(input_t input) {
    for (int button = 0; button < NBUTTON; button++)
        srb2_input_set_button(button, input.buttons >> button & 1);
    srb2_input_set_axis(0, input.forward);
    srb2_input_set_axis(1, input.side);
    srb2_input_set_axis(2, input.turn);
    srb2_input_set_axis(3, input.aim);
    srb2_frame();
    g_frame++;
}

// Reads a movie.bin file. `n` becomes its number of frames.
static input_t *load_movie(const char *path, int *n) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        exit(1);
    }
    fseek(file, 0, SEEK_END);
    long bytes = ftell(file);
    rewind(file);
    input_t *movie = shared_memory(bytes + sizeof *movie);
    *n = fread(movie, sizeof *movie, bytes / sizeof *movie, file);
    fclose(file);
    return movie;
}

// Writes the inputs to the file `name` in the folder `dir`. Uses open(), not fopen(): the core
// replaces fopen() for writing, and nothing would reach the disk.
static int save_inputs_as(const char *dir, const char *name, const input_t *inputs, int n) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    ssize_t bytes = n * sizeof *inputs;
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = file >= 0 && write(file, inputs, bytes) == bytes;
    if (file >= 0) ok &= !close(file);
    printf(ok ? "saved %s\n" : "NOT SAVED: %s\n", path);
    return ok;
}

// Writes the inputs to best.bin in the folder `dir`.
static int save_inputs(const char *dir, const input_t *inputs, int n) {
    return save_inputs_as(dir, "best.bin", inputs, n);
}

// Starts the game from power-on. The work folder holds the pk3 files (or links to them) and
// "settings", the core's settings from the Chimera project.
static void start_game(const char *work) {
    dprintf(1, "core: %s\n", CORE_VERSION);
    if (chdir(work)) {
        perror(work);
        exit(1);
    }
    if (!Init()) {
        dprintf(2, "the game did not start: %s\n", GetLoadError());
        exit(1);
    }
}

// Turns off drawing and sound, which a search does not need. Call it when the frame to search from
// is reached, before the first savestate.
static void go_headless(void) {
    files_own();
    nodrawers = true;
    sound_disabled = true;
}

// Could a real controller give this input? The game only allows forward and side inside a circle of
// radius 50, so full forward and full side together are not possible.
static int legal(input_t input) {
    return input.forward * input.forward + input.side * input.side <= 50 * 50;
}

// What the searches look at to judge how the player is doing. Distances are in map units.
typedef struct {
    double x, y, z;
    double momx, momy, momz; // momentum: units moved per frame in each direction
    double speed;            // horizontal speed, units per frame
    int ground;              // standing on something
    int exiting;             // has finished the stage
    int dead;                // also set when there is no player, for example between stages
    int hurt;                // blinking after being hit
    int shoes;               // frames of speed shoes left
    unsigned flags;          // the game's player flags (PF_...): jumping, spinning and so on
    unsigned short angle;    // the way the player faces; a full circle is 65536
    // Metal Sonic's dash mode, counted in tics: the game's counter (1 a tic at speed 30 or more, up
    // to 108; dash mode starts at 105), plus the ground tics in dash mode that raised his top speed
    // (0.2 a tic, from 36 up to 72: up to 180 more). 0 for a character without dash mode.
    double dash_tics;
} player_state_t;

static player_state_t player_state(void) {
    player_state_t s = {0};
    player_t *player = &players[consoleplayer];
    mobj_t *body = player->mo;
    if (!body || gamestate != GS_LEVEL) {
        s.dead = 1;
        return s;
    }
    s.x = UNITS(body->x), s.y = UNITS(body->y), s.z = UNITS(body->z);
    s.momx = UNITS(body->momx), s.momy = UNITS(body->momy), s.momz = UNITS(body->momz);
    s.speed = hypot(s.momx, s.momy);
    s.ground = P_IsObjectOnGround(body) != 0;
    s.flags = player->pflags;
    s.angle = body->angle >> 16;
    s.exiting = player->exiting != 0;
    s.dead = player->playerstate != PST_LIVE;
    s.hurt = player->powers[pw_flashing] != 0;
    s.shoes = player->powers[pw_sneakers];
    if (player->charflags & SF_DASHMODE)
        s.dash_tics = (player->dashmode < DASHMODE_MAX ? player->dashmode : DASHMODE_MAX) +
                      UNITS(player->normalspeed - skins[player->skin]->normalspeed) / .2;
    return s;
}

// ---- random numbers ----------------------------------------------------------------------------
//
// For choosing what to try; they have nothing to do with the game's own random numbers. The same
// seed always gives the same numbers. The generator is in shared memory, which loading a savestate
// does not rewind: otherwise every attempt would try the same thing again.

static unsigned long long *g_random;

// Starts the generator from a seed.
static void random_seed(unsigned long long seed) {
    if (!g_random) g_random = shared_memory(4096);
    *g_random = (seed + 1) * 0x9E3779B97F4A7C15ULL | 1;
    for (int i = 0; i < 20; i++)
        *g_random ^= *g_random << 13, *g_random ^= *g_random >> 7, *g_random ^= *g_random << 17;
}
// A random whole number, 32 bits.
static unsigned random_bits(void) {
    *g_random ^= *g_random << 13;
    *g_random ^= *g_random >> 7;
    *g_random ^= *g_random << 17;
    return *g_random >> 16;
}
// A random number from a to b, with a fraction.
static double random_between(double a, double b) {
    return a + (b - a) * (random_bits() / 4294967296.0);
}
// A random whole number from a to b, both included.
static int random_int(int a, int b) {
    return a + random_bits() % (b - a + 1);
}
// Yes or no. `p` is the chance of a yes: 0 is never, 1 is always.
static int chance(double p) {
    return random_between(0, 1) < p;
}
#endif
