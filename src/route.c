// Route search: the fastest way along a stage, starting from a movie that already finishes it.
//
//   route <config> [key=value ...]
//
// It goes through the stage in steps of a few frames (`chunk`). Every step does the same:
//
//   1. Take all states kept so far. They are all on the same frame. At first there is only one, the
//      start of the stage.
//   2. Play each of them `chunk` frames further, in many random ways. This gives up to `trials`
//      results, all on the same later frame.
//   3. Of results that are almost the same, keep only the best.
//   4. Keep the most promising of the rest. They are called the beam, and `beam` is how many fit.
//      The next step starts from these.
//
// "Promising" means ahead of the movie at the same place, and fast; see reward() in line.h. Keeping
// thousands of states instead of one matters, because the fastest start is often not the start of
// the fastest run.
//
// As all states are on the same frame, the first step in which one finishes also has the fastest
// finish, and the search ends there. The movie's own line is never dropped, so the result cannot be
// slower than the movie.
#include "line.h"
#include "presence.h"

#define MAX_STEPS 400

// The beam is divided into bands by distance from the movie's line: up to 20 map units, up to 60
// and so on. Every band has its own share of the places. Some attempts look far ahead but lead
// nowhere, such as a missed spring or a corner cut into a dead end. They are usually far from the
// line, so this way they cannot push out the smaller but real gains near it.
#define BANDS 5
static const double BAND[BANDS] = {20, 60, 150, 300, 1e18};

// The settings. README.md explains each of them.
typedef struct {
    int start, workers, beam, per_parent, batch, rounds;
    long trials;
    double max_dev;
} options_t;

// The result of one attempt. It holds only its own few inputs; the ones before are in its parent.
typedef struct {
    int parent;      // the state it started from: its number in the beam of the step before
    int frames;      // inputs it has: a whole chunk, or less if it finished the stage
    int is_movie;    // 1: the movie's own line
    float reward;    // how promising it is
    float line_pos;  // where along the movie's line it is, in frames
    float line_dist; // how far from the line, in map units
    UINT64 digest;   // the game's fingerprint of its whole state, to check replays with
    input_t inputs[MAX_CHUNK];
} result_t;

// What all workers share.
typedef struct {
    volatile long jobs;            // jobs handed out in this step
    volatile long trials;          // attempts made in this step
    volatile long died, hurt, far; // attempts given up, by reason; far: over max_dev from the line
    volatile int lock;             // 1 while a worker writes the fastest finish
    volatile int errors;
    volatile int wins; // attempts that finished
    long dropped;      // results lost because the table was full
    // the fastest finish
    double win_score;
    int win_step, win_frames;
    result_t win;
    int step;                       // the current step, from 0
    int kept_states[MAX_STEPS + 1]; // how many states were kept, by step
    double seed;                    // for the random numbers
} team_t;

static options_t opt;
static team_t *team;
static result_t *beam[MAX_STEPS + 1]; // beam[k]: the states kept after k steps
static dedup_t results;               // this step's results, without duplicates
static presence_t presence;           // the status in Discord; only this main process uses it
static const char *stage_name;        // what the status calls the stage
static int best_finish;               // the frame of the fastest finish so far, in the movie
static char partial_path[4200];       // out/partial.bin, see save_partial()
static const char *out_dir;           // the `out` folder
static int line_from_file;            // 1 while the line comes from the `line` file, not a movie

// ---- workers -----------------------------------------------------------------------------------
//
// A worker is a copy of this program; there is one per processor thread. A step's attempts are
// divided into jobs. A job gets the game to one kept state, takes a savestate there, and makes
// `batch` attempts from it.

// An attempt finished the stage: keep it if it is the fastest so far.
static void report_finish(const result_t *result, const player_state_t *state, int frames) {
    double score = finish_score(state, frames);
    while (__sync_lock_test_and_set(&team->lock, 1))
        cpu_relax();
    team->wins++;
    if (score < team->win_score) {
        team->win_score = score;
        team->win = *result;
        team->win.digest = chimera_state_digest();
        team->win_step = team->step;
        team->win_frames = frames;
    }
    __sync_lock_release(&team->lock);
}

