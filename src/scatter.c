// Scatter search: the fastest way along a stage, starting from a movie that already finishes it.
//
//   scatter <config> [key=value ...]
//
// It remembers every kind of state it has seen, anywhere in the stage, with the best way to get
// there (archive.h). Then it does this over and over:
//
//   1. Pick one of those states, mostly at random.
//   2. Play a burst from it: `chunk` frames of random inputs.
//   3. Remember every state on the way that is new, or better than the one remembered before.
//
// Nothing is searched in order, so it can find a way that first loses time and gains it back later,
// and it can go on for as long as you like.
//
// `route` is the other search for the same job: it goes through the stage once, and keeps only the
// most promising states of each step.
#include "line.h"
#include "presence.h"
#include "archive.h"
#include "m_random.h"

#define MAX_HOT 2048 // most bursts remembered on the way to the fastest finish

// The settings. README.md explains each of them; round_time is quantize_time.
typedef struct {
    int start, workers, batch;
    double seconds, patience, report, behind, max_dev, root, hot, chain, round_time, visits;
    int tournament;
} options_t;

// What all workers share.
typedef struct {
    volatile long trials;                // attempts since the last report
    volatile long died, hurt, far, late; // of those, given up, by reason
    volatile long wins;                  // of those, finished
    volatile int lock;                   // 1 while a worker writes the fastest finish
    volatile int errors;
    volatile double win_score;    // the fastest finish: see finish_score()
    volatile int win, win_frames; // its last burst, and its frames
    double bar;   // how far ahead of the movie a state must be to be kept; below 0 is behind it
    double until; // when the workers stop for the next report
    int nhot, hot[MAX_HOT + 1]; // the bursts that lead to the fastest finish
    uint64_t seed;              // for the random numbers
} team_t;

static presence_t presence;    // the status in Discord; only the main process uses it
static const char *stage_name; // what the status calls the stage
static options_t opt;
static team_t *team;
static archive_t archive;

// Counts the seeds this worker has used. It is in shared memory, so loading a savestate does not
// rewind it and no seed is used twice.
static uint64_t *g_count;

static uint64_t next_seed(void) {
    return hash_mix(team->seed, (*g_count)++);
}

// A quick fingerprint of the game: the player's position and momentum, and the game's random seed.
// Playing the same inputs again has to give the same one.
static uint32_t fingerprint(void) {
    const mobj_t *body = players[consoleplayer].mo;
    uint64_t key = hash_mix(7, P_GetRandSeed());
    if (body) {
        key = hash_mix(hash_mix(hash_mix(key, body->x), body->y), body->z);
        key = hash_mix(hash_mix(hash_mix(key, body->momx), body->momy), body->momz);
    }
    return (uint32_t)(key >> 32);
}

// Which cell a state belongs to. Time counts too, because being early is not always better: enemies
// and platforms move.
static uint64_t cell_key(const player_state_t *state, int frames) {
    return hash_mix(state_key(state), quantize(frames, opt.round_time));
}

// ---- playing -----------------------------------------------------------------------------------

// Plays the whole way to the end of a burst, from the start frame: the movie's first frames, then
// every burst of the chain. Returns the number of frames. The inputs go to `out`, if it is given.
static int replay(int burst, input_t *out) {
    int chain[MAX_LINE], depth = 0, frames = 0, at = burst;
    for (; at >= 0 && depth < MAX_LINE; at = archive.bursts[at].parent)
        chain[depth++] = at;
    if (at >= 0) return -1; // the chain is too long
    for (; frames < -1 - at; frames++) {
        if (out) out[frames] = guide->line[frames].input;
        play_frame(guide->line[frames].input);
    }
    // the same seed makes the same plan again, and so the same inputs
    double from = frames;
    while (depth--) {
        const burst_t *this_burst = &archive.bursts[chain[depth]];
        if (this_burst->length) {
            random_seed(this_burst->seed);
            plan_t plan = new_plan();
            for (int n = 0; n < this_burst->length; n++) {
                player_state_t state = player_state();
                input_t input = plan_input(&plan, &state, from, n);
                if (out) out[frames] = input;
                frames++;
                play_frame(input);
            }
        }
        from = this_burst->line_pos;
    }
    return frames;
}

