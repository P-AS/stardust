// The movie's line, for `route` and `scatter`.
//
// Both searches start from a movie that already finishes the stage. Its "line" is the path it
// takes: where the player is on every frame. The code here answers three questions with it:
// - Where along the line is this state, and how far from it? (progress)
// - Is it ahead of the movie there, and by how much? (reward)
// - What could be tried next? (new_plan, plan_input)
#ifndef LINE_H
#define LINE_H
#include <sys/wait.h>
#include "engine.h"
#include "config.h"
#include "dedup.h"

#define MAX_CHUNK 32  // largest allowed `chunk`
#define MAX_LINE 4096 // longest line, in frames

// One frame of the movie's line.
typedef struct {
    player_state_t state; // before the input
    input_t input;
    unsigned short direction; // where the input makes the player face; a full circle is 65536
} line_frame_t;

// What every attempt is compared with.
typedef struct {
    volatile int length;       // entries in `line`: the movie's frames, and one more for the finish
    volatile int from_file;    // 1: the line was read from a file and its inputs are made up
    player_state_t exit_state; // where the first movie finished, see finish_score()
    line_frame_t line[MAX_LINE];
} guide_t;
static guide_t *guide;

// The settings both searches have. README.md explains each of them.
static struct {
    int chunk, goal;
    double z_weight, speed_weight, dev_weight, dash_weight, explore, round_position, round_momentum;
} line_opt;

// Reads them, with the defaults.
static void line_settings(config_t *c) {
    line_opt.chunk = cfg_num(c, "chunk", 12);
    line_opt.goal = cfg_num(c, "goal", 0);
    line_opt.z_weight = cfg_num(c, "z_weight", .5);
    line_opt.speed_weight = cfg_num(c, "speed_weight", 4);
    line_opt.dev_weight = cfg_num(c, "dev_weight", 0);
    line_opt.dash_weight = cfg_num(c, "dash_weight", 0);
    line_opt.explore = cfg_num(c, "explore", .3);
    line_opt.round_position = cfg_num(c, "quantize_position", 16);
    line_opt.round_momentum = cfg_num(c, "quantize_momentum", 2);
}

// The game counts angles from 0 to 65535 for a full circle; C's sin() and cos() use radians.
static double from_game_angle(unsigned short angle) {
    return angle * (2 * M_PI / 65536);
}
static unsigned short to_game_angle(double radians) {
    return (unsigned short)(long long)floor(radians * (65536 / (2 * M_PI)) + .5);
}

// Is the search done here: the stage finished, or the place set by `goal` reached?
static int finished(const player_state_t *state, double line_pos) {
    return line_opt.goal ? line_pos >= line_opt.goal : state->exiting;
}

// Speed shoes make such a difference that a state with them and one without cannot be compared.
// They may run out a little earlier or later than in the movie, so near the end both count as the
// same. A line read from a file (see load_line_file) does not know about shoes: its points have
// `shoes` set to -1, and then any state counts as the same.
static int same_shoes(const player_state_t *a, const player_state_t *b) {
    enum { MARGIN = 70 }; // frames
    if (a->shoes < 0 || b->shoes < 0) return 1;
    return !(a->shoes > MARGIN && !b->shoes) && !(b->shoes > MARGIN && !a->shoes);
}

