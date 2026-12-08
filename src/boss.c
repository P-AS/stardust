// Boss search: the fastest way to land every hit on the Egg Mobile (Greenflower 3), then press the
// egg capsule.
//
//   boss <config> [key=value ...]
//
// Level k is "k hits landed". Every level starts from the states kept after the hit before and
// tries plans for the next one. Fast hits are kept, and also some that are a few frames slower
// (`slack`), because the fastest hit may leave Metal badly placed for the next. With `beat`, states
// that can no longer press the capsule before that frame are dropped.
//
// Every level's kept states are saved in `out`; `from` goes on from them, `to` stops after a level.
//
// The boss: a hit makes him safe for about 40 tics. He stands still for 24, then flies about 300
// units at 80 degrees to the left or right of Metal, side by the random numbers. The plan that
// works is to land, brake, charge a spindash until he has picked a side, and jump into him.
#include <stddef.h>
#include <sys/wait.h>
#include "engine.h"
#include "config.h"
#include "dedup.h"

#define MAX_INPUT 700
#define MAX_BEAM 600
#define MAX_LEVEL 16
#define PER_PARENT 10 // results one state may add to a level, the fastest first
#define POOL (MAX_BEAM * PER_PARENT)
#define NEW_LIMIT 64 // frames a plan has to land its hit
#define NP 16        // numbers in a spindash plan
#define NGLOBAL 2000 // plans remembered a level
#define NLOCAL 24    // plans remembered for one state

typedef struct {
    volatile int ok;
    int frame, n, parent;
    uint64_t key;
    input_t in[MAX_INPUT];
} cand_t;

typedef struct {
    double q[NP];
    int gap;
} plan_t;

typedef struct {
    int n;
    plan_t p[NLOCAL];
} local_t;

typedef struct {
    volatile int level, stop, best, errors;
    volatile long trials, hits;
    volatile int nplan[MAX_LEVEL];
    int nbeam[MAX_LEVEL], slack[MAX_LEVEL];
    plan_t plan[MAX_LEVEL][NGLOBAL];
    cand_t beam[MAX_LEVEL][MAX_BEAM], pool[POOL];
} shared_t;

static struct {
    int start, workers, beam, hits, from, to, beat, gap, wait;
    double seconds[MAX_LEVEL], cap_x, cap_y, q_pos, q_mom, reuse_local, reuse_global;
} O;
static shared_t *G;
static local_t *L; // good plans for the state this worker is on
static int LAST;   // the capsule's level

static mobj_t *boss(void) {
    for (thinker_t *th = thlist[THINK_MOBJ].next; th && th != &thlist[THINK_MOBJ]; th = th->next)
        if (!th->removing && ((mobj_t *)th)->type == MT_EGGMOBILE) return (mobj_t *)th;
    return NULL;
}

static int late(void) {
    return g_frame > G->best + G->slack[G->level];
}

// ---- steering ----------------------------------------------------------------------------------

typedef struct {
    pstate_t p;
    double top, thrust; // normal top speed; speed a full push adds this frame
    int speed;
} move_t;

static move_t movement(void) {
    move_t m = {.p = player_state()};
    player_t *p = &players[consoleplayer];
    m.speed = p->speed >> 16;
    m.top = FX(p->normalspeed);
    m.p.ground = p->mo->z <= p->mo->floorz;
    int t = 50 * 5 * (96 + m.speed * 40); // Metal's thrustfactor 5, accelstart 96, acceleration 40
    if (m.p.flags & PF_SPINNING)
        t = m.p.ground ? t >> 4 : t >> 3;
    else if (!m.p.ground)
        t >>= 2;
    m.thrust = t / 65536.0;
    return m;
}

