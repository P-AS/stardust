// The line of a movie that already finishes the stage: where a state is along it, how far ahead,
// and attempts that start from its inputs. Shared by the searches that follow a route.
#ifndef LINE_H
#define LINE_H
#include <sys/wait.h>
#include "engine.h"
#include "config.h"
#include "dedup.h"

#define MAX_CHUNK 32
#define MAX_REF 4096

// The movie's line, one entry a frame: the state before the input, and the input.
typedef struct {
    pstate_t s;
    input_t in;
    unsigned short want; // the direction the input asks for
} ref_t;

// What every result is compared with.
typedef struct {
    volatile int nref;
    pstate_t exit_state; // where the first movie finished: the fixed yardstick for part frames
    ref_t ref[MAX_REF];
} guide_t;
static guide_t *L;

static struct {
    int chunk, goal;
    double z_weight, speed_weight, dev_weight, explore, q_pos, q_mom;
} LO;

static void line_settings(config_t *c) {
    LO.chunk = cfg_num(c, "chunk", 12);
    LO.goal = cfg_num(c, "goal", 0);
    LO.z_weight = cfg_num(c, "z_weight", .5);
    LO.speed_weight = cfg_num(c, "speed_weight", 4);
    LO.dev_weight = cfg_num(c, "dev_weight", 0);
    LO.explore = cfg_num(c, "explore", .3);
    LO.q_pos = cfg_num(c, "quantize_position", 16);
    LO.q_mom = cfg_num(c, "quantize_momentum", 2);
}

static double angle_of(unsigned short a) {
    return a * (2 * M_PI / 65536);
}
static unsigned short bam(double a) {
    return (unsigned short)(long long)floor(a * (65536 / (2 * M_PI)) + .5);
}

static int finished(const pstate_t *s, double prog) {
    return LO.goal ? prog >= LO.goal : s->exiting;
}

static int same_shoes(const pstate_t *a, const pstate_t *b) {
    enum { MARGIN = 70 }; // they may run out a little earlier or later than in the movie
    return !(a->shoes > MARGIN && !b->shoes) && !(b->shoes > MARGIN && !a->shoes);
}

// Where on the movie's line is this state? Answers in frames of the movie, with a fraction.
// Only looks near `from`, so a route that crosses itself is not confused, and only where the movie
// has speed shoes if this state has them and the other way round: skipping them is not progress.
static double progress(const pstate_t *s, double from, double *dev) {
    int lo = (int)from - 12, hi = (int)from + 3 * LO.chunk + 12, best = -1;
    if (lo < 0) lo = 0;
    if (hi > L->nref - 2) hi = L->nref - 2;
    double bd = 1e18, bt = 0;
    for (int i = lo; i <= hi; i++) {
        const pstate_t *a = &L->ref[i].s, *b = &L->ref[i + 1].s;
        if (!same_shoes(a, s)) continue;
        double dx = b->x - a->x, dy = b->y - a->y, dz = (b->z - a->z) * LO.z_weight;
        double px = s->x - a->x, py = s->y - a->y, pz = (s->z - a->z) * LO.z_weight;
        double l = dx * dx + dy * dy + dz * dz, t = l > 0 ? (px * dx + py * dy + pz * dz) / l : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        double ex = px - t * dx, ey = py - t * dy, ez = pz - t * dz,
               d = ex * ex + ey * ey + ez * ez;
        if (d < bd) bd = d, best = i, bt = t;
    }
    *dev = best < 0 ? 1e9 : sqrt(bd);
    return best < 0 ? from : best + bt;
}

static double reward(const pstate_t *s, double prog, double dev, int frames) {
    int i = (int)prog;
    const pstate_t *a = &L->ref[i].s, *b = &L->ref[i + 1].s;
    double dx = b->x - a->x, dy = b->y - a->y, l = hypot(dx, dy), gain = 0;
    if (l > 1) gain = ((s->mx - a->mx) * dx + (s->my - a->my) * dy) / l / l;
    return prog - frames + LO.speed_weight * gain - LO.dev_weight * dev / 100;
}

// The state's identity: rounded position and momentum, and what else decides how Metal moves next.
static uint64_t state_key(const pstate_t *s) {
    const player_t *p = &players[consoleplayer];
    uint64_t h = 0x1234567;
    h = hash_mix(h, quantize(s->x, LO.q_pos));
    h = hash_mix(h, quantize(s->y, LO.q_pos));
    h = hash_mix(h, quantize(s->z, LO.q_pos));
    h = hash_mix(h, quantize(s->mx, LO.q_mom));
    h = hash_mix(h, quantize(s->my, LO.q_mom));
    h = hash_mix(h, quantize(s->mz, LO.q_mom));
    h = hash_mix(h, s->flags & (PF_JUMPED | PF_SPINNING | PF_STARTDASH | PF_THOKKED | PF_JUMPDOWN |
                                PF_SPINDOWN | PF_BOUNCING | PF_SHIELDABILITY));
    h = hash_mix(h, s->ground);
    h = hash_mix(h, p->dashmode / 4);
    h = hash_mix(h, p->dashspeed >> 18);
    h = hash_mix(h, p->powers[pw_sneakers] != 0);
    return h;
}