// Reads a line to follow from a text file instead of taking it from a movie, for a stage that has
// no movie yet. The file has one point for every frame: "x y z" in map units, one line each, such
// as the positions of a ghost (a replay of someone else's run). Empty lines and lines starting with
// '#' are skipped.
//
// Only the points are used. The input of every point is made up: forward 50 toward the next point,
// no buttons. Attempts change it as they would change a movie's inputs, so jumps and spins are
// found by the search itself. Returns the number of points, or 0 if the file cannot be read.
static int load_line_file(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) {
        perror(path);
        return 0;
    }
    char text[256];
    int n = 0;
    while (n < MAX_LINE - 1 && fgets(text, sizeof text, file)) {
        player_state_t *point = &guide->line[n].state;
        memset(&guide->line[n], 0, sizeof guide->line[n]);
        if (text[0] == '#' || sscanf(text, "%lf %lf %lf", &point->x, &point->y, &point->z) != 3)
            continue;
        point->shoes = -1;
        n++;
    }
    fclose(file);
    if (n < 2) return 0;
    for (int i = 0; i < n; i++) {
        player_state_t *point = &guide->line[i].state;
        const player_state_t *next = &guide->line[i + 1 < n ? i + 1 : i].state,
                             *before = &guide->line[i ? i - 1 : 0].state;
        // the momentum is how far the line moves from one frame to the next
        point->momx = i + 1 < n ? next->x - point->x : point->x - before->x;
        point->momy = i + 1 < n ? next->y - point->y : point->y - before->y;
        point->momz = i + 1 < n ? next->z - point->z : point->z - before->z;
        point->speed = hypot(point->momx, point->momy);
        guide->line[i].input = (input_t){50, 0, 0, 0, 0};
        guide->line[i].direction = point->speed > 0 ? to_game_angle(atan2(point->momy, point->momx))
                                                    : (i ? guide->line[i - 1].direction : 0);
    }
    guide->line[n] = guide->line[n - 1];
    guide->length = n + 1;
    guide->from_file = 1;
    guide->exit_state = guide->line[n - 1].state;
    return n;
}

// Where along the movie's line is this state? The answer is in frames of the movie, with a
// fraction: 80.5 means halfway between where the movie is after 80 and after 81 frames. `line_dist`
// becomes the distance from the line, in map units.
//
// It finds the nearest point of the line, but only looks near `from`, the place one frame ago. So a
// route that crosses itself causes no mix-up. It also skips parts of the line where the movie has
// speed shoes and this state has not, or the other way round: skipping the shoes is not progress.
static double progress(const player_state_t *s, double from, double *line_dist) {
    int first = (int)from - 12, last = (int)from + 3 * line_opt.chunk + 12, best_frame = -1;
    if (first < 0) first = 0;
    if (last > guide->length - 2) last = guide->length - 2;
    double nearest = 1e18, best_part = 0;
    for (int i = first; i <= last; i++) {
        const player_state_t *a = &guide->line[i].state, *b = &guide->line[i + 1].state;
        if (!same_shoes(a, s)) continue;
        // the nearest point on the straight piece from a to b: `part` is 0 at a and 1 at b
        double dx = b->x - a->x, dy = b->y - a->y, dz = (b->z - a->z) * line_opt.z_weight;
        double px = s->x - a->x, py = s->y - a->y, pz = (s->z - a->z) * line_opt.z_weight;
        double length = dx * dx + dy * dy + dz * dz,
               part = length > 0 ? (px * dx + py * dy + pz * dz) / length : 0;
        part = part < 0 ? 0 : part > 1 ? 1 : part;
        double ex = px - part * dx, ey = py - part * dy, ez = pz - part * dz,
               distance = ex * ex + ey * ey + ez * ez;
        if (distance < nearest) nearest = distance, best_frame = i, best_part = part;
    }
    *line_dist = best_frame < 0 ? 1e9 : sqrt(nearest);
    return best_frame < 0 ? from : best_frame + best_part;
}

