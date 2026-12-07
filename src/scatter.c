// Scatter search: the fastest way along a stage, starting from a movie that already finishes it.
//
//   scatter <config> [key=value ...]
//
// It remembers the best way found to reach each kind of state, anywhere in the stage. Over and over
// it picks one of them, mostly at random, plays short random bursts from there, and remembers every
// new or better state on the way. Nothing is searched in order, so a way that first loses time and
// gains it later can be found, and the search can go on for as long as wanted.
//
// `route` is the other search for the same job: it goes through the stage once, and keeps only the
// most promising states of each step.
#include "line.h"
#include "archive.h"
#include "m_random.h"

#define MAX_HOT 2048

typedef struct {
    int start, workers, batch;
    double seconds, patience, report, behind, max_dev, root, hot, chain, q_time, visits;
    int tournament;
} opts_t;

typedef struct {
    volatile long trials, died, hurt, far, late, wins;
    volatile int lock, errors;
    volatile double win_score;
    volatile int win, win_frames;
    double bar; // frames ahead (often below 0) that a state needs to be worth keeping
    double until;
    int nhot,
        hot[MAX_HOT + 1]; // the bursts of the fastest finish; one more place for archive_clean
    uint64_t seed;
} shared_t;

static opts_t O;
static shared_t *G;
static archive_t A;
static uint64_t *g_count; // of this worker's seeds, in shared memory: savestates do not rewind it

static uint64_t next_seed(void) {
    return hash_mix(G->seed, (*g_count)++);
}

// A cheap fingerprint of a state: the same inputs have to give the same one.
static uint32_t check_of(void) {
    const mobj_t *m = players[consoleplayer].mo;
    uint64_t h = hash_mix(7, P_GetRandSeed());
    if (m) {
        h = hash_mix(hash_mix(hash_mix(h, m->x), m->y), m->z);
        h = hash_mix(hash_mix(hash_mix(h, m->momx), m->momy), m->momz);
    }
    return (uint32_t)(h >> 32);
}

static uint64_t cell_key(const pstate_t *s, int frames) {
    return hash_mix(state_key(s), quantize(frames, O.q_time));
}

// ---- playing -----------------------------------------------------------------------------------

// Plays the way to a burst's end from the start frame. Returns the frames it took, and the inputs
// when `out` is given.
static int replay(int burst, input_t *out) {
    int chain[MAX_REF], depth = 0, f = 0, b = burst;
    for (; b >= 0 && depth < MAX_REF; b = A.bursts[b].parent)
        chain[depth++] = b;
    if (b >= 0) return -1;
    for (; f < -1 - b; f++) {
        if (out) out[f] = L->ref[f].in;
        step(L->ref[f].in);
    }
    double from = f;
    while (depth--) {
        const burst_t *u = &A.bursts[chain[depth]];
        if (u->n) {
            rng_seed(u->seed);
            plan_t plan = new_plan();
            for (int k = 0; k < u->n; k++) {
                pstate_t s = player_state();
                input_t i = plan_input(&plan, &s, from, k);
                if (out) out[f] = i;
                f++;
                step(i);
            }
        }
        from = u->prog;
    }
    return f;
}

static void report_finish(const burst_t *u, const pstate_t *s) {
    double score = finish_score(s, u->frames);
    __sync_fetch_and_add(&G->wins, 1);
    if (score >= G->win_score) return;
    while (__sync_lock_test_and_set(&G->lock, 1))
        cpu_relax();
    int n = score < G->win_score ? archive_burst(&A, u) : -1;
    if (n >= 0) {
        G->win = n;
        G->win_score = score;
        G->win_frames = u->frames;
    }
    __sync_lock_release(&G->lock);
}

// Plays one burst after another from the state the process is in, as long as they lead to something
// new, and remembers what they pass through.
static void trial(int from) {
    uint64_t last = 0;
    for (int f = A.bursts[from].frames;;) {
        burst_t u = {.seed = next_seed(), .parent = from};
        double start = A.bursts[from].prog, prog = start, dev = 0;
        int saved = -1, end = -1;
        rng_seed(u.seed);
        plan_t plan = new_plan();
        pstate_t s = player_state();
        for (int k = 0; k < LO.chunk; k++) {
            input_t i = plan_input(&plan, &s, start, k);
            if (!legal(i)) return;
            step(i);
            s = player_state();
            if (s.dead || s.hurt) {
                __sync_fetch_and_add(s.dead ? &G->died : &G->hurt, 1);
                return;
            }
            prog = progress(&s, prog, &dev);
            u.n = k + 1;
            u.frames = ++f;
            u.prog = prog;
            if (finished(&s, prog)) {
                report_finish(&u, &s);
                return;
            }
            if (dev > O.max_dev) {
                __sync_fetch_and_add(&G->far, 1);
                return;
            }
            if (prog - f < G->bar) {
                __sync_fetch_and_add(&G->late, 1);
                return;
            }
            uint64_t key = cell_key(&s, f);
            end = -1;
            if (key == last) continue;
            last = key;
            u.check = check_of();
            int place = prog < A.places ? (int)prog : A.places - 1;
            end = archive_put(&A, key, reward(&s, prog, dev, f), place, &u, rnd());
            if (end >= 0) saved = end;
        }
        if (saved < 0 || !chance(O.chain)) return;
        if (end < 0) { // the next burst starts here, so this state needs a number too
            u.check = check_of();
            end = archive_burst(&A, &u);
            if (end < 0) return;
        }
        from = end;
    }
}