// The push direction that gives the most speed toward `dir` next frame; `keep` also values speed
// in any direction.
static double steer(const move_t *m, double dir, double keep) {
    double best = -1e9, push = dir;
    for (int i = 0; i < 72; i++) {
        double th = dir + i * M_PI / 36;
        double x = m->p.mx + m->thrust * cos(th), y = m->p.my + m->thrust * sin(th),
               n = hypot(x, y);
        double cap = m->p.v > m->top ? m->p.v : m->top;
        if (n > m->top && n > cap) x *= cap / n, y *= cap / n;
        double q = x * cos(dir) + y * sin(dir) + keep * hypot(x, y);
        if (q > best) best = q, push = th;
    }
    return push;
}

static input_t push(const move_t *m, double fw, double dir, int jump, int spin) {
    int a = (int)floor(dir / (2 * M_PI) * 65536 + .5) & 65535;
    input_t i = {fw < 0    ? 0
                 : fw > 50 ? 50
                           : (int)(fw + .5),
                 0, (short)(m->p.ang - a), 0, (jump ? B_JUMP : 0) | (spin ? B_SPIN : 0)};
    return i;
}

// Push so that the momentum becomes (vx, vy).
static input_t push_to(const move_t *m, double vx, double vy, int jump) {
    double dx = vx - m->p.mx, dy = vy - m->p.my;
    return push(m, 50 * hypot(dx, dy) / (m->thrust + 1e-6), atan2(dy, dx), jump, 0);
}

// Plays the input. 1: that landed a hit. 0: go on. -1: give up.
static int advance(cand_t *o, input_t i) {
    int hp = boss()->health;
    if (o->n >= MAX_INPUT) return -1;
    step(i);
    o->in[o->n++] = i;
    mobj_t *b = boss();
    if (!b || !players[consoleplayer].mo) return -1;
    if (b->health < hp) return 1;
    if (late() || (G->level > 1 && players[consoleplayer].powers[pw_flashing])) return -1;
    return 0;
}

// ---- plans -------------------------------------------------------------------------------------

typedef struct {
    int n, at[4], hold[4];
} taps_t;
static void tap(taps_t *t, int at, int hold) {
    if (t->n < 4) t->at[t->n] = at, t->hold[t->n++] = hold;
}
static int tapped(const taps_t *t, int k) {
    for (int i = 0; i < t->n; i++)
        if (k >= t->at[i] && k < t->at[i] + t->hold[i]) return 1;
    return 0;
}

// The first hit: charge, run at him, jump.
static int plan_open(cand_t *o) {
    int charge = irand(0, 14), bend = irand(5, 40);
    taps_t j = {0};
    if (rnd() % 5) {
        tap(&j, charge + irand(0, 6), irand(1, 12));
        if (rnd() % 3) tap(&j, j.at[0] + j.hold[0] + irand(1, 6), irand(1, 40));
    }
    tap(&j, irand(30, 52), irand(1, 14));
    double off = uniform(-.15, .15), lead = uniform(0, 14), ox = uniform(-40, 40),
           oy = uniform(-40, 40);
    for (int t = 0; t < 56; t++) {
        mobj_t *b = boss();
        if (!b) return 0;
        move_t m = movement();
        double dir = atan2(FX(b->y) + oy + 2.8 * lead - m.p.y, FX(b->x) + ox - 2.8 * lead - m.p.x);
        if (t < bend) dir += off;
        int r = advance(o, t < charge ? push(&m, 0, dir, tapped(&j, t), 1)
                                      : push(&m, 50, steer(&m, dir, .5), tapped(&j, t), 0));
        if (r) return r > 0;
    }
    return 0;
}