// A burst finished the stage: keep it if it is the fastest so far.
static void report_finish(const burst_t *burst, const player_state_t *state) {
    double score = finish_score(state, burst->total);
    __sync_fetch_and_add(&team->wins, 1);
    if (score >= team->win_score) return;
    while (__sync_lock_test_and_set(&team->lock, 1))
        cpu_relax();
    int number = score < team->win_score ? archive_burst(&archive, burst) : -1;
    if (number >= 0) {
        team->win = number;
        team->win_score = score;
        team->win_frames = burst->total;
    }
    __sync_lock_release(&team->lock);
}

// One attempt: plays a burst from the state the game is in now, the end of burst `from`, and
// remembers what it passes through. If that found anything new, another burst may follow from where
// it ended.
static void attempt(int from) {
    uint64_t last = 0;
    for (int frames = archive.bursts[from].total;;) {
        burst_t burst = {.seed = next_seed(), .parent = from};
        double start_pos = archive.bursts[from].line_pos, line_pos = start_pos, line_dist = 0;
        int last_saved = -1, end_burst = -1;
        random_seed(burst.seed);
        plan_t plan = new_plan();
        player_state_t state = player_state();
        for (int n = 0; n < line_opt.chunk; n++) {
            input_t input = plan_input(&plan, &state, start_pos, n);
            if (!legal(input)) return;
            play_frame(input);
            state = player_state();
            if (state.dead || state.hurt) {
                __sync_fetch_and_add(state.dead ? &team->died : &team->hurt, 1);
                return;
            }
            line_pos = progress(&state, line_pos, &line_dist);
            burst.length = n + 1;
            burst.total = ++frames;
            burst.line_pos = line_pos;
            if (finished(&state, line_pos)) {
                report_finish(&burst, &state);
                return;
            }
            if (line_dist > opt.max_dev) {
                __sync_fetch_and_add(&team->far, 1);
                return;
            }
            if (line_pos - frames < team->bar) {
                __sync_fetch_and_add(&team->late, 1);
                return;
            }
            uint64_t key = cell_key(&state, frames);
            end_burst = -1;
            if (key == last) continue; // still in the same cell as one frame ago
            last = key;
            burst.check = fingerprint();
            int place = line_pos < archive.places ? (int)line_pos : archive.places - 1;
            end_burst = archive_put(&archive, key, reward(&state, line_pos, line_dist, frames),
                                    place, &burst, random_bits());
            if (end_burst >= 0) last_saved = end_burst;
        }
        if (last_saved < 0 || !chance(opt.chain)) return;
        if (end_burst < 0) {
            // the next burst needs a parent, so store this one even if no cell uses it
            burst.check = fingerprint();
            end_burst = archive_burst(&archive, &burst);
            if (end_burst < 0) return;
        }
        from = end_burst;
    }
}

// ---- workers -----------------------------------------------------------------------------------

// Which state to go on from? Returns its burst. Sometimes it is one on the movie's line (`root`) or
// on the way to the fastest finish (`hot`). Otherwise it chooses a random place along the route,
// draws a few of its states at random (`tournament`) and takes the best. States that were picked
// often before count as worse (`visits`).
static int pick(void) {
    double choice = random_between(0, 1);
    if (choice < opt.root) return random_bits() % archive.roots;
    if (choice < opt.root + opt.hot && team->nhot) return team->hot[random_bits() % team->nhot];
    for (int tries = 0; tries < 1000; tries++) {
        int place = random_bits() % archive.places, listed = archive.counts->listed[place];
        if (listed > PLACE_CAP) listed = PLACE_CAP;
        if (!listed) continue;
        cell_t *best = NULL;
        double score = -1e18;
        for (int drawn = 0; drawn < opt.tournament; drawn++) {
            cell_t *cell =
                &archive
                     .cells[archive.by_place[(size_t)place * PLACE_CAP + random_bits() % listed]];
            double value = cell->reward - opt.visits * log2(1 + cell->picks);
            if (cell->key && value > score) score = value, best = cell;
        }
        if (!best) continue;
        __sync_fetch_and_add(&best->picks, 1);
        return best->burst;
    }
    return random_bits() % archive.roots;
}

// Gets to the end of a burst by playing the whole way there, then makes `batch` attempts from it.
static void job(int from) {
    int frames = replay(from, NULL);
    if (frames != archive.bursts[from].total || fingerprint() != archive.bursts[from].check) {
        __sync_fetch_and_add(&team->errors, 1);
        dprintf(2, "MISMATCH burst %d: %d frames of %d\n", from, frames,
                archive.bursts[from].total);
        _exit(3);
    }
    snap_alloc();
    snap_take();
    for (int tries = 0; tries < opt.batch && !archive.counts->full; tries++) {
        attempt(from);
        snap_load();
        __sync_fetch_and_add(&team->trials, 1);
    }
    _exit(0);
}