// ---- workers -----------------------------------------------------------------------------------

// Which state to go on from: at times one on the movie's line or on the way to the fastest finish,
// else any place on the route with the same chance, and there one of a few random states. Among
// those, being ahead helps, and having been picked often does not.
static int pick(void) {
    double r = uniform(0, 1);
    if (r < O.root) return rnd() % A.roots;
    if (r < O.root + O.hot && G->nhot) return G->hot[rnd() % G->nhot];
    for (int tries = 0; tries < 1000; tries++) {
        int place = rnd() % A.places, n = A.c->listed[place];
        if (n > PLACE_CAP) n = PLACE_CAP;
        if (!n) continue;
        cell_t *best = NULL;
        double score = -1e18;
        for (int t = 0; t < O.tournament; t++) {
            cell_t *c = &A.cells[A.list[(size_t)place * PLACE_CAP + rnd() % n]];
            double v = c->reward - O.visits * log2(1 + c->picks);
            if (c->key && v > score) score = v, best = c;
        }
        if (!best) continue;
        __sync_fetch_and_add(&best->picks, 1);
        return best->burst;
    }
    return rnd() % A.roots;
}

static void job(int from) {
    int f = replay(from, NULL);
    if (f != A.bursts[from].frames || check_of() != A.bursts[from].check) {
        __sync_fetch_and_add(&G->errors, 1);
        dprintf(2, "MISMATCH burst %d: %d frames of %d\n", from, f, A.bursts[from].frames);
        _exit(3);
    }
    snap_alloc();
    snap_take();
    for (int t = 0; t < O.batch && !A.c->full; t++) {
        trial(from);
        snap_load();
        __sync_fetch_and_add(&G->trials, 1);
    }
    _exit(0);
}

static void worker(int id) {
    g_count = shared(4096);
    *g_count = (uint64_t)id << 48;
    while (now() < G->until && !A.c->full && !G->errors) {
        rng_seed(next_seed());
        int from = pick(), status;
        pid_t p = fork();
        if (!p) job(from);
        waitpid(p, &status, 0);
        if (!WIFEXITED(status) || (WEXITSTATUS(status) && WEXITSTATUS(status) != 3)) {
            __sync_fetch_and_add(&G->errors, 1);
            dprintf(2, "CRASH burst %d status %x\n", from, status);
        }
    }
    _exit(0);
}

// ---- the search --------------------------------------------------------------------------------

// The movie's own line: one root for every frame of it, and its cells.
static void add_movie(void) {
    A.roots = A.places;
    A.c->bursts = A.roots;
    pid_t p = fork();
    if (!p) {
        rng_seed(1);
        for (int f = 0; f < A.roots; f++) {
            pstate_t s = player_state();
            burst_t u = {.parent = -1 - f, .prog = f, .check = check_of(), .frames = f};
            A.bursts[f] = u;
            archive_put(&A, cell_key(&s, f), reward(&s, f, 0, f), f, &u, rnd());
            step(L->ref[f].in);
        }
        _exit(0);
    }
    waitpid(p, NULL, 0);
}

static void release(void *p, size_t bytes) {
    munmap(p, bytes);
}

