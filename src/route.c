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
#include "line.h"

#define MAX_STEPS 400

// Distances from the line. Each band has its own share of the beam: a false lead far from the line
// (a missed spring, a cut corner that leads nowhere) cannot push out smaller real ones near it.
#define BANDS 5
static const double BAND[BANDS] = {20, 60, 150, 300, 1e18};

typedef struct {
    int start, workers, beam, per_parent, batch, rounds;
    long trials;
    double max_dev;
} opts_t;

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
    volatile int lock, errors, wins;
    long dropped;
    double win_score;
    int win_step, win_frames;
    cand_t win;
    int step, nbeam[MAX_STEPS + 1];
    double seed;
} shared_t;

static opts_t O;
static shared_t *G;
static cand_t *BEAM[MAX_STEPS + 1]; // BEAM[k]: the states kept after k chunks
static dedup_t D;

// ---- workers -----------------------------------------------------------------------------------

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
    for (int k = 0; k < LO.chunk; k++) {
        int f = frames0 + k;
        input_t i = replay ? L->ref[f < L->nref ? f : L->nref - 1].in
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
        if (k < LO.chunk - 1) continue;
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
               O.start + (st + 1) * LO.chunk, G->nbeam[st + 1], sel.unique);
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
    O.workers = cfg_num(&c, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    O.beam = cfg_num(&c, "beam", 2000);
    O.per_parent = cfg_num(&c, "per_parent", 20);
    O.batch = cfg_num(&c, "batch", 200);
    O.trials = cfg_num(&c, "trials", 400000);
    O.rounds = cfg_num(&c, "rounds", 1);
    O.max_dev = cfg_num(&c, "max_dev", 500);
    line_settings(&c);
    if (cfg_unknown(&c)) return 1;
    if (LO.chunk < 1 || LO.chunk > MAX_CHUNK || O.beam < 2 || O.start >= nmovie || O.batch < 1) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }

    G = shared(sizeof *G);
    L = shared(sizeof *L);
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
    if (LO.goal && LO.goal < n) n = LO.goal;
    n = record(movie + O.start, n, L->ref, &L->nref, &L->exit_state, digest);
    if (!n) {
        printf("the movie does not finish from frame %d\n", O.start);
        return 1;
    }
    memcpy(best, movie + O.start, n * sizeof *best);
    double score = finish_score(&L->exit_state, n);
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
            memcpy(L->ref, tmp, sizeof *tmp * *ntmp);
            L->nref = *ntmp;
            if (LO.goal) LO.goal = n; // the same place, on the new line
            if (!save_inputs(out, best, n)) return 1;
        }
    }
    printf("result: frame %d (%d frames, %.3f)\n", O.start + n, n, score);
    fflush(stdout);
    _exit(0);
}