// Run around and come back at him, without a spindash.
static int plan_run(cand_t *o) {
    mobj_t *b = boss();
    if (!b) return 0;
    move_t m = movement();
    double q = (rnd() & 1) ? atan2(m.p.my, m.p.mx) + uniform(-1.2, 1.2) : uniform(0, 2 * M_PI);
    double r = uniform(0, 700), wx = FX(b->x) + r * cos(q), wy = FX(b->y) + r * sin(q);
    int back = irand(16, 24), coast = irand(0, 14), hit = irand(39, 42),
        side = (rnd() & 1) ? 1 : -1;
    int hold = rnd() % 4 ? 0 : irand(1, 12), up = irand(22, 39);
    double keep = uniform(0, 1), fw0 = rnd() % 4 ? 50 : irand(0, 50);
    double ox = uniform(-48, 48), oy = uniform(-48, 48);
    taps_t j = {0};
    if (hold) tap(&j, 0, hold);
    if (rnd() % 4 == 0) tap(&j, irand(hold + 1, 20), irand(1, 10));
    tap(&j, up, irand(1, 12));
    if (rnd() % 3 == 0) tap(&j, up + j.hold[j.n - 1] + irand(1, 3), irand(1, 20));
    for (int t = 0; t < NEW_LIMIT; t++) {
        if (!(b = boss())) return 0;
        m = movement();
        input_t i;
        if (t < coast)
            i = push(&m, fw0, steer(&m, atan2(m.p.my, m.p.mx), .5), tapped(&j, t), 0);
        else if (t < back)
            i = push(&m, 50, steer(&m, atan2(wy - m.p.y, wx - m.p.x), keep), tapped(&j, t), 0);
        else { // be where he will stop, when he can be hit again
            double x = FX(b->x), y = FX(b->y);
            int left = hit - t < 1 ? 1 : hit - t, fly = 40 - t < 0 ? 0 : 40 - t;
            if (b->momx || b->momy)
                x += FX(b->momx) * fly, y += FX(b->momy) * fly;
            else if (t < 25) {
                double a = atan2(m.p.y - y, m.p.x - x) + side * 80 * M_PI / 180;
                x += 300 * cos(a), y += 300 * sin(a);
            }
            x += ox - m.p.x, y += oy - m.p.y;
            if (hypot(x, y) / left > 30)
                i = push(&m, 50, steer(&m, atan2(y, x), keep), tapped(&j, t), 0);
            else
                i = push_to(&m, x / left, y / left, tapped(&j, t));
        }
        int res = advance(o, i);
        if (res) return res > 0;
    }
    return 0;
}

// The spindash plan's numbers.
enum {
    RELEASE,
    AIR_TURN,
    OFF_X,
    OFF_Y,
    KEEP,
    AIR_TIME,
    HOLD0,
    JUMP,
    HOLD,
    AGAIN,
    SPARE,
    HIT,
    FW_HOLD2,
    SPARE2,
    BRAKE_TURN,
    SPARE3
};
static const double LO[NP] = {22, -3.2, -50, -50, 0, 0, 0, 1, 1, 1, 0, 36, 0, 0, -1, 0},
                    HI[NP] = {42, 3.2, 50, 50, 1, 14, 9, 14, 12, 8, 24, 46, 50, 1, 1, 1};

static void random_plan(double *q) {
    for (int i = 0; i < NP; i++)
        q[i] = uniform(LO[i], HI[i]);
    if (rnd() % 3) q[AIR_TURN] = uniform(-.6, .6);
    if (rnd() % 3) q[HOLD0] = 0;
    if (rnd() % 2) q[FW_HOLD2] = 0;
    if (rnd() % 2) q[FW_HOLD2] = 50;
    if (rnd() % 2) q[BRAKE_TURN] = 0;
}

static void change_plan(double *q) {
    double size = rnd() % 3 == 0 ? .3 : (rnd() & 1) ? .08 : .02;
    for (int k = 1 + rnd() % 3; k; k--) {
        int i = rnd() % NP;
        q[i] = rnd() % 8 ? q[i] + uniform(-size, size) * (HI[i] - LO[i]) : uniform(LO[i], HI[i]);
        q[i] = q[i] < LO[i] ? LO[i] : q[i] > HI[i] ? HI[i] : q[i];
    }
}