// The inputs of a finish, played by the savestate-free child.
static int inputs_of(int burst, input_t *out) {
    int *n = shared(4096), got;
    pid_t p = fork();
    if (!p) {
        *n = replay(burst, out);
        _exit(0);
    }
    waitpid(p, NULL, 0);
    got = *n;
    munmap(n, 4096);
    return got;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t c = {0};
    int ok = argc > 1 && cfg_file(&c, argv[1]), nmovie;
    for (int i = 2; i < argc; i++)
        ok &= cfg_line(&c, argv[i]);
    if (!ok) {
        fprintf(stderr, "usage: scatter <config> [key=value ...]\n");
        return 1;
    }
    char *work = strdup(cfg_str(&c, "work", "work")), *out;
    input_t *movie = load_movie(cfg_str(&c, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&c, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    line_settings(&c);
    O.start = cfg_num(&c, "start", 0);
    O.workers = cfg_num(&c, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    O.seconds = cfg_num(&c, "seconds", 3600);
    O.patience = cfg_num(&c, "patience", 0);
    O.report = cfg_num(&c, "report", 60);
    O.batch = cfg_num(&c, "batch", 100);
    O.behind = cfg_num(&c, "behind", 8);
    O.max_dev = cfg_num(&c, "max_dev", 500);
    O.root = cfg_num(&c, "root", .05);
    O.hot = cfg_num(&c, "hot", .15);
    O.chain = cfg_num(&c, "chain", .5);
    O.tournament = cfg_num(&c, "tournament", 3);
    O.visits = cfg_num(&c, "visits", .25);
    O.q_time = cfg_num(&c, "quantize_time", 4);
    double cells = cfg_num(&c, "cells", 8e6), bursts = cfg_num(&c, "bursts", 6e7);
    // settings of route that mean nothing here, so that both can use one file
    static const char *const other[] = {"beam", "trials", "rounds", "per_parent"};
    for (int i = 0; i < 4; i++)
        cfg_str(&c, other[i], NULL);
    if (cfg_unknown(&c)) return 1;
    size_t size = 1024;
    while (size < cells && size < 1u << 30)
        size *= 2;
    if (LO.chunk < 1 || LO.chunk > MAX_CHUNK || O.start >= nmovie || O.batch < 1 ||
        O.tournament < 1 || O.q_time <= 0 || bursts < 2 * MAX_REF || bursts > 2e9) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }

    G = shared(sizeof *G);
    L = shared(sizeof *L);
    start_game(work);
    while (g_frame < O.start)
        step(movie[g_frame]);
    headless();

    UINT64 *digest = shared(4096);
    int n = nmovie - O.start;
    if (LO.goal && LO.goal < n) n = LO.goal;
    n = record(movie + O.start, n, L->ref, &L->nref, &L->exit_state, digest);
    if (!n) {
        printf("the movie does not finish from frame %d\n", O.start);
        return 1;
    }
    int first = n;
    double score = finish_score(&L->exit_state, n), t0 = now(), gained = t0;
    printf("movie: finishes on frame %d (%d frames)\n", O.start + n, n);
    archive_init(&A, size, (long)bursts, n, shared);
    G->win_score = score;
    G->bar = -O.behind;
    add_movie();

    input_t *in = shared(sizeof *in * 2 * MAX_REF);
    ref_t *tmp = shared(sizeof *tmp * MAX_REF);
    volatile int *ntmp = shared(4096);
    pstate_t *end = shared(sizeof *end);
    long trials = 0;
    while (now() - t0 < O.seconds && (!O.patience || now() - gained < O.patience)) {
        G->trials = G->died = G->hurt = G->far = G->late = G->wins = 0;
        G->seed = hash_mix((uint64_t)(now() * 1e6), trials);
        G->until = now() + O.report;
        if (G->until > t0 + O.seconds) G->until = t0 + O.seconds;
        for (int i = 0; i < O.workers; i++)
            if (!fork()) worker(i);
        while (wait(NULL) > 0) {
        }
        trials += G->trials;
        if (G->errors) {
            printf("STOPPED: %d jobs did not reproduce their state or crashed\n", G->errors);
            return 3;
        }
        if (G->win_score < score - 1e-6) {
            int m = inputs_of(G->win, in);
            if (m != G->win_frames || record(in, m, tmp, ntmp, end, digest) != m) {
                printf("STOPPED: a finish after %d frames did not replay (%d)\n", G->win_frames, m);
                return 3;
            }
            score = G->win_score;
            n = m;
            gained = now();
            printf("%.0fs: frame %d (%.3f)\n", now() - t0, O.start + n, score);
            if (!save_inputs(out, in, n)) return 1;
            G->nhot = 0;
            for (int b = G->win; b >= 0 && G->nhot < MAX_HOT; b = A.bursts[b].parent)
                if (b != G->win) G->hot[G->nhot++] = b; // nothing to do after the finish
            G->bar = first - n - O.behind;
        }
        double all = (G->trials + 1) / 100.;
        printf("  %.0fs: best %d (%.3f), %ld states, %ld bursts; %ld trials, %ld finishes, "
               "%.0f%% died, %.0f%% hurt, %.0f%% too far, %.0f%% too late, %ld dropped\n",
               now() - t0, O.start + n, score, A.c->cells, A.c->bursts, G->trials, G->wins,
               G->died / all, G->hurt / all, G->far / all, G->late / all, A.c->dropped);
        A.c->dropped = 0;
        int crowded = A.c->cells > .6 * A.size;
        if (A.c->full || crowded || A.c->bursts > .7 * A.max_bursts) {
            archive_clean(&A, crowded ? .5 : 1, G->hot, G->nhot, shared, release);
            while (A.c->bursts > .5 * A.max_bursts && A.c->cells > A.places)
                archive_clean(&A, .5, G->hot, G->nhot, shared, release);
            printf("  cleaned: %ld states, %ld bursts\n", A.c->cells, A.c->bursts);
        }
    }
    printf("result: frame %d (%d frames, %.3f), %ld trials\n", O.start + n, n, score, trials);
    fflush(stdout);
    _exit(0);
}