static input_t aim_at(const pstate_t *s, double dir, int fw, int side, int btn) {
    input_t i = {fw, side, (short)(s->ang - bam(dir)), 0, btn};
    return i;
}

// ---- plans: how one chunk is played ------------------------------------------------------------

typedef struct {
    int kind;                     // 0: the movie's inputs, changed. 1: head for a point further on
    int shift, look;              // frames along the movie
    double turn0, turn1;          // added to the direction, at the chunk's start and end
    int edit[2], from[2], len[2]; // jump, spin: -1 as the movie has it, 0 up, 1 down, in a window
    int fw;                       // -1 as the movie has it
} plan_t;

static plan_t new_plan(void) {
    static const double width[] = {.3, 1.5, 6, 25, 90};
    plan_t p = {0};
    double w = width[rnd() % 5] * M_PI / 180;
    p.kind = chance(LO.explore);
    p.shift = chance(.5) ? 0 : irand(-4, 4);
    p.look = irand(2, 45);
    p.turn0 = uniform(-w, w);
    p.turn1 = chance(.5) ? p.turn0 : uniform(-w, w);
    for (int b = 0; b < 2; b++) {
        p.edit[b] = chance(b ? .12 : .4) ? (int)(rnd() & 1) : -1;
        p.from[b] = irand(0, LO.chunk - 1);
        p.len[b] = irand(1, LO.chunk);
    }
    p.fw = chance(.06) ? (chance(.5) ? 0 : irand(0, 50)) : -1;
    return p;
}

static input_t plan_input(const plan_t *p, const pstate_t *s, double prog, int k) {
    int last = L->nref - 2, i = (int)(prog + .5) + p->shift + k;
    i = i < 0 ? 0 : i > last ? last : i;
    const ref_t *r = &L->ref[i];
    double dir = angle_of(r->want);
    int fw = r->in.fw, side = r->in.side, btn = r->in.btn & (B_JUMP | B_SPIN);
    if (p->kind) {
        int j = i + p->look > last ? last : i + p->look;
        const pstate_t *t = &L->ref[j].s;
        dir = atan2(t->y - s->y, t->x - s->x);
        fw = 50, side = 0;
    }
    dir += p->turn0 + (p->turn1 - p->turn0) * k / LO.chunk;
    for (int b = 0; b < 2; b++)
        if (p->edit[b] >= 0 && k >= p->from[b] && k < p->from[b] + p->len[b]) {
            int bit = b ? B_SPIN : B_JUMP;
            btn = p->edit[b] ? btn | bit : btn & ~bit;
        }
    if (p->fw >= 0) {
        side = side * p->fw / 50;
        fw = fw * p->fw / 50;
    }
    return aim_at(s, dir, fw, side, btn);
}

// How far past the first movie's finish, in frames: splits results that finish on the same frame.
static double finish_score(const pstate_t *s, int frames) {
    const pstate_t *e = &L->exit_state;
    double over = 0;
    if (e->v > 1) over = ((s->x - e->x) * e->mx + (s->y - e->y) * e->my) / (e->v * e->v);
    return frames - (over < -.5 ? -.5 : over > .5 ? .5 : over);
}

// Plays inputs from the start frame in a child without savestates, and records the line. Returns
// the frames it took to finish (with a goal, the line always ends after `n` frames), or 0.
static int record(const input_t *in, int n, ref_t *ref, volatile int *nref, pstate_t *end,
                  UINT64 *digest) {
    int *res = shared(4096);
    if (n > MAX_REF - 1) n = MAX_REF - 1;
    pid_t p = fork();
    if (!p) {
        for (int i = 0; i < n; i++) {
            pstate_t s = player_state();
            ref[i] = (ref_t){s, in[i], (unsigned short)(s.ang - in[i].turn)};
            step(in[i]);
            s = player_state();
            if (s.dead) break;
            if (LO.goal ? i + 1 < n : !s.exiting) continue;
            ref[i + 1] = (ref_t){.s = s};
            *nref = i + 2;
            *end = s;
            *digest = chimera_state_digest();
            *res = i + 1;
            break;
        }
        _exit(0);
    }
    waitpid(p, NULL, 0);
    int r = *res;
    munmap(res, 4096);
    return r;
}
#endif