// Mostly new plans: changing good ones too often fills the beam with copies of one fight.
static void pick_plan(double *q) {
    int n = G->nplan[G->level] < NGLOBAL ? G->nplan[G->level] : NGLOBAL;
    double r = uniform(0, 1);
    if (L->n && r < O.reuse_local)
        memcpy(q, L->p[rnd() % L->n].q, sizeof LO);
    else if (n > 50 && r < O.reuse_local + O.reuse_global)
        memcpy(q, G->plan[G->level][rnd() % n].q, sizeof LO);
    else {
        random_plan(q);
        return;
    }
    change_plan(q);
}

static void remember_plan(const double *q, int gap) {
    int i = __sync_fetch_and_add(&G->nplan[G->level], 1), w = 0;
    plan_t *g = &G->plan[G->level][i < NGLOBAL ? i : (int)(rnd() % NGLOBAL)];
    memcpy(g->q, q, sizeof LO);
    g->gap = gap;
    if (L->n < NLOCAL)
        w = L->n++;
    else {
        for (int k = 1; k < NLOCAL; k++)
            if (L->p[k].gap > L->p[w].gap) w = k;
        if (L->p[w].gap < gap) return;
        if (L->p[w].gap == gap) w = rnd() % NLOCAL;
    }
    memcpy(L->p[w].q, q, sizeof LO);
    L->p[w].gap = gap;
}

// Land, brake, spindash once he has picked his side, jump into him.
static int plan_spindash(cand_t *o) {
    double q[NP];
    pick_plan(q);
    int release = q[RELEASE], air = q[AIR_TIME], hold0 = q[HOLD0], hit = q[HIT], f0 = g_frame;
    int charging = 0;
    taps_t j = {0};
    tap(&j, release + (int)q[JUMP], q[HOLD]);
    tap(&j, j.at[0] + j.hold[0] + (int)q[AGAIN], q[FW_HOLD2]);
    move_t m = movement();
    double back = atan2(-m.p.my, -m.p.mx);
    for (int t = 0; t < NEW_LIMIT; t++) {
        mobj_t *b = boss();
        if (!b) return 0;
        m = movement();
        int fly = 40 - t < 0 ? 0 : 40 - t, jump = t < hold0;
        double x = FX(b->x) + FX(b->momx) * fly + q[OFF_X] - m.p.x;
        double y = FX(b->y) + FX(b->momy) * fly + q[OFF_Y] - m.p.y, to = atan2(y, x);
        input_t i;
        if (t < release) {
            if (charging || (m.p.ground && m.speed < 5)) {
                charging = 1;
                i = push(&m, 0, to, jump, 1);
            } else if (t < air)
                i = push(&m, q[FW_HOLD2], back + q[AIR_TURN], jump, 0);
            else
                i = push(&m, m.p.ground && m.p.v < 6 ? 50 * m.p.v / 6 : 50,
                         atan2(-m.p.my, -m.p.mx) + q[BRAKE_TURN] * .8, jump, 0);
        } else {
            int left = hit - t < 1 ? 1 : hit - t;
            jump |= tapped(&j, t);
            if (hypot(x, y) / left > m.p.v * .9)
                i = push(&m, 50, steer(&m, to, q[KEEP]), jump, 0);
            else
                i = push_to(&m, x / left, y / left, jump);
        }
        int r = advance(o, i);
        if (r > 0) remember_plan(q, g_frame - f0);
        if (r) return r > 0;
    }
    return 0;
}

// After the last hit: stand on the capsule's button and ride it up. The button works on the first
// tic after it has stopped.
static int plan_capsule(cand_t *o) {
    double slow = uniform(4, 20);
    taps_t j = {0};
    if (rnd() & 1) tap(&j, irand(0, 60), irand(1, 12));
    for (int t = 0; t < 240 && o->n < MAX_INPUT; t++) {
        move_t m = movement();
        double x = O.cap_x - m.p.x, y = O.cap_y - m.p.y, d = hypot(x, y) + 1e-9;
        double v = d / slow > 30 ? 30 : d / slow;
        input_t i = push_to(&m, x / d * v, y / d * v, tapped(&j, t));
        if (d < 3 && m.p.v < 1) i.fw = 0;
        step(i);
        o->in[o->n++] = i;
        if (players[consoleplayer].exiting) return 1;
        if (late()) return 0;
    }
    return 0;
}