// How promising a state is; higher is better. It is counted in frames: how far ahead of the movie
// it is at the same place, plus `speed_weight` times how much faster it is there. With the default
// of 4, being 10% faster counts like being 0.4 frames ahead. With `dev_weight`, being far from the
// line makes it lower. `frames` is how long this state took to get here.
static double reward(const player_state_t *s, double line_pos, double line_dist, int frames) {
    int at = (int)line_pos;
    const player_state_t *a = &guide->line[at].state, *b = &guide->line[at + 1].state;
    double dx = b->x - a->x, dy = b->y - a->y, length = hypot(dx, dy), extra_speed = 0;
    // the extra speed in the direction of the line, as a part of the movie's own speed
    if (length > 1)
        extra_speed = ((s->momx - a->momx) * dx + (s->momy - a->momy) * dy) / length / length;
    // Dash mode is worth frames later on, so with `dash_weight` building it up counts now: that
    // many frames for every 100 dash tics (see player_state_t). Not while a spindash is charged:
    // charging builds the counter standing still, which would pay for waiting.
    double dash = s->flags & PF_STARTDASH ? 0 : s->dash_tics;
    return line_pos - frames + line_opt.speed_weight * extra_speed -
           line_opt.dev_weight * line_dist / 100 + line_opt.dash_weight * dash / 100;
}

// A number that says which states count as the same (see dedup.h). It is made from the rounded
// position and momentum, and whatever else decides how Metal moves next: jumping, spinning, the
// charge of a spindash, dash mode and speed shoes.
static uint64_t state_key(const player_state_t *s) {
    const player_t *player = &players[consoleplayer];
    uint64_t key = 0x1234567;
    key = hash_mix(key, quantize(s->x, line_opt.round_position));
    key = hash_mix(key, quantize(s->y, line_opt.round_position));
    key = hash_mix(key, quantize(s->z, line_opt.round_position));
    key = hash_mix(key, quantize(s->momx, line_opt.round_momentum));
    key = hash_mix(key, quantize(s->momy, line_opt.round_momentum));
    key = hash_mix(key, quantize(s->momz, line_opt.round_momentum));
    key = hash_mix(key, s->flags & (PF_JUMPED | PF_SPINNING | PF_STARTDASH | PF_THOKKED |
                                    PF_JUMPDOWN | PF_SPINDOWN | PF_BOUNCING | PF_SHIELDABILITY));
    key = hash_mix(key, s->ground);
    key = hash_mix(key, player->dashmode / 4);
    key = hash_mix(key, player->dashspeed >> 18);
    key = hash_mix(key, player->powers[pw_sneakers] != 0);
    return key;
}

// The input that faces `dir` and pushes forward and sideways from there.
static input_t input_toward(const player_state_t *state, double dir, int forward, int side,
                            int buttons) {
    input_t input = {forward, side, (short)(state->angle - to_game_angle(dir)), 0, buttons};
    return input;
}

// ---- plans -------------------------------------------------------------------------------------
//
// A plan is one random idea for the next `chunk` frames. Most plans play the movie's own inputs
// from the same place with some changes: a little to the left, jump held longer, and so on. The
// others ignore the movie's directions and run straight for a point further along its line.

typedef struct {
    int to_point;                // 0: the movie's inputs, changed. 1: run for a point further on
    int shift;                   // use the movie's inputs from this many frames later (or earlier)
    int look_ahead;              // how many frames further on that point is
    double turn_start, turn_end; // added to the direction, at the plan's first and last frame
    // changes to the buttons, [0] for jump and [1] for spin
    int press[2];           // -1: as in the movie. 0: not pressed. 1: pressed
    int from[2], length[2]; // the frames this is for
    int forward;            // how hard to push, 0 to 50. -1: as in the movie
} plan_t;

// Makes a random plan. The turns go from tiny to large: near a good movie a small change helps most
// often, but only a large one finds something new.
static plan_t new_plan(void) {
    static const double width[] = {.3, 1.5, 6, 25, 90}; // largest turn, in degrees
    plan_t plan = {0};
    double widest = width[random_bits() % 5] * M_PI / 180;
    plan.to_point = chance(line_opt.explore);
    plan.shift = chance(.5) ? 0 : random_int(-4, 4);
    plan.look_ahead = random_int(2, 45);
    plan.turn_start = random_between(-widest, widest);
    plan.turn_end = chance(.5) ? plan.turn_start : random_between(-widest, widest);
    for (int button = 0; button < 2; button++) {
        plan.press[button] = chance(button ? .12 : .4) ? (int)(random_bits() & 1) : -1;
        plan.from[button] = random_int(0, line_opt.chunk - 1);
        plan.length[button] = random_int(1, line_opt.chunk);
    }
    plan.forward = chance(.06) ? (chance(.5) ? 0 : random_int(0, 50)) : -1;
    return plan;
}