// One attempt: plays a chunk from the state the game is in now, and offers the result for the next
// beam. `from` is that state, number `parent` in the beam, reached after `frames_before` frames.
// With `replay` it plays the movie's own inputs instead of a new plan.
static void attempt(result_t *result, const result_t *from, int parent, int frames_before,
                    int replay) {
    plan_t plan = new_plan();
    double line_pos = from->line_pos, line_dist = 0;
    result->parent = parent;
    result->is_movie = replay;
    result->frames = 0;
    player_state_t state = player_state();
    for (int n = 0; n < line_opt.chunk; n++) {
        int frame = frames_before + n;
        input_t input = replay
                            ? guide->line[frame < guide->length ? frame : guide->length - 1].input
                            : plan_input(&plan, &state, from->line_pos, n);
        if (!legal(input)) return;
        play_frame(input);
        result->inputs[result->frames++] = input;
        state = player_state();
        if (state.dead || (state.hurt && !replay)) {
            __sync_fetch_and_add(state.dead ? &team->died : &team->hurt, 1);
            return;
        }
        line_pos = progress(&state, line_pos, &line_dist);
        if (finished(&state, line_pos)) {
            report_finish(result, &state, frame + 1);
            return;
        }
        if (line_dist > opt.max_dev && !replay) {
            __sync_fetch_and_add(&team->far, 1);
            return;
        }
        if (n < line_opt.chunk - 1) continue;
        result->line_pos = line_pos;
        result->line_dist = line_dist;
        result->reward = reward(&state, line_pos, line_dist, frame + 1);
        result->digest = chimera_state_digest();
        // the movie's line gets a key and a reward that nothing else has, so nothing can replace it
        dedup_put(&results, replay ? 2 : state_key(&state), replay ? 1e9 : result->reward, result);
        return;
    }
}

// All inputs from the start frame to a kept state: those of its parent, then its own. Returns how
// many.
static int path_to(int step, int index, input_t *out) {
    if (!step) return 0;
    const result_t *kept = &beam[step][index];
    int length = path_to(step - 1, kept->parent, out);
    memcpy(out + length, kept->inputs, kept->frames * sizeof *out);
    return length + kept->frames;
}

// Gets to one kept state by playing all its inputs, then makes `batch` attempts from there.
static void job(long id, input_t *path, result_t *result) {
    int step = team->step, index = id % team->kept_states[step];
    const result_t *from = &beam[step][index];
    random_seed((unsigned long long)(team->seed * 1e6) ^ (id * 1000003ULL + step * 7919ULL));
    int frames = path_to(step, index, path);
    for (int i = 0; i < frames; i++)
        play_frame(path[i]);
    if (step && chimera_state_digest() != from->digest) { // the same inputs must give the same game
        __sync_fetch_and_add(&team->errors, 1);
        player_state_t s = player_state();
        dprintf(2,
                "MISMATCH step %d state %d parent %d frame %d: %.3f %.3f %.3f mom %.3f %.3f %.3f\n",
                step, index, from->parent, g_frame, s.x, s.y, s.z, s.momx, s.momy, s.momz);
        _exit(3);
    }
    snap_alloc();
    snap_take();
    for (int tries = 0; tries < opt.batch; tries++) {
        attempt(result, from, index, frames,
                from->is_movie && id < team->kept_states[step] && tries == 0);
        snap_load();
        __sync_fetch_and_add(&team->trials, 1);
    }
    _exit(0);
}

// Does jobs until none are left. Each runs in a child process, which starts as a copy of the game
// on the start frame and is thrown away afterwards.
static void worker(long job_count) {
    input_t *path = shared_memory(sizeof *path * MAX_CHUNK * MAX_STEPS);
    result_t *result = shared_memory(sizeof *result);
    for (long id; (id = __sync_fetch_and_add(&team->jobs, 1)) < job_count;) {
        pid_t child = fork();
        int status;
        if (!child) job(id, path, result);
        waitpid(child, &status, 0);
        if (!WIFEXITED(status) || (WEXITSTATUS(status) && WEXITSTATUS(status) != 3)) {
            __sync_fetch_and_add(&team->errors, 1);
            dprintf(2, "CRASH step %d job %ld status %x\n", team->step, id, status);
        }
    }
    _exit(0);
}