// ---- workers -----------------------------------------------------------------------------------

static void keep(cand_t *o, int parent) {
    pstate_t s = player_state();
    o->frame = g_frame;
    o->parent = parent;
    o->key = hash_mix(hash_mix(hash_mix(7, quantize(s.x, O.q_pos)), quantize(s.y, O.q_pos)),
                      quantize(s.z, O.q_pos));
    o->key = hash_mix(hash_mix(hash_mix(o->key, quantize(s.mx, O.q_mom)), quantize(s.my, O.q_mom)),
                      quantize(s.mz, O.q_mom));
    cand_t *p = &G->pool[(G->level == 1 ? (int)(rnd() % MAX_BEAM) : parent) * PER_PARENT],
           *w = NULL;
    for (int i = 0; i < PER_PARENT; i++) {
        if (p[i].ok && p[i].key == o->key) { // the same result again: only a faster one counts
            if (p[i].frame <= o->frame) return;
            w = &p[i];
            break;
        }
        if (w && !w->ok) continue;
        if (!w || !p[i].ok || p[i].frame > w->frame || (p[i].frame == w->frame && (rnd() & 1)))
            w = &p[i];
    }
    if (w->ok && w->frame < o->frame) return;
    w->ok = 0;
    __sync_synchronize();
    memcpy(&w->frame, &o->frame, offsetof(cand_t, in) - offsetof(cand_t, frame));
    memcpy(w->in, o->in, o->n * sizeof *o->in);
    __sync_synchronize();
    w->ok = 1;
}

static int pick_parent(void) {
    if (G->level == 1) return 0;
    if (G->hits && chance(.2)) { // a state that already led to a fast hit
        cand_t *b = NULL;
        for (int i = 0; i < 4; i++) {
            cand_t *e = &G->pool[rnd() % POOL];
            if (e->ok && (!b || e->frame < b->frame)) b = e;
        }
        if (b) return b->parent;
    }
    return rnd() % G->nbeam[G->level - 1];
}

static void attempts(const cand_t *from, int parent, cand_t *o) {
    int lv = G->level, n0 = from ? from->n : 0;
    for (int i = 0; i < n0; i++)
        step(from->in[i]);
    if (from && g_frame != from->frame) _exit(3);
    if (n0) memcpy(o->in, from->in, n0 * sizeof *o->in);
    snap_alloc();
    snap_take();
    for (int m = lv == 1 ? 100000 : 3000; m && !G->stop; m--) {
        o->n = n0;
        int hit = lv == LAST   ? plan_capsule(o)
                  : lv == 1    ? plan_open(o)
                  : rnd() % 12 ? plan_spindash(o)
                               : plan_run(o);
        if (hit) {
            int f = g_frame, b = G->best;
            __sync_fetch_and_add(&G->hits, 1);
            while (f < b && !__sync_bool_compare_and_swap(&G->best, b, f))
                b = G->best;
            if (!late()) keep(o, parent);
        }
        snap_load();
        __sync_fetch_and_add(&G->trials, 1);
    }
    _exit(0);
}

static void worker(int id) {
    rng_seed((unsigned long long)(now() * 1e6) ^ ((unsigned long long)(id + 1) << 40));
    cand_t *o = shared(sizeof *o);
    L = shared(sizeof *L);
    while (!G->stop) {
        int p = pick_parent(), status;
        L->n = 0;
        pid_t c = fork();
        if (!c) attempts(G->level > 1 ? &G->beam[G->level - 1][p] : NULL, p, o);
        waitpid(c, &status, 0);
        if (status) {
            __sync_fetch_and_add(&G->errors, 1);
            break;
        }
    }
    _exit(0);
}

// ---- levels ------------------------------------------------------------------------------------

static int by_frame(const void *a, const void *b) {
    return (*(cand_t **)a)->frame - (*(cand_t **)b)->frame;
}