// The plan's input for its frame `k`, counted from 0. `state` is the state now, and `line_pos` is
// where along the movie's line the plan started.
static input_t plan_input(const plan_t *plan, const player_state_t *state, double line_pos, int k) {
    int last = guide->length - 2, at = (int)(line_pos + .5) + plan->shift + k;
    at = at < 0 ? 0 : at > last ? last : at;
    const line_frame_t *movie = &guide->line[at];
    double dir = from_game_angle(movie->direction);
    int forward = movie->input.forward, side = movie->input.side,
        buttons = movie->input.buttons & (B_JUMP | B_SPIN);
    // A line from a file has no buttons. There, keep holding what the player holds now, so that a
    // jump held for a float or a spindash being charged can last longer than one step.
    if (guide->from_file)
        buttons =
            (state->flags & PF_JUMPDOWN ? B_JUMP : 0) | (state->flags & PF_SPINDOWN ? B_SPIN : 0);
    if (plan->to_point) {
        int target_frame = at + plan->look_ahead > last ? last : at + plan->look_ahead;
        const player_state_t *target = &guide->line[target_frame].state;
        dir = atan2(target->y - state->y, target->x - state->x);
        forward = 50, side = 0;
    }
    dir += plan->turn_start + (plan->turn_end - plan->turn_start) * k / line_opt.chunk;
    for (int button = 0; button < 2; button++)
        if (plan->press[button] >= 0 && k >= plan->from[button] &&
            k < plan->from[button] + plan->length[button]) {
            int bit = button ? B_SPIN : B_JUMP;
            buttons = plan->press[button] ? buttons | bit : buttons & ~bit;
        }
    if (plan->forward >= 0) {
        side = side * plan->forward / 50;
        forward = forward * plan->forward / 50;
    }
    return input_toward(state, dir, forward, side, buttons);
}

// Compares finishes; lower is better. It is the number of frames, minus up to half a frame for
// being further past the place where the first movie finished (or plus, for being less far). So
// when two results finish on the same frame, the one that is further ahead wins.
static double finish_score(const player_state_t *state, int frames) {
    const player_state_t *first = &guide->exit_state;
    double ahead = 0;
    if (first->speed > 1)
        ahead = ((state->x - first->x) * first->momx + (state->y - first->y) * first->momy) /
                (first->speed * first->speed);
    return frames - (ahead < -.5 ? -.5 : ahead > .5 ? .5 : ahead);
}

// Plays inputs from the start frame, without savestates, and writes down the line they take.
// Returns how many frames it took to finish, or 0 if they do not finish. With a `goal`, the line
// always ends after `n` frames. It runs in a child process (fork), so this one stays on the start
// frame.
static int record_line(const input_t *inputs, int n, line_frame_t *line, volatile int *length,
                       player_state_t *end, UINT64 *digest) {
    int *result = shared_memory(4096);
    if (n > MAX_LINE - 1) n = MAX_LINE - 1;
    pid_t child = fork();
    if (!child) {
        for (int i = 0; i < n; i++) {
            player_state_t state = player_state();
            line[i] =
                (line_frame_t){state, inputs[i], (unsigned short)(state.angle - inputs[i].turn)};
            play_frame(inputs[i]);
            state = player_state();
            if (state.dead) break;
            if (line_opt.goal ? i + 1 < n : !state.exiting) continue;
            line[i + 1] = (line_frame_t){.state = state};
            *length = i + 2;
            *end = state;
            *digest = chimera_state_digest();
            *result = i + 1;
            break;
        }
        _exit(0);
    }
    waitpid(child, NULL, 0);
    int frames = *result;
    munmap(result, 4096);
    return frames;
}
#endif
