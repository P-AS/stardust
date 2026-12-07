// SRB2 as a library: start it, feed it one frame of input, read the player.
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
#include "s_sound.h"
#include "i_sound.h"
#include "srb2-driver.h"
#include "srb2-input.h"

extern int Init(void);
extern const char *GetLoadError(void);
extern UINT64 chimera_state_digest(void);
void __wrap_srb2_world_update(void) {} // Chimera's memory views: not needed here

#define NBUTTON 24
#define B_JUMP (1 << 8)
#define B_SPIN (1 << 9)
#define FX(v) ((v) / 65536.0)

// One frame, as in a Chimera movie. movie.bin is an array of these.
typedef struct {
    int fw, side, turn, aim, btn;
} input_t;

static volatile int g_frame; // frames played since power-on

static double now(void) { // not clock_gettime(): the vdso keeps data in a protected page
    struct timespec t;
    snap_syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&t, 0);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void step(input_t i) {
    for (int b = 0; b < NBUTTON; b++)
        srb2_input_set_button(b, i.btn >> b & 1);
    srb2_input_set_axis(0, i.fw);
    srb2_input_set_axis(1, i.side);
    srb2_input_set_axis(2, i.turn);
    srb2_input_set_axis(3, i.aim);
    srb2_frame();
    g_frame++;
}

static input_t *load_movie(const char *path, int *n) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long bytes = ftell(f);
    rewind(f);
    input_t *m = shared(bytes + sizeof *m);
    *n = fread(m, sizeof *m, bytes / sizeof *m, f);
    fclose(f);
    return m;
}

// open(), not fopen(): the core replaces stdio's for writing, so nothing would reach the disk.
static int save_inputs(const char *dir, const input_t *in, int n) {
    char path[4096];
    snprintf(path, sizeof path, "%s/best.bin", dir);
    ssize_t bytes = n * sizeof *in;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, in, bytes) == bytes;
    if (fd >= 0) ok &= !close(fd);
    printf(ok ? "saved %s\n" : "NOT SAVED: %s\n", path);
    return ok;
}

// The work folder holds the pk3 files (or links to them) and "settings", the project's core
// settings.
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

// Call once the start frame is reached, before any savestate.
static void headless(void) {
    files_own();
    nodrawers = true;
    sound_disabled = true;
}

// What the game allows a real controller: forward and side inside a circle of radius 50.
static int legal(input_t i) {
    return i.fw * i.fw + i.side * i.side <= 50 * 50;
}

typedef struct {
    double x, y, z, mx, my, mz, v;
    int ground, exiting, dead, hurt;
    int shoes; // tics of speed shoes left
    unsigned flags;
    unsigned short ang;
} pstate_t;

static pstate_t player_state(void) {
    pstate_t s = {0};
    player_t *p = &players[consoleplayer];
    mobj_t *m = p->mo;
    if (!m || gamestate != GS_LEVEL) {
        s.dead = 1;
        return s;
    }
    s.x = FX(m->x), s.y = FX(m->y), s.z = FX(m->z);
    s.mx = FX(m->momx), s.my = FX(m->momy), s.mz = FX(m->momz);
    s.v = hypot(s.mx, s.my);
    s.ground = P_IsObjectOnGround(m) != 0;
    s.flags = p->pflags;
    s.ang = m->angle >> 16;
    s.exiting = p->exiting != 0;
    s.dead = p->playerstate != PST_LIVE;
    s.hurt = p->powers[pw_flashing] != 0;
    s.shoes = p->powers[pw_sneakers];
    return s;
}

// Random numbers. The state is in shared memory, so a savestate does not rewind it.
static unsigned long long *g_rng;
static void rng_seed(unsigned long long s) {
    if (!g_rng) g_rng = shared(4096);
    *g_rng = (s + 1) * 0x9E3779B97F4A7C15ULL | 1;
    for (int i = 0; i < 20; i++)
        *g_rng ^= *g_rng << 13, *g_rng ^= *g_rng >> 7, *g_rng ^= *g_rng << 17;
}
static unsigned rnd(void) {
    *g_rng ^= *g_rng << 13;
    *g_rng ^= *g_rng >> 7;
    *g_rng ^= *g_rng << 17;
    return *g_rng >> 16;
}
static double uniform(double a, double b) {
    return a + (b - a) * (rnd() / 4294967296.0);
}
static int irand(int a, int b) {
    return a + rnd() % (b - a + 1);
}
static int chance(double p) {
    return uniform(0, 1) < p;
}
#endif