// The last frame a level's states are kept from. Attempts may run longer: a hit that is a little
// late still shows which plans work.
static int keep_until(int lv) {
    int f = G->best + G->slack[lv];
    int must = O.beat - 1 - (lv < LAST ? O.wait + O.gap * (O.hits - lv) : 0);
    return O.beat && must < f ? must : f;
}

// Shares the beam between the frames inside the slack, without two results that round to the same
// state.
static int select_beam(int lv, int *at_best) {
    static cand_t *v[POOL];
    static uint64_t seen[MAX_BEAM];
    int n = 0, k = 0, end = keep_until(lv), frame = -1, used = 0;
    *at_best = 0;
    if (end < G->best) return 0;
    int quota = O.beam / (end - G->best + 1);
    for (int i = 0; i < POOL; i++)
        if (G->pool[i].ok && G->pool[i].frame <= end) v[n++] = &G->pool[i];
    for (int i = n - 1; i > 0; i--) {
        int j = rnd() % (i + 1);
        cand_t *t = v[i];
        v[i] = v[j], v[j] = t;
    }
    qsort(v, n, sizeof *v, by_frame);
    for (int i = 0; i < n && k < O.beam; i++) {
        int dup = 0;
        *at_best += v[i]->frame == G->best;
        for (int s = 0; s < k && !dup; s++)
            dup = seen[s] == v[i]->key;
        if (v[i]->frame != frame) frame = v[i]->frame, used = 0;
        if (dup || used >= quota) continue;
        used++;
        seen[k] = v[i]->key;
        G->beam[lv][k++] = *v[i];
    }
    return k;
}

static int run_level(int lv) {
    double t0 = now();
    int at_best = 0;
    for (int i = 0; i < POOL; i++)
        G->pool[i].ok = 0;
    G->best = 1 << 29;
    G->trials = G->hits = 0;
    G->level = lv;
    G->stop = 0;
    if (lv > 2 && lv < LAST) { // start with some plans that worked for the hit before
        int n = G->nplan[lv - 1] < NGLOBAL ? G->nplan[lv - 1] : NGLOBAL;
        for (int i = 0; i < n / 4; i++)
            G->plan[lv][i] = G->plan[lv - 1][rnd() % n];
        G->nplan[lv] = n / 4;
    }
    for (int i = 0; i < O.workers; i++)
        if (!fork()) worker(i + lv * 100);
    while (now() - t0 < O.seconds[lv] && !G->errors)
        usleep(50000);
    G->stop = 1;
    while (wait(NULL) > 0) {
    }
    if (G->errors) {
        printf("STOPPED: a state did not replay, or a worker crashed\n");
        exit(3);
    }
    G->nbeam[lv] = G->hits ? select_beam(lv, &at_best) : 0;
    printf("level %d: best frame %d (%d there, %d kept), %ld trials, %ld hits, %.0fs\n", lv,
           G->hits ? G->best : -1, G->hits ? at_best : 0, G->nbeam[lv], G->trials, G->hits,
           now() - t0);
    return G->nbeam[lv];
}

// ---- saved levels ------------------------------------------------------------------------------

static int whole(int fd, void *p, size_t n, int out) {
    for (size_t d = 0; d < n;) {
        ssize_t r = out ? write(fd, (char *)p + d, n - d) : read(fd, (char *)p + d, n - d);
        if (r <= 0) return 0;
        d += r;
    }
    return 1;
}