// ---- the search --------------------------------------------------------------------------------

// For sorting: the highest reward first.
static int by_reward(const void *a, const void *b) {
    float x = (*(result_t **)a)->reward, y = (*(result_t **)b)->reward;
    return (x < y) - (x > y);
}

// What select_beam() did, for the log.
typedef struct {
    int unique;        // results without duplicates
    int kept[BANDS];   // how many were kept, by band
    float best[BANDS]; // the best reward, by band
} selection_t;

// Chooses the states the next step starts from: the movie's line, then the best of every band up to
// its share, then the best of what is left until the beam is full. Returns how many.
//
// One parent may only add `per_parent` results, so that the beam does not fill with variations of
// one state. The first steps have few parents; there each may add more.
static int select_beam(int step, selection_t *sel) {
    result_t **sorted = malloc(results.size * sizeof *sorted);
    int *from_parent = calloc(opt.beam, sizeof *from_parent), count = 0, kept = 0;
    int parent_limit = 2 * opt.beam / team->kept_states[step], share = (opt.beam - 1) / BANDS;
    if (parent_limit < opt.per_parent) parent_limit = opt.per_parent;
    memset(sel, 0, sizeof *sel);
    for (size_t i = 0; i < results.size; i++) {
        if (!results.slots[i].key) continue;
        result_t *c = (result_t *)(results.items + i * results.item);
        if (c->is_movie)
            beam[step + 1][kept++] = *c;
        else
            sorted[count++] = c;
    }
    qsort(sorted, count, sizeof *sorted, by_reward);
    // first pass: every band up to its share. Second pass: the best of the rest
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < count && kept < opt.beam; i++) {
            if (!sorted[i]) continue;
            int band = 0;
            while (sorted[i]->line_dist > BAND[band])
                band++;
            if ((!pass && sel->kept[band] >= share) ||
                from_parent[sorted[i]->parent] >= parent_limit)
                continue;
            if (!sel->kept[band]++) sel->best[band] = sorted[i]->reward;
            from_parent[sorted[i]->parent]++;
            beam[step + 1][kept++] = *sorted[i];
            sorted[i] = NULL;
        }
    sel->unique = count;
    free(sorted);
    free(from_parent);
    return kept;
}

// Writes inputs to a file in the `out` folder, without a message in the log.
static void save_inputs_quietly(const char *name, const input_t *inputs, int n) {
    char path[4200];
    snprintf(path, sizeof path, "%s/%s", out_dir, name);
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) return;
    if (write(file, inputs, n * sizeof *inputs) != (ssize_t)(n * sizeof *inputs))
        dprintf(2, "%s: short write\n", name);
    close(file);
}

// Saves the inputs of the best state kept after this step as partial.bin in the `out` folder,
// from the start frame. If a search goes wrong later, for example when every kept state is stuck,
// a new search can start from this file instead of from the beginning.
static void save_partial(int step) {
    static input_t path[MAX_CHUNK * MAX_STEPS];
    int best = -1;
    for (int i = 0; i < team->kept_states[step]; i++)
        if (!beam[step][i].is_movie && (best < 0 || beam[step][i].reward > beam[step][best].reward))
            best = i;
    if (best < 0) return;
    int n = path_to(step, best, path);
    // also keep one file for every step, partial-<frame>.bin, to go back further than the last step
    char name[64];
    snprintf(name, sizeof name, "partial-%d.bin", opt.start + n);
    save_inputs_quietly(name, path, n);
    int file = open(partial_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) return;
    if (write(file, path, n * sizeof *path) != (ssize_t)(n * sizeof *path))
        dprintf(2, "partial.bin: short write\n");
    close(file);
}