// Picks states and goes on from them until it is time for a report. There is one worker per
// processor thread. Each job runs in a child process, which starts as a copy of the game on the
// start frame.
static void worker(int id) {
    g_count = shared_memory(4096);
    *g_count = (uint64_t)id << 48;
    while (now() < team->until && !archive.counts->full && !team->errors) {
        random_seed(next_seed());
        int from = pick(), status;
        pid_t child = fork();
        if (!child) job(from);
        waitpid(child, &status, 0);
        if (!WIFEXITED(status) || (WEXITSTATUS(status) && WEXITSTATUS(status) != 3)) {
            __sync_fetch_and_add(&team->errors, 1);
            dprintf(2, "CRASH burst %d status %x\n", from, status);
        }
    }
    _exit(0);
}

// ---- the search --------------------------------------------------------------------------------

// Puts the movie's own line into the empty archive: one burst without frames for every frame of it.
// These are the roots, where the first attempts start.
static void add_movie(void) {
    archive.roots = archive.places;
    archive.counts->bursts = archive.roots;
    pid_t child = fork();
    if (!child) {
        random_seed(1);
        for (int frame = 0; frame < archive.roots; frame++) {
            player_state_t state = player_state();
            burst_t burst = {
                .parent = -1 - frame, .line_pos = frame, .check = fingerprint(), .total = frame};
            archive.bursts[frame] = burst;
            archive_put(&archive, cell_key(&state, frame), reward(&state, frame, 0, frame), frame,
                        &burst, random_bits());
            play_frame(guide->line[frame].input);
        }
        _exit(0);
    }
    waitpid(child, NULL, 0);
}

static void release(void *p, size_t bytes) {
    munmap(p, bytes);
}