// Writes or reads a level's kept states and plans. Only for the same build and the same movie.
static int level_file(const char *out, int lv, int save) {
    char path[4200];
    int want[4] = {sizeof(cand_t), O.start, lv, NGLOBAL}, h[4];
    memcpy(h, want, sizeof h);
    snprintf(path, sizeof path, "%s/level%d.bin", out, lv);
    int fd = open(path, save ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0644);
    int ok = fd >= 0 && whole(fd, h, sizeof h, save) && !memcmp(h, want, sizeof h) &&
             whole(fd, &G->nbeam[lv], sizeof(int), save) && G->nbeam[lv] > 0 &&
             G->nbeam[lv] <= MAX_BEAM && whole(fd, (void *)&G->nplan[lv], sizeof(int), save) &&
             whole(fd, G->plan[lv], sizeof G->plan[lv], save) &&
             whole(fd, G->beam[lv], G->nbeam[lv] * sizeof(cand_t), save);
    if (fd >= 0) ok &= !close(fd);
    if (!ok) printf("STOPPED: cannot %s %s\n", save ? "write" : "use", path);
    return ok;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t c = {0};
    int ok = argc > 1 && cfg_file(&c, argv[1]), nmovie;
    for (int i = 2; i < argc; i++)
        ok &= cfg_line(&c, argv[i]);
    if (!ok) {
        fprintf(stderr, "usage: boss <config> [key=value ...]\n");
        return 1;
    }
    char *work = strdup(cfg_str(&c, "work", "work")), *out;
    input_t *movie = load_movie(cfg_str(&c, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&c, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    G = shared(sizeof *G);
    O.start = cfg_num(&c, "start", 0);
    O.hits = cfg_num(&c, "hits", 8);
    O.workers = cfg_num(&c, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    O.from = cfg_num(&c, "from", 1);
    O.to = cfg_num(&c, "to", O.hits + 1);
    O.beat = cfg_num(&c, "beat", 0);
    O.gap = cfg_num(&c, "gap", 39);
    O.wait = cfg_num(&c, "capsule_wait", 172);
    O.beam = cfg_num(&c, "beam", MAX_BEAM);
    O.cap_x = cfg_num(&c, "capsule_x", 4480);
    O.cap_y = cfg_num(&c, "capsule_y", 3712);
    O.q_pos = cfg_num(&c, "quantize_position", 8);
    O.q_mom = cfg_num(&c, "quantize_momentum", 1);
    O.reuse_local = cfg_num(&c, "reuse_local", .2);
    O.reuse_global = cfg_num(&c, "reuse_global", .2);
    const char *s = cfg_str(&c, "seconds", "150");
    for (int i = 1; i < MAX_LEVEL; i++) { // the last number counts for the levels after it too
        O.seconds[i] = atof(s);
        if (strchr(s, ',')) s = strchr(s, ',') + 1;
    }
    s = cfg_str(&c, "slack", "10,8,7,6,5,4,4,3");
    for (int i = 1; i < MAX_LEVEL; i++) {
        G->slack[i] = s ? atoi(s) : 2;
        if (s && (s = strchr(s, ','))) s++;
    }
    if (cfg_unknown(&c)) return 1;
    LAST = O.hits + 1;
    if (LAST >= MAX_LEVEL || O.beam < 1 || O.beam > MAX_BEAM || O.start >= nmovie || O.from < 1 ||
        O.to < O.from || O.to > LAST) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }
    G->slack[LAST] = 0;
    rng_seed((unsigned long long)(now() * 1e6));
    if (O.from > 1 && !level_file(out, O.from - 1, 0)) return 1;
    start_game(work);
    while (g_frame < O.start)
        step(movie[g_frame]);
    headless();
    long trials = 0;
    for (int lv = O.from; lv <= O.to; lv++) {
        if (!run_level(lv)) {
            printf(G->hits ? "nothing fast enough\n" : "nothing landed\n");
            return 2;
        }
        trials += G->trials;
        if (lv < LAST && !level_file(out, lv, 1)) return 1;
    }
    if (O.to < LAST) {
        printf("result: stopped after level %d, %ld trials\n", O.to, trials);
        fflush(stdout);
        _exit(0);
    }
    const cand_t *b = &G->beam[LAST][0];
    printf("result: frame %d (%d frames), %ld trials\n", b->frame, b->n, trials);
    if (!save_inputs(out, b->in, b->n)) return 1;
    fflush(stdout);
    _exit(0);
}
