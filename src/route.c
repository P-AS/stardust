// Route search: the fastest way along a stage, starting from a movie that already finishes it.
//
//   route <config> [key=value ...]
//
// The search is breadth-first in time. All kept states are on the same frame; each one is played
// `chunk` frames further in many ways, results that round to the same state are merged, the most
// promising `beam` are kept, and so on. The first step in which someone finishes holds the fastest
// finish this search can find, so it stops there. The movie's own line is never dropped, so the
// result cannot be slower than the movie.
//
// A state's reward is how many frames it is ahead of the movie at the same place on the route, plus
// something for speed.
#include <sys/wait.h>
#include "engine.h"
#include "config.h"
#include "dedup.h"

#define MAX_CHUNK 32
#define MAX_STEPS 400
#define MAX_REF 4096

// Distances from the line. Each band has its own share of the beam: a false lead far from the line
// (a missed spring, a cut corner that leads nowhere) cannot push out smaller real ones near it.
#define BANDS 5
static const double BAND[BANDS] = {20, 60, 150, 300, 1e18};

typedef struct {
    int start, frames, workers, chunk, beam, per_parent, batch, rounds, goal;
    long trials;
    double max_dev, z_weight, speed_weight, dev_weight, explore, q_pos, q_mom;
} opts_t;

// The movie's line, one entry a frame: the state before the input, and the input.
typedef struct {
    pstate_t s;
    input_t in;
    unsigned short want; // the direction the input asks for
} ref_t;

typedef struct {
    int parent; // in the step before
    int n;      // frames used: less than a chunk only for a finish
    int isref;
    float reward, prog, dev;
    UINT64 digest;
    input_t in[MAX_CHUNK];
} cand_t;

typedef struct {
    volatile long jobs, trials, died, hurt, far;
    volatile int lock, errors, wins, nref;
    long dropped;
    double win_score;
    int win_step, win_frames;
    cand_t win;
    int step, nbeam[MAX_STEPS + 1];
    double seed;
    pstate_t exit_state; // where the first movie finished: the fixed yardstick for part frames
    ref_t ref[MAX_REF];
} shared_t;

static opts_t O;
static shared_t *G;
static cand_t *BEAM[MAX_STEPS + 1]; // BEAM[k]: the states kept after k chunks
static dedup_t D;

static double angle_of(unsigned short a) {
    return a * (2 * M_PI / 65536);
}
static unsigned short bam(double a) {
    return (unsigned short)(long long)floor(a * (65536 / (2 * M_PI)) + .5);
}

static int finished(const pstate_t *s, double prog) {
    return O.goal ? prog >= O.goal : s->exiting;
}

static int same_shoes(const pstate_t *a, const pstate_t *b) {
    enum { MARGIN = 70 }; // they may run out a little earlier or later than in the movie
    return !(a->shoes > MARGIN && !b->shoes) && !(b->shoes > MARGIN && !a->shoes);
}