// All inputs to the end of a burst. Plays them in a child process without savestates.
static int inputs_of(int burst, input_t *inputs) {
    int *frames = shared_memory(4096), result;
    pid_t child = fork();
    if (!child) {
        *frames = replay(burst, inputs);
        _exit(0);
    }
    waitpid(child, NULL, 0);
    result = *frames;
    munmap(frames, 4096);
    return result;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t config = {0};
    int ok = argc > 1 && cfg_file(&config, argv[1]), nmovie;
    for (int i = 2; i < argc; i++)
        ok &= cfg_line(&config, argv[i]);
    if (!ok) {
        fprintf(stderr, "usage: scatter <config> [key=value ...]\n");
        return 1;
    }
    char *work = strdup(cfg_str(&config, "work", "work")), *out;
    input_t *movie = load_movie(cfg_str(&config, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&config, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    line_settings(&config);
    opt.start = cfg_num(&config, "start", 0);
    opt.workers = cfg_num(&config, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    opt.seconds = cfg_num(&config, "seconds", 3600);
    opt.patience = cfg_num(&config, "patience", 0);
    opt.report = cfg_num(&config, "report", 60);
    opt.batch = cfg_num(&config, "batch", 100);
    opt.behind = cfg_num(&config, "behind", 8);
    opt.max_dev = cfg_num(&config, "max_dev", 500);
    opt.root = cfg_num(&config, "root", .05);
    opt.hot = cfg_num(&config, "hot", .15);
    opt.chain = cfg_num(&config, "chain", .5);
    opt.tournament = cfg_num(&config, "tournament", 3);
    opt.visits = cfg_num(&config, "visits", .25);
    opt.round_time = cfg_num(&config, "quantize_time", 4);
    double cells = cfg_num(&config, "cells", 8e6), bursts = cfg_num(&config, "bursts", 6e7);
    // settings of route that mean nothing here, so that both can use one file
    static const char *const other[] = {"beam", "trials", "rounds", "per_parent"};
    for (int i = 0; i < 4; i++)
        cfg_str(&config, other[i], NULL);
    presence_start(&presence, cfg_str(&config, "discord", NULL));
    stage_name = cfg_str(&config, "discord_stage", presence_default_name(argv[1]));
    if (cfg_unknown(&config)) return 1;
    size_t size = 1024;
    while (size < cells && size < 1u << 30)
        size *= 2;
    if (line_opt.chunk < 1 || line_opt.chunk > MAX_CHUNK || opt.start >= nmovie || opt.batch < 1 ||
        opt.tournament < 1 || opt.round_time <= 0 || bursts < 2 * MAX_LINE || bursts > 2e9) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }

    team = shared_memory(sizeof *team);
    guide = shared_memory(sizeof *guide);
    // play the movie up to the start frame; all workers begin there
    start_game(work);
    while (g_frame < opt.start)
        play_frame(movie[g_frame]);
    go_headless();

    UINT64 *digest = shared_memory(4096);
    int frames = nmovie - opt.start;
    if (line_opt.goal && line_opt.goal < frames) frames = line_opt.goal;
    frames = record_line(movie + opt.start, frames, guide->line, &guide->length, &guide->exit_state,
                         digest);
    if (!frames) {
        printf("the movie does not finish from frame %d\n", opt.start);
        return 1;
    }
    int movie_frames = frames;
    double score = finish_score(&guide->exit_state, frames), began = now(), last_gain = began;
    printf("movie: finishes on frame %d (%d frames)\n", opt.start + frames, frames);
    archive_init(&archive, size, (long)bursts, frames, shared_memory);
    team->win_score = score;
    team->bar = -opt.behind;
    add_movie();

    input_t *inputs = shared_memory(sizeof *inputs * 2 * MAX_LINE);
    line_frame_t *new_line = shared_memory(sizeof *new_line * MAX_LINE);
    volatile int *new_length = shared_memory(4096);
    player_state_t *end = shared_memory(sizeof *end);
    long trials = 0;
    // every pass of this loop is the time between two reports
    while (now() - began < opt.seconds && (!opt.patience || now() - last_gain < opt.patience)) {
        team->trials = team->died = team->hurt = team->far = team->late = team->wins = 0;
        team->seed = hash_mix((uint64_t)(now() * 1e6), trials);
        team->until = now() + opt.report;
        if (team->until > began + opt.seconds) team->until = began + opt.seconds;
        for (int i = 0; i < opt.workers; i++)
            if (!fork()) worker(i);
        while (wait(NULL) > 0) {
        }
        trials += team->trials;
        if (team->errors) {
            printf("STOPPED: %d jobs did not reproduce their state or crashed\n", team->errors);
            return 3;
        }
        if (team->win_score < score - 1e-6) { // faster: check that it replays, then save it
            int found = inputs_of(team->win, inputs);
            if (found != team->win_frames ||
                record_line(inputs, found, new_line, new_length, end, digest) != found) {
                printf("STOPPED: a finish after %d frames did not replay (%d)\n", team->win_frames,
                       found);
                return 3;
            }
            score = team->win_score;
            frames = found;
            last_gain = now();
            printf("%.0fs: frame %d (%.3f)\n", now() - began, opt.start + frames, score);
            if (!save_inputs(out, inputs, frames)) return 1;
            team->nhot = 0;
            for (int b = team->win; b >= 0 && team->nhot < MAX_HOT; b = archive.bursts[b].parent)
                if (b != team->win) team->hot[team->nhot++] = b; // nothing to do after the finish
            team->bar = movie_frames - frames - opt.behind;
        }
        double percent = (team->trials + 1) / 100.;
        printf("  %.0fs: best %d (%.3f), %ld states, %ld bursts; %ld trials, %ld finishes, "
               "%.0f%% died, %.0f%% hurt, %.0f%% too far, %.0f%% too late, %ld dropped\n",
               now() - began, opt.start + frames, score, archive.counts->cells,
               archive.counts->bursts, team->trials, team->wins, team->died / percent,
               team->hurt / percent, team->far / percent, team->late / percent,
               archive.counts->dropped);
        archive.counts->dropped = 0;
        char details[160], state[128];
        snprintf(details, sizeof details, "scatter: %s", stage_name);
        snprintf(state, sizeof state, "best: finish on frame %d, %.0f seconds in",
                 opt.start + frames, now() - began);
        presence_update(&presence, details, state);
        int crowded = archive.counts->cells > .6 * archive.size;
        if (archive.counts->full || crowded || archive.counts->bursts > .7 * archive.max_bursts) {
            archive_clean(&archive, crowded ? .5 : 1, team->hot, team->nhot, shared_memory,
                          release);
            while (archive.counts->bursts > .5 * archive.max_bursts &&
                   archive.counts->cells > archive.places)
                archive_clean(&archive, .5, team->hot, team->nhot, shared_memory, release);
            printf("  cleaned: %ld states, %ld bursts\n", archive.counts->cells,
                   archive.counts->bursts);
        }
    }
    printf("result: frame %d (%d frames, %.3f), %ld trials\n", opt.start + frames, frames, score,
           trials);
    fflush(stdout);
    _exit(0);
}