// The first line of the Discord status, such as "route: Greenflower 1".
static const char *details_text(void) {
    static char text[160];
    snprintf(text, sizeof text, "route: %s", stage_name);
    return text;
}

// One round: goes through the stage step by step until a state finishes. Writes the inputs of the
// fastest finish to `out` and returns how many, or 0 if nothing finished.
static int search(int round, input_t *out) {
    memset(&beam[0][0], 0, sizeof(result_t));
    beam[0][0].is_movie = !line_from_file; // a line from a file has no inputs to replay
    team->kept_states[0] = 1;
    team->win_score = 1e9;
    team->wins = 0;
    team->seed = now() + round;
    for (int step = 0; step < MAX_STEPS; step++) {
        double began = now();
        dedup_clear(&results);
        team->step = step;
        team->jobs = team->trials = team->died = team->hurt = team->far = 0;
        long job_count = (opt.trials + opt.batch - 1) / opt.batch;
        if (job_count < team->kept_states[step]) job_count = team->kept_states[step];
        for (int i = 0; i < opt.workers; i++)
            if (!fork()) worker(job_count);
        while (wait(NULL) > 0) {
        }
        if (team->errors) {
            printf("STOPPED: %d jobs did not reproduce their state or crashed\n", team->errors);
            exit(3);
        }
        if (team->wins) {
            printf("  step %d: %d finishes, best after %d frames (%.3f)\n", step, team->wins,
                   team->win_frames, team->win_score);
            int n = path_to(team->win_step, team->win.parent, out);
            memcpy(out + n, team->win.inputs, team->win.frames * sizeof *out);
            return n + team->win.frames;
        }
        selection_t selected;
        double percent = team->trials / 100.;
        team->kept_states[step + 1] = select_beam(step, &selected);
        printf("  step %d frame %d: %d states kept of %d; ahead (by distance from the line)", step,
               opt.start + (step + 1) * line_opt.chunk, team->kept_states[step + 1],
               selected.unique);
        for (int band = 0; band < BANDS; band++)
            if (selected.kept[band] && band < BANDS - 1)
                printf(" <%.0f: %.2f", BAND[band], selected.best[band]);
            else if (selected.kept[band])
                printf(" more: %.2f", selected.best[band]);
        printf("; %ld trials, %.0f%% died, %.0f%% hurt, %.0f%% too far, %ld dropped, %.1fs\n",
               team->trials, team->died / percent, team->hurt / percent, team->far / percent,
               *results.dropped, now() - began);
        fflush(stdout);
        char state[128];
        snprintf(state, sizeof state, "best: finish on frame %d, step %d at frame %d", best_finish,
                 step + 1, opt.start + (step + 1) * line_opt.chunk);
        presence_update(&presence, details_text(), state);
        if (!team->kept_states[step + 1]) return 0;
        save_partial(step + 1);
    }
    return 0;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t config = {0};
    if (argc < 2 || !cfg_file(&config, argv[1])) {
        fprintf(stderr, "usage: route <config> [key=value ...]\n");
        return 1;
    }
    for (int i = 2; i < argc; i++)
        if (!cfg_line(&config, argv[i])) {
            fprintf(stderr, "not key=value: %s\n", argv[i]);
            return 1;
        }
    char *work = strdup(cfg_str(&config, "work", "work")), *out;
    int nmovie;
    input_t *movie = load_movie(cfg_str(&config, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&config, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    snprintf(partial_path, sizeof partial_path, "%s/partial.bin", out);
    out_dir = out;
    opt.start = cfg_num(&config, "start", 0);
    opt.workers = cfg_num(&config, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    opt.beam = cfg_num(&config, "beam", 2000);
    opt.per_parent = cfg_num(&config, "per_parent", 20);
    opt.batch = cfg_num(&config, "batch", 200);
    opt.trials = cfg_num(&config, "trials", 400000);
    opt.rounds = cfg_num(&config, "rounds", 1);
    opt.max_dev = cfg_num(&config, "max_dev", 500);
    line_settings(&config);
    presence_start(&presence, cfg_str(&config, "discord", NULL));
    stage_name = cfg_str(&config, "discord_stage", NULL);
    if (!stage_name) stage_name = presence_default_name(argv[1]);
    const char *line_file = cfg_str(&config, "line", NULL);
    if (cfg_unknown(&config)) return 1;
    if (line_opt.chunk < 1 || line_opt.chunk > MAX_CHUNK || opt.beam < 2 || opt.start >= nmovie ||
        opt.batch < 1) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }

    team = shared_memory(sizeof *team);
    guide = shared_memory(sizeof *guide);
    for (int i = 0; i <= MAX_STEPS; i++)
        beam[i] = shared_memory(sizeof(result_t) * opt.beam);
    results.size = 1 << 19;
    results.item = sizeof(result_t);
    results.slots = shared_memory(results.size * sizeof(slot_t));
    results.items = shared_memory(results.size * results.item);
    results.dropped = &team->dropped;

    // with `line`, the line to follow comes from that file; it is read now, before the game
    // changes the folder
    int line_points = line_file ? load_line_file(line_file) : 0;
    if (line_file && !line_points) {
        printf("no points in %s\n", line_file);
        return 1;
    }

    // play the movie up to the start frame; all workers begin there
    start_game(work);
    while (g_frame < opt.start)
        play_frame(movie[g_frame]);
    go_headless();

    // the movie's line from there to the finish
    input_t *best = shared_memory(sizeof *best * MAX_CHUNK * MAX_STEPS),
            *found_inputs = shared_memory(sizeof *found_inputs * MAX_CHUNK * MAX_STEPS);
    UINT64 *digest = shared_memory(4096);
    int frames = nmovie - opt.start;
    if (line_opt.goal && line_opt.goal < frames) frames = line_opt.goal;
    double score;
    if (line_points) {
        // nothing to beat yet: any finish is kept, and the next round follows it
        frames = line_points;
        score = 1e9;
        line_from_file = 1;
        printf("line: %d points from %s; the movie's own inputs are not used\n", line_points,
               line_file);
    } else {
        frames = record_line(movie + opt.start, frames, guide->line, &guide->length,
                             &guide->exit_state, digest);
        if (!frames) {
            printf("the movie does not finish from frame %d\n", opt.start);
            return 1;
        }
        memcpy(best, movie + opt.start, frames * sizeof *best);
        score = finish_score(&guide->exit_state, frames);
        printf("movie: finishes on frame %d (%d frames)\n", opt.start + frames, frames);
    }
    best_finish = opt.start + frames;

    // every round starts from the best line so far
    line_frame_t *new_line = shared_memory(sizeof *new_line * MAX_LINE);
    volatile int *new_length = shared_memory(4096);
    for (int round = 1; round <= opt.rounds; round++) {
        printf("round %d\n", round);
        int found = search(round, found_inputs);
        // a finish only counts if it comes out the same when played without savestates
        player_state_t *end = shared_memory(sizeof *end);
        int replayed =
            found ? record_line(found_inputs, found, new_line, new_length, end, digest) : 0;
        if (!found || replayed != found || *digest != team->win.digest) {
            printf("round %d: no finish that replays (%d, %d)\n", round, found, replayed);
            continue;
        }
        double new_score = finish_score(end, found);
        printf("round %d: frame %d (%.3f), best so far %d (%.3f)\n", round, opt.start + found,
               new_score, opt.start + frames, score);
        if (new_score < score - 1e-6) { // the next round starts from the new line
            score = new_score, frames = found;
            memcpy(best, found_inputs, frames * sizeof *best);
            memcpy(guide->line, new_line, sizeof *new_line * *new_length);
            guide->length = *new_length;
            if (line_opt.goal) line_opt.goal = frames; // the same place, on the new line
            best_finish = opt.start + frames;
            line_from_file = 0; // from now on the line is a movie's, and can be replayed
            guide->from_file = 0;
            if (!save_inputs(out, best, frames)) return 1;
        }
    }
    printf("result: frame %d (%d frames, %.3f)\n", opt.start + frames, frames, score);
    fflush(stdout);
    _exit(0);
}