// Where on the movie's line is this state? Answers in frames of the movie, with a fraction.
// Only looks near `from`, so a route that crosses itself is not confused, and only where the movie
// has speed shoes if this state has them and the other way round: skipping them is not progress.
static double progress(const pstate_t *s, double from, double *dev) {
    int lo = (int)from - 12, hi = (int)from + 3 * O.chunk + 12, best = -1;
    if (lo < 0) lo = 0;
    if (hi > G->nref - 2) hi = G->nref - 2;
    double bd = 1e18, bt = 0;
    for (int i = lo; i <= hi; i++) {
        const pstate_t *a = &G->ref[i].s, *b = &G->ref[i + 1].s;
        if (!same_shoes(a, s)) continue;
        double dx = b->x - a->x, dy = b->y - a->y, dz = (b->z - a->z) * O.z_weight;
        double px = s->x - a->x, py = s->y - a->y, pz = (s->z - a->z) * O.z_weight;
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
    const pstate_t *a = &G->ref[i].s, *b = &G->ref[i + 1].s;
    double dx = b->x - a->x, dy = b->y - a->y, l = hypot(dx, dy), gain = 0;
    if (l > 1) gain = ((s->mx - a->mx) * dx + (s->my - a->my) * dy) / l / l;
    return prog - frames + O.speed_weight * gain - O.dev_weight * dev / 100;
}

// The state's identity: rounded position and momentum, and what else decides how Metal moves next.
static uint64_t state_key(const pstate_t *s) {
    const player_t *p = &players[consoleplayer];
    uint64_t h = 0x1234567;
    h = hash_mix(h, quantize(s->x, O.q_pos));
    h = hash_mix(h, quantize(s->y, O.q_pos));
    h = hash_mix(h, quantize(s->z, O.q_pos));
    h = hash_mix(h, quantize(s->mx, O.q_mom));
    h = hash_mix(h, quantize(s->my, O.q_mom));
    h = hash_mix(h, quantize(s->mz, O.q_mom));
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
    p.kind = chance(O.explore);
    p.shift = chance(.5) ? 0 : irand(-4, 4);
    p.look = irand(2, 45);
    p.turn0 = uniform(-w, w);
    p.turn1 = chance(.5) ? p.turn0 : uniform(-w, w);
    for (int b = 0; b < 2; b++) {
        p.edit[b] = chance(b ? .12 : .4) ? (int)(rnd() & 1) : -1;
        p.from[b] = irand(0, O.chunk - 1);
        p.len[b] = irand(1, O.chunk);
    }
    p.fw = chance(.06) ? (chance(.5) ? 0 : irand(0, 50)) : -1;
    return p;
}

static input_t plan_input(const plan_t *p, const pstate_t *s, double prog, int k) {
    int last = G->nref - 2, i = (int)(prog + .5) + p->shift + k;
    i = i < 0 ? 0 : i > last ? last : i;
    const ref_t *r = &G->ref[i];
    double dir = angle_of(r->want);
    int fw = r->in.fw, side = r->in.side, btn = r->in.btn & (B_JUMP | B_SPIN);
    if (p->kind) {
        int j = i + p->look > last ? last : i + p->look;
        const pstate_t *t = &G->ref[j].s;
        dir = atan2(t->y - s->y, t->x - s->x);
        fw = 50, side = 0;
    }
    dir += p->turn0 + (p->turn1 - p->turn0) * k / O.chunk;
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

// ---- workers -----------------------------------------------------------------------------------

// How far past the first movie's finish, in frames: splits results that finish on the same frame.
static double finish_score(const pstate_t *s, int frames) {
    const pstate_t *e = &G->exit_state;
    double over = 0;
    if (e->v > 1) over = ((s->x - e->x) * e->mx + (s->y - e->y) * e->my) / (e->v * e->v);
    return frames - (over < -.5 ? -.5 : over > .5 ? .5 : over);
}

static void report_finish(const cand_t *o, const pstate_t *s, int frames) {
    double score = finish_score(s, frames);
    while (__sync_lock_test_and_set(&G->lock, 1))
        cpu_relax();
    G->wins++;
    if (score < G->win_score) {
        G->win_score = score;
        G->win = *o;
        G->win.digest = chimera_state_digest();
        G->win_step = G->step;
        G->win_frames = frames;
    }
    __sync_lock_release(&G->lock);
}

// Plays one chunk from the state the process is in.
static void trial(cand_t *o, const cand_t *from, int parent, int frames0, int replay) {
    plan_t plan = new_plan();
    double prog = from->prog, dev = 0;
    o->parent = parent;
    o->isref = replay;
    o->n = 0;
    pstate_t s = player_state();
    for (int k = 0; k < O.chunk; k++) {
        int f = frames0 + k;
        input_t i = replay ? G->ref[f < G->nref ? f : G->nref - 1].in
                           : plan_input(&plan, &s, from->prog, k);
        if (!legal(i)) return;
        step(i);
        o->in[o->n++] = i;
        s = player_state();
        if (s.dead || (s.hurt && !replay)) {
            __sync_fetch_and_add(s.dead ? &G->died : &G->hurt, 1);
            return;
        }
        prog = progress(&s, prog, &dev);
        if (finished(&s, prog)) {
            report_finish(o, &s, f + 1);
            return;
        }
        if (dev > O.max_dev && !replay) {
            __sync_fetch_and_add(&G->far, 1);
            return;
        }
        if (k < O.chunk - 1) continue;
        o->prog = prog;
        o->dev = dev;
        o->reward = reward(&s, prog, dev, f + 1);
        o->digest = chimera_state_digest();
        // the movie's line gets a key of its own, so nothing can replace it
        dedup_put(&D, replay ? 2 : state_key(&s), replay ? 1e9 : o->reward, o);
        return;
    }
}

static int path_to(int step, int index, input_t *out) {
    if (!step) return 0;
    const cand_t *n = &BEAM[step][index];
    int k = path_to(step - 1, n->parent, out);
    memcpy(out + k, n->in, n->n * sizeof *out);
    return k + n->n;
}

static void job(long id, input_t *path, cand_t *o) {
    int st = G->step, idx = id % G->nbeam[st];
    const cand_t *from = &BEAM[st][idx];
    rng_seed((unsigned long long)(G->seed * 1e6) ^ (id * 1000003ULL + st * 7919ULL));
    int n = path_to(st, idx, path);
    for (int i = 0; i < n; i++)
        step(path[i]);
    if (st && chimera_state_digest() != from->digest) { // the same inputs must give the same state
        __sync_fetch_and_add(&G->errors, 1);
        pstate_t s = player_state();
        dprintf(2,
                "MISMATCH step %d state %d parent %d frame %d: %.3f %.3f %.3f mom %.3f %.3f %.3f\n",
                st, idx, from->parent, g_frame, s.x, s.y, s.z, s.mx, s.my, s.mz);
        _exit(3);
    }
    snap_alloc();
    snap_take();
    for (int t = 0; t < O.batch; t++) {
        trial(o, from, idx, n, from->isref && id < G->nbeam[st] && t == 0);
        snap_load();
        __sync_fetch_and_add(&G->trials, 1);
    }
    _exit(0);
}

static void worker(long njobs) {
    input_t *path = shared(sizeof *path * MAX_CHUNK * MAX_STEPS);
    cand_t *o = shared(sizeof *o);
    for (long id; (id = __sync_fetch_and_add(&G->jobs, 1)) < njobs;) {
        pid_t p = fork();
        int status;
        if (!p) job(id, path, o);
        waitpid(p, &status, 0);
        if (!WIFEXITED(status) || (WEXITSTATUS(status) && WEXITSTATUS(status) != 3)) {
            __sync_fetch_and_add(&G->errors, 1);
            dprintf(2, "CRASH step %d job %ld status %x\n", G->step, id, status);
        }
    }
    _exit(0);
}

// ---- the search --------------------------------------------------------------------------------

static int by_reward(const void *a, const void *b) {
    float x = (*(cand_t **)a)->reward, y = (*(cand_t **)b)->reward;
    return (x < y) - (x > y);
}

typedef struct {
    int unique, kept[BANDS];
    float best[BANDS];
} selection_t;

// The next beam: the movie's line, then the best rewards of every band, then the best of the rest.
// At most per_parent from one state, but the first steps have few states to start from, and then
// one may add more, so that the beam can fill.
static int select_beam(int st, selection_t *sel) {
    cand_t **v = malloc(D.size * sizeof *v);
    int *used = calloc(O.beam, sizeof *used), n = 0, k = 0;
    int most = 2 * O.beam / G->nbeam[st], share = (O.beam - 1) / BANDS;
    if (most < O.per_parent) most = O.per_parent;
    memset(sel, 0, sizeof *sel);
    for (size_t i = 0; i < D.size; i++) {
        if (!D.slots[i].key) continue;
        cand_t *c = (cand_t *)(D.items + i * D.item);
        if (c->isref)
            BEAM[st + 1][k++] = *c;
        else
            v[n++] = c;
    }
    qsort(v, n, sizeof *v, by_reward);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n && k < O.beam; i++) {
            if (!v[i]) continue;
            int b = 0;
            while (v[i]->dev > BAND[b])
                b++;
            if ((!pass && sel->kept[b] >= share) || used[v[i]->parent] >= most) continue;
            if (!sel->kept[b]++) sel->best[b] = v[i]->reward;
            used[v[i]->parent]++;
            BEAM[st + 1][k++] = *v[i];
            v[i] = NULL;
        }
    sel->unique = n;
    free(v);
    free(used);
    return k;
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
            if (O.goal ? i + 1 < n : !s.exiting) continue;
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

static int search(int round, input_t *out) {
    memset(&BEAM[0][0], 0, sizeof(cand_t));
    BEAM[0][0].isref = 1;
    G->nbeam[0] = 1;
    G->win_score = 1e9;
    G->wins = 0;
    G->seed = now() + round;
    for (int st = 0; st < MAX_STEPS; st++) {
        double t0 = now();
        dedup_clear(&D);
        G->step = st;
        G->jobs = G->trials = G->died = G->hurt = G->far = 0;
        long njobs = (O.trials + O.batch - 1) / O.batch;
        if (njobs < G->nbeam[st]) njobs = G->nbeam[st];
        for (int i = 0; i < O.workers; i++)
            if (!fork()) worker(njobs);
        while (wait(NULL) > 0) {
        }
        if (G->errors) {
            printf("STOPPED: %d jobs did not reproduce their state or crashed\n", G->errors);
            exit(3);
        }
        if (G->wins) {
            printf("  step %d: %d finishes, best after %d frames (%.3f)\n", st, G->wins,
                   G->win_frames, G->win_score);
            int n = path_to(G->win_step, G->win.parent, out);
            memcpy(out + n, G->win.in, G->win.n * sizeof *out);
            return n + G->win.n;
        }
        selection_t sel;
        double all = G->trials / 100.;
        G->nbeam[st + 1] = select_beam(st, &sel);
        printf("  step %d frame %d: %d states kept of %d; ahead (by distance from the line)", st,
               O.start + (st + 1) * O.chunk, G->nbeam[st + 1], sel.unique);
        for (int b = 0; b < BANDS; b++)
            if (sel.kept[b] && b < BANDS - 1)
                printf(" <%.0f: %.2f", BAND[b], sel.best[b]);
            else if (sel.kept[b])
                printf(" more: %.2f", sel.best[b]);
        printf("; %ld trials, %.0f%% died, %.0f%% hurt, %.0f%% too far, %ld dropped, %.1fs\n",
               G->trials, G->died / all, G->hurt / all, G->far / all, *D.dropped, now() - t0);
        fflush(stdout);
        if (!G->nbeam[st + 1]) return 0;
    }
    return 0;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t c = {0};
    if (argc < 2 || !cfg_file(&c, argv[1])) {
        fprintf(stderr, "usage: route <config> [key=value ...]\n");
        return 1;
    }
    for (int i = 2; i < argc; i++)
        if (!cfg_line(&c, argv[i])) {
            fprintf(stderr, "not key=value: %s\n", argv[i]);
            return 1;
        }
    char *work = strdup(cfg_str(&c, "work", "work")), *out;
    int nmovie;
    input_t *movie = load_movie(cfg_str(&c, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&c, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    O.start = cfg_num(&c, "start", 0);
    O.goal = cfg_num(&c, "goal", 0);
    O.workers = cfg_num(&c, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    O.chunk = cfg_num(&c, "chunk", 12);
    O.beam = cfg_num(&c, "beam", 2000);
    O.per_parent = cfg_num(&c, "per_parent", 20);
    O.batch = cfg_num(&c, "batch", 200);
    O.trials = cfg_num(&c, "trials", 400000);
    O.rounds = cfg_num(&c, "rounds", 1);
    O.max_dev = cfg_num(&c, "max_dev", 500);
    O.z_weight = cfg_num(&c, "z_weight", .5);
    O.speed_weight = cfg_num(&c, "speed_weight", 4);
    O.dev_weight = cfg_num(&c, "dev_weight", 0);
    O.explore = cfg_num(&c, "explore", .3);
    O.q_pos = cfg_num(&c, "quantize_position", 16);
    O.q_mom = cfg_num(&c, "quantize_momentum", 2);
    if (cfg_unknown(&c)) return 1;
    if (O.chunk < 1 || O.chunk > MAX_CHUNK || O.beam < 2 || O.start >= nmovie || O.batch < 1) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }

    G = shared(sizeof *G);
    for (int i = 0; i <= MAX_STEPS; i++)
        BEAM[i] = shared(sizeof(cand_t) * O.beam);
    D.size = 1 << 19;
    D.item = sizeof(cand_t);
    D.slots = shared(D.size * sizeof(slot_t));
    D.items = shared(D.size * D.item);
    D.dropped = &G->dropped;

    start_game(work);
    while (g_frame < O.start)
        step(movie[g_frame]);
    headless();

    input_t *best = shared(sizeof *best * MAX_CHUNK * MAX_STEPS),
            *got = shared(sizeof *got * MAX_CHUNK * MAX_STEPS);
    UINT64 *digest = shared(4096);
    int n = nmovie - O.start;
    if (O.goal && O.goal < n) n = O.goal;
    n = record(movie + O.start, n, G->ref, &G->nref, &G->exit_state, digest);
    if (!n) {
        printf("the movie does not finish from frame %d\n", O.start);
        return 1;
    }
    memcpy(best, movie + O.start, n * sizeof *best);
    double score = finish_score(&G->exit_state, n);
    printf("movie: finishes on frame %d (%d frames)\n", O.start + n, n);

    ref_t *tmp = shared(sizeof *tmp * MAX_REF);
    volatile int *ntmp = shared(4096);
    for (int r = 1; r <= O.rounds; r++) {
        printf("round %d\n", r);
        int m = search(r, got);
        pstate_t *end = shared(sizeof *end);
        int check = m ? record(got, m, tmp, ntmp, end, digest) : 0;
        if (!m || check != m || *digest != G->win.digest) {
            printf("round %d: no finish that replays (%d, %d)\n", r, m, check);
            continue;
        }
        double sc = finish_score(end, m);
        printf("round %d: frame %d (%.3f), best so far %d (%.3f)\n", r, O.start + m, sc,
               O.start + n, score);
        if (sc < score - 1e-6) { // the next round starts from the new line
            score = sc, n = m;
            memcpy(best, got, n * sizeof *best);
            memcpy(G->ref, tmp, sizeof *tmp * *ntmp);
            G->nref = *ntmp;
            if (O.goal) O.goal = n; // the same place, on the new line
            if (!save_inputs(out, best, n)) return 1;
        }
    }
    printf("result: frame %d (%d frames, %.3f)\n", O.start + n, n, score);
    fflush(stdout);
    _exit(0);
}
