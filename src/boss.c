// Boss search: the fastest way to land every hit on the Egg Mobile (Greenflower 3), then press the
// button of the egg capsule.
//
//   boss <config> [key=value ...]
//
// It searches one hit at a time. Level 1 is the first hit, level 2 the second and so on; the last
// level is the capsule. Every level does the same:
//
//   1. Take the states kept after the hit before.
//   2. From each, try many random plans for the next hit, for `seconds` seconds.
//   3. Keep the states right after the fastest hits. They are called the beam, and the next level
//      starts from them.
//
// The fastest hit may leave Metal in a bad place for the next one. So hits that come up to `slack`
// frames later than the fastest are kept too.
//
// With `pin`, the search also tries to get the boss stuck. If a wall or a step in the floor stops
// him when he flies away, he stays there, and the next hit can come sooner. See "getting him stuck"
// below.
//
// With `beat`, the frame of a capsule press you want to beat, states that are already too late for
// that are dropped. After every level the kept states are saved in `out`. `to` stops after a level,
// and a later search can go on from there with `from`.
//
// How the boss behaves: after a hit he cannot be hit again for about 40 frames. He stands still for
// 24 of them, then flies about 300 map units, at 80 degrees to the left or right of Metal. The
// game's random numbers decide which side. What works best is to land, brake, charge a spindash
// until he has picked his side, and jump into him.
#include <stddef.h>
#include <sys/wait.h>
#include "engine.h"
#include "config.h"
#include "dedup.h"
#include "presence.h"

#define MAX_INPUT 700 // longest fight, in frames
#define MAX_BEAM 600  // most states kept per level
#define MAX_LEVEL 16
#define PER_PARENT 20 // room in the pool for the results of one state; the fastest stay
#define POOL (MAX_BEAM * PER_PARENT)
#define PLAN_FRAMES 64     // frames a plan has to land its hit
#define PLAN_NUMBERS 16    // numbers in a spindash plan
#define MAX_PLANS 2000     // good plans remembered per level, for all workers
#define MAX_LOCAL_PLANS 24 // good plans remembered for the state a worker is on

// The state right after a hit, stored as all inputs from the start frame to there.
typedef struct {
    volatile int ok; // 1: in use and completely written
    int frame;       // the frame of the hit
    int count;       // number of inputs
    int parent;      // the state it came from: its number in the beam of the level before
    uint64_t key;    // states with the same key count as the same
    int room;        // how far the boss can fly before he is stopped, see boss_room()
    input_t inputs[MAX_INPUT];
} result_t;

// A spindash plan that landed a hit. See "the spindash plan" below for its numbers.
typedef struct {
    double number[PLAN_NUMBERS];
    int gap; // frames it took; fewer is better
} plan_t;

typedef struct {
    int count;
    plan_t plan[MAX_LOCAL_PLANS];
} local_plans_t;

// What all workers share.
typedef struct {
    volatile int level;
    volatile int stop; // 1: the level's time is up
    volatile int best; // the frame of this level's fastest hit
    volatile int errors;
    volatile long trials, hits; // attempts on this level, and how many landed the hit
    volatile int jump_best;     // the fastest hit without a spindash on this level
    // good plans found, by level; can be more than are remembered
    volatile int plans_found[MAX_LEVEL];
    int kept_states[MAX_LEVEL]; // states kept, by level
    int slack[MAX_LEVEL];
    plan_t plan[MAX_LEVEL][MAX_PLANS];
    result_t beam[MAX_LEVEL][MAX_BEAM]; // the states kept, by level
    result_t pool[POOL];                // this level's results; select_beam() chooses from them
} team_t;

// The settings. README.md explains each of them.
static struct {
    int start, workers, beam, hits, from, to, beat, gap, capsule_wait, pin, ties;
    double seconds[MAX_LEVEL], cap_x, cap_y, round_position, round_momentum, reuse_local,
        reuse_global, jump, jump_speed;
} opt;
static team_t *team;
static local_plans_t *local_plans; // good plans for the state this worker is on
static int CAPSULE;                // the capsule's level

// The Egg Mobile, found in the game's list of objects.
static mobj_t *boss(void) {
    for (thinker_t *th = thlist[THINK_MOBJ].next; th && th != &thlist[THINK_MOBJ]; th = th->next)
        if (!th->removing && ((mobj_t *)th)->type == MT_EGGMOBILE) return (mobj_t *)th;
    return NULL;
}

// Too late to be kept on this level, so the attempt can stop.
static int late(void) {
    return g_frame > team->best + team->slack[team->level];
}

// ---- getting him stuck -------------------------------------------------------------------------
//
// After a hit the boss flies about 300 map units away. When something blocks his way he loses all
// his speed and stays there until the next hit. Against a wall, he can be kept in one spot for the
// rest of the fight. An early hit in the open is often worth less than a later one that leaves him
// at a wall.
//
// So with `pin`, the states are divided into bands by how much room he has left, and every band has
// its own share of the beam. Early hits in the open then cannot push out the states where he is
// stuck.

#define BANDS 5
#define ROOM_LIMIT 500                                         // map units; further than he flies
static const int BAND[BANDS] = {20, 80, 160, 280, ROOM_LIMIT}; // the most room in each band
// About how many frames later than the earliest possible the next hits come, by band. From fights
// that were searched before: 39 frames from hit to hit when he is stuck, 40 after 120 units, 42 or
// more in the open.
static const int BAND_COST[BANDS] = {0, 1, 1, 3, 3};

static int band_of(int room) {
    int band = 0;
    while (opt.pin && band < BANDS - 1 && room > BAND[band])
        band++;
    return band;
}

// How far can he fly before a wall or a step stops him? Tries 24 directions, 10 map units at a
// time, and returns the shortest distance. Metal's position decides which way he really flies, so
// this only says that he can be stopped, not that he will be. It disturbs the game: load the
// savestate afterwards.
static int boss_room(void) {
    mobj_t *egg = boss();
    if (!egg) return ROOM_LIMIT;
    egg->flags |= MF_NOCLIPTHING; // only the level counts, not Metal or other objects
    for (int distance = 10; distance < ROOM_LIMIT; distance += 10)
        for (int i = 0; i < 24; i++) {
            fixed_t x = egg->x + (fixed_t)(distance * cos(i * M_PI / 12) * 65536);
            fixed_t y = egg->y + (fixed_t)(distance * sin(i * M_PI / 12) * 65536);
            if (!P_CheckPosition(egg, x, y) || tmfloorz > egg->z ||
                tmceilingz - tmfloorz < egg->height)
                return distance;
        }
    return ROOM_LIMIT;
}

// ---- steering ----------------------------------------------------------------------------------

// How Metal can move on this frame.
typedef struct {
    player_state_t now;
    double top;    // his normal top speed, units per frame
    double thrust; // the speed that holding the stick all the way adds on this frame
    int speed;     // his speed as the game counts it, in whole units
} move_t;

// The same calculation as in the game's P_3dMovement(): pushing does less while spinning and in the
// air.
static move_t movement(void) {
    move_t m = {.now = player_state()};
    player_t *player = &players[consoleplayer];
    m.speed = player->speed >> 16;
    m.top = UNITS(player->normalspeed);
    m.now.ground = player->mo->z <= player->mo->floorz;
    // Metal's thrustfactor 5, accelstart 96 and acceleration 40, from his S_SKIN
    int thrust = 50 * 5 * (96 + m.speed * 40);
    if (m.now.flags & PF_SPINNING)
        thrust = m.now.ground ? thrust >> 4 : thrust >> 3;
    else if (!m.now.ground)
        thrust >>= 2;
    m.thrust = thrust / 65536.0;
    return m;
}

// Which way to push to get the most speed toward `dir` on the next frame? Tries 72 directions. With
// `keep` above 0, speed in any other direction is worth something too. Angles are in radians.
static double steer(const move_t *metal, double dir, double keep) {
    double best = -1e9, push = dir;
    for (int i = 0; i < 72; i++) {
        double angle = dir + i * M_PI / 36;
        double x = metal->now.momx + metal->thrust * cos(angle),
               y = metal->now.momy + metal->thrust * sin(angle), speed = hypot(x, y);
        double limit = metal->now.speed > metal->top ? metal->now.speed : metal->top;
        if (speed > metal->top && speed > limit) x *= limit / speed, y *= limit / speed;
        double value = x * cos(dir) + y * sin(dir) + keep * hypot(x, y);
        if (value > best) best = value, push = angle;
    }
    return push;
}

// The input that pushes toward `dir`. `forward` is how hard, 0 to 50.
static input_t push(const move_t *metal, double forward, double dir, int jump, int spin) {
    int angle = (int)floor(dir / (2 * M_PI) * 65536 + .5) & 65535;
    input_t input = {forward < 0    ? 0
                     : forward > 50 ? 50
                                    : (int)(forward + .5),
                     0, (short)(metal->now.angle - angle), 0,
                     (jump ? B_JUMP : 0) | (spin ? B_SPIN : 0)};
    return input;
}

// The input that brings the momentum as close as possible to (vx, vy).
static input_t push_to(const move_t *metal, double vx, double vy, int jump) {
    double dx = vx - metal->now.momx, dy = vy - metal->now.momy;
    return push(metal, 50 * hypot(dx, dy) / (metal->thrust + 1e-6), atan2(dy, dx), jump, 0);
}

// Plays one input and adds it to the result. Returns 1 if it landed a hit, 0 to go on, -1 to give
// up.
static int advance(result_t *result, input_t input) {
    int health = boss()->health;
    if (result->count >= MAX_INPUT) return -1;
    play_frame(input);
    result->inputs[result->count++] = input;
    mobj_t *egg = boss();
    if (!egg || !players[consoleplayer].mo) return -1;
    if (egg->health < health) return 1;
    if (late() || (team->level > 1 && players[consoleplayer].powers[pw_flashing])) return -1;
    return 0;
}

// ---- plans -------------------------------------------------------------------------------------
//
// A plan is one random idea for landing the next hit. Each plan_...() function makes one up, plays
// it, and returns 1 if it landed. In them, `t` counts the frames since the plan began.

// When to press Jump: up to four presses, each with its first frame and how long it is held.
typedef struct {
    int count, at[4], hold[4];
} taps_t;
// Adds a press.
static void tap(taps_t *taps, int at, int hold) {
    if (taps->count < 4) taps->at[taps->count] = at, taps->hold[taps->count++] = hold;
}
// Is Jump pressed on frame k?
static int tapped(const taps_t *taps, int k) {
    for (int i = 0; i < taps->count; i++)
        if (k >= taps->at[i] && k < taps->at[i] + taps->hold[i]) return 1;
    return 0;
}

// The first hit: charge a spindash, run at him, jump. He is already moving, so it aims a little
// ahead of him (`lead`).
static int plan_open(result_t *result) {
    int charge = random_int(0, 14), bend = random_int(5, 40);
    taps_t jumps = {0};
    if (random_bits() % 5) {
        tap(&jumps, charge + random_int(0, 6), random_int(1, 12));
        if (random_bits() % 3)
            tap(&jumps, jumps.at[0] + jumps.hold[0] + random_int(1, 6), random_int(1, 40));
    }
    tap(&jumps, random_int(30, 52), random_int(1, 14));
    double bend_angle = random_between(-.15, .15), lead = random_between(0, 14),
           offset_x = random_between(-40, 40), offset_y = random_between(-40, 40);
    for (int t = 0; t < 56; t++) {
        mobj_t *egg = boss();
        if (!egg) return 0;
        move_t metal = movement();
        double dir = atan2(UNITS(egg->y) + offset_y + 2.8 * lead - metal.now.y,
                           UNITS(egg->x) + offset_x - 2.8 * lead - metal.now.x);
        if (t < bend) dir += bend_angle;
        int landed = advance(
            result, t < charge ? push(&metal, 0, dir, tapped(&jumps, t), 1)
                               : push(&metal, 50, steer(&metal, dir, .5), tapped(&jumps, t), 0));
        if (landed) return landed > 0;
    }
    return 0;
}

// Another way to land the later hits, without a spindash: run on for a while (`coast`), then past a
// random point near him, then turn back (on frame `back`) to be where he will be when he can be
// hit.
static int plan_run(result_t *result) {
    mobj_t *egg = boss();
    if (!egg) return 0;
    move_t metal = movement();
    double angle = (random_bits() & 1)
                       ? atan2(metal.now.momy, metal.now.momx) + random_between(-1.2, 1.2)
                       : random_between(0, 2 * M_PI);
    double distance = random_between(0, 700), point_x = UNITS(egg->x) + distance * cos(angle),
           point_y = UNITS(egg->y) + distance * sin(angle);
    int back = random_int(16, 24), coast = random_int(0, 14), hit = random_int(39, 42),
        side = (random_bits() & 1) ? 1 : -1;
    int hold = random_bits() % 4 ? 0 : random_int(1, 12), jump_at = random_int(22, 39);
    double keep = random_between(0, 1), coast_push = random_bits() % 4 ? 50 : random_int(0, 50);
    double offset_x = random_between(-48, 48), offset_y = random_between(-48, 48);
    taps_t jumps = {0};
    if (hold) tap(&jumps, 0, hold);
    if (random_bits() % 4 == 0) tap(&jumps, random_int(hold + 1, 20), random_int(1, 10));
    tap(&jumps, jump_at, random_int(1, 12));
    if (random_bits() % 3 == 0)
        tap(&jumps, jump_at + jumps.hold[jumps.count - 1] + random_int(1, 3), random_int(1, 20));
    for (int t = 0; t < PLAN_FRAMES; t++) {
        if (!(egg = boss())) return 0;
        metal = movement();
        input_t input;
        if (t < coast)
            input =
                push(&metal, coast_push, steer(&metal, atan2(metal.now.momy, metal.now.momx), .5),
                     tapped(&jumps, t), 0);
        else if (t < back)
            input = push(&metal, 50,
                         steer(&metal, atan2(point_y - metal.now.y, point_x - metal.now.x), keep),
                         tapped(&jumps, t), 0);
        else { // be where he will stop, when he can be hit again
            double x = UNITS(egg->x), y = UNITS(egg->y);
            int left = hit - t < 1 ? 1 : hit - t, fly = 40 - t < 0 ? 0 : 40 - t;
            if (egg->momx || egg->momy)
                x += UNITS(egg->momx) * fly, y += UNITS(egg->momy) * fly;
            else if (t < 25) {
                double a = atan2(metal.now.y - y, metal.now.x - x) + side * 80 * M_PI / 180;
                x += 300 * cos(a), y += 300 * sin(a);
            }
            x += offset_x - metal.now.x, y += offset_y - metal.now.y;
            if (hypot(x, y) / left > 30)
                input = push(&metal, 50, steer(&metal, atan2(y, x), keep), tapped(&jumps, t), 0);
            else
                input = push_to(&metal, x / left, y / left, tapped(&jumps, t));
        }
        int landed = advance(result, input);
        if (landed) return landed > 0;
    }
    return 0;
}

// ---- the spindash plan -------------------------------------------------------------------------
//
// Most hits come from this plan: land, brake, charge a spindash until he has picked his side, then
// release it and jump into him. 16 numbers describe one such plan. Frames count from the hit
// before.
enum {
    RELEASE,  // frame to release the spindash
    AIR_TURN, // until AIR_TIME: push this far off straight back, in radians
    OFFSET_X, // aim this far beside his middle, in map units
    OFFSET_Y,
    KEEP,          // how much speed in other directions is worth, see steer()
    AIR_TIME,      // frame to start braking
    HOLD_FIRST,    // keep Jump held this long after the hit before
    JUMP,          // frames from the release to the jump
    HOLD,          // how long that jump is held
    AGAIN,         // frames until Jump is pressed a second time
    TURN_BACK,     // without a spindash: frame to stop braking and head for him
    HIT,           // frame to reach him on
    PUSH_OR_HOLD2, // how hard to push until AIR_TIME, and also how long the second Jump is held
    NO_SPIN,       // above 0.5: only jump, without a spindash, see jump_only()
    BRAKE_TURN,    // brake this far off straight back; 1 is 0.8 radians
    SPARE3         // not used
};
// The lowest and highest value of each number.
static const double LOWEST[PLAN_NUMBERS] = {
    [RELEASE] = 22,      [AIR_TURN] = -3.2, [OFFSET_X] = -50,  [OFFSET_Y] = -50,
    [KEEP] = 0,          [AIR_TIME] = 0,    [HOLD_FIRST] = 0,  [JUMP] = 1,
    [HOLD] = 1,          [AGAIN] = 1,       [TURN_BACK] = 0,   [HIT] = 36,
    [PUSH_OR_HOLD2] = 0, [NO_SPIN] = 0,     [BRAKE_TURN] = -1, [SPARE3] = 0,
};
static const double HIGHEST[PLAN_NUMBERS] = {
    [RELEASE] = 42,       [AIR_TURN] = 3.2, [OFFSET_X] = 50,  [OFFSET_Y] = 50,
    [KEEP] = 1,           [AIR_TIME] = 14,  [HOLD_FIRST] = 9, [JUMP] = 14,
    [HOLD] = 12,          [AGAIN] = 8,      [TURN_BACK] = 24, [HIT] = 46,
    [PUSH_OR_HOLD2] = 50, [NO_SPIN] = 1,    [BRAKE_TURN] = 1, [SPARE3] = 1,
};

// A completely new plan. Some numbers get a simple value more often, because that often works.
static void random_plan(double *plan) {
    for (int i = 0; i < PLAN_NUMBERS; i++)
        plan[i] = random_between(LOWEST[i], HIGHEST[i]);
    if (random_bits() % 3) plan[AIR_TURN] = random_between(-.6, .6);
    if (random_bits() % 3) plan[HOLD_FIRST] = 0;
    if (random_bits() % 2) plan[PUSH_OR_HOLD2] = 0;
    if (random_bits() % 2) plan[PUSH_OR_HOLD2] = 50;
    if (random_bits() % 2) plan[BRAKE_TURN] = 0;
    if (opt.jump > 0) plan[NO_SPIN] = chance(opt.jump);
}

// Changes one to three numbers of a plan, mostly by a little.
static void change_plan(double *plan) {
    double size = random_bits() % 3 == 0 ? .3 : (random_bits() & 1) ? .08 : .02;
    for (int changes = 1 + random_bits() % 3; changes; changes--) {
        int i = random_bits() % PLAN_NUMBERS;
        plan[i] = random_bits() % 8
                      ? plan[i] + random_between(-size, size) * (HIGHEST[i] - LOWEST[i])
                      : random_between(LOWEST[i], HIGHEST[i]);
        plan[i] = plan[i] < LOWEST[i] ? LOWEST[i] : plan[i] > HIGHEST[i] ? HIGHEST[i] : plan[i];
    }
}

// Chooses the plan to try: a changed copy of one that worked from this state (`reuse_local`) or
// from any state on this level (`reuse_global`), otherwise a new one. Most should be new: changing
// good ones too often fills the beam with copies of one fight.
static void pick_plan(double *plan) {
    int known =
        team->plans_found[team->level] < MAX_PLANS ? team->plans_found[team->level] : MAX_PLANS;
    double choice = random_between(0, 1);
    if (local_plans->count && choice < opt.reuse_local)
        memcpy(plan, local_plans->plan[random_bits() % local_plans->count].number, sizeof LOWEST);
    else if (known > 50 && choice < opt.reuse_local + opt.reuse_global)
        memcpy(plan, team->plan[team->level][random_bits() % known].number, sizeof LOWEST);
    else {
        random_plan(plan);
        return;
    }
    change_plan(plan);
}

// Remembers a plan that landed its hit after `gap` frames, for all workers and for this state.
static void remember_plan(const double *plan, int gap) {
    int number = __sync_fetch_and_add(&team->plans_found[team->level], 1), worst = 0;
    plan_t *slot =
        &team->plan[team->level][number < MAX_PLANS ? number : (int)(random_bits() % MAX_PLANS)];
    memcpy(slot->number, plan, sizeof LOWEST);
    slot->gap = gap;
    if (local_plans->count < MAX_LOCAL_PLANS)
        worst = local_plans->count++;
    else {
        for (int k = 1; k < MAX_LOCAL_PLANS; k++)
            if (local_plans->plan[k].gap > local_plans->plan[worst].gap) worst = k;
        if (local_plans->plan[worst].gap < gap) return;
        if (local_plans->plan[worst].gap == gap) worst = random_bits() % MAX_LOCAL_PLANS;
    }
    memcpy(local_plans->plan[worst].number, plan, sizeof LOWEST);
    local_plans->plan[worst].gap = gap;
}

// Should this plan skip the spindash and only jump? A hit throws Metal back. If that was slow
// enough
// (`jump_speed`), he may be able to turn around in time without stopping to charge.
static int jump_only(const double *plan, const move_t *metal) {
    return opt.jump > 0 && plan[NO_SPIN] > .5 && metal->now.speed <= opt.jump_speed;
}

// Makes up a spindash plan, as described above, and plays it. Without the spindash, it brakes until
// TURN_BACK, then heads for the boss, and jumps 18 frames earlier than it otherwise would.
static int plan_spindash(result_t *result) {
    double plan[PLAN_NUMBERS];
    pick_plan(plan);
    int release = plan[RELEASE], air_time = plan[AIR_TIME], hold_first = plan[HOLD_FIRST],
        hit = plan[HIT], began = g_frame;
    int charging = 0;
    taps_t jumps = {0};
    move_t metal = movement();
    int no_spin = jump_only(plan, &metal), jump_at = release + (int)plan[JUMP];
    if (no_spin) jump_at -= 18, release = plan[TURN_BACK];
    tap(&jumps, jump_at, plan[HOLD]);
    tap(&jumps, jumps.at[0] + jumps.hold[0] + (int)plan[AGAIN], plan[PUSH_OR_HOLD2]);
    double back = atan2(-metal.now.momy, -metal.now.momx);
    for (int t = 0; t < PLAN_FRAMES; t++) {
        mobj_t *egg = boss();
        if (!egg) return 0;
        metal = movement();
        int fly = 40 - t < 0 ? 0 : 40 - t, jump = t < hold_first;
        double x = UNITS(egg->x) + UNITS(egg->momx) * fly + plan[OFFSET_X] - metal.now.x;
        double y = UNITS(egg->y) + UNITS(egg->momy) * fly + plan[OFFSET_Y] - metal.now.y,
               toward = atan2(y, x);
        input_t input;
        if (no_spin) jump |= tapped(&jumps, t); // it may jump before it turns back
        if (t < release) {
            if (!no_spin && (charging || (metal.now.ground && metal.speed < 5))) {
                charging = 1;
                input = push(&metal, 0, toward, jump, 1);
            } else if (t < air_time)
                input = push(&metal, plan[PUSH_OR_HOLD2], back + plan[AIR_TURN], jump, 0);
            else
                input = push(
                    &metal, metal.now.ground && metal.now.speed < 6 ? 50 * metal.now.speed / 6 : 50,
                    atan2(-metal.now.momy, -metal.now.momx) + plan[BRAKE_TURN] * .8, jump, 0);
        } else {
            int left = hit - t < 1 ? 1 : hit - t;
            jump |= tapped(&jumps, t);
            if (hypot(x, y) / left > metal.now.speed * .9)
                input = push(&metal, 50, steer(&metal, toward, plan[KEEP]), jump, 0);
            else
                input = push_to(&metal, x / left, y / left, jump);
        }
        int landed = advance(result, input);
        if (landed > 0) remember_plan(plan, g_frame - began);
        if (landed > 0 && no_spin && g_frame < team->jump_best) team->jump_best = g_frame;
        if (landed) return landed > 0;
    }
    return 0;
}

// After the last hit: stand on the capsule's button while the capsule rises. The button works from
// the first frame after it has stopped.
static int plan_capsule(result_t *result) {
    double slow = random_between(4, 20);
    taps_t jumps = {0};
    if (random_bits() & 1) tap(&jumps, random_int(0, 60), random_int(1, 12));
    for (int t = 0; t < 240 && result->count < MAX_INPUT; t++) {
        move_t metal = movement();
        double x = opt.cap_x - metal.now.x, y = opt.cap_y - metal.now.y,
               distance = hypot(x, y) + 1e-9;
        double speed = distance / slow > 30 ? 30 : distance / slow;
        input_t input =
            push_to(&metal, x / distance * speed, y / distance * speed, tapped(&jumps, t));
        if (distance < 3 && metal.now.speed < 1) input.forward = 0;
        play_frame(input);
        result->inputs[result->count++] = input;
        if (players[consoleplayer].exiting) return 1;
        if (late()) return 0;
    }
    return 0;
}

// ---- workers -----------------------------------------------------------------------------------

// Offers a state after a hit for the next level. The pool has MAX_BEAM groups of places. A group
// belongs to one parent, and the parent's fastest results stay there: 10, or with `pin` 4 for each
// band. With fewer parents than groups, each parent gets several, so that the next level still has
// many different states to start from.
static void keep(result_t *result, int parent) {
    player_state_t state = player_state();
    result->frame = g_frame;
    result->parent = parent;
    result->key = hash_mix(hash_mix(hash_mix(7, quantize(state.x, opt.round_position)),
                                    quantize(state.y, opt.round_position)),
                           quantize(state.z, opt.round_position));
    result->key = hash_mix(hash_mix(hash_mix(result->key, quantize(state.momx, opt.round_momentum)),
                                    quantize(state.momy, opt.round_momentum)),
                           quantize(state.momz, opt.round_momentum));
    if (opt.pin) {
        mobj_t *egg = boss();
        if (egg) // the same place for Metal means little if the boss is somewhere else
            result->key = hash_mix(hash_mix(result->key, quantize(UNITS(egg->x), 16)),
                                   quantize(UNITS(egg->y), 16));
        result->room = team->level < opt.hits ? boss_room() : 0; // after the last hit it is no use
    }
    int parents = team->level == 1 ? 1 : team->kept_states[team->level - 1];
    int group = parent + parents * (random_bits() % (MAX_BEAM / parents));
    int size = opt.pin ? PER_PARENT / BANDS : 10;
    result_t *places = &team->pool[group * PER_PARENT + band_of(result->room) * size];
    result_t *worst = NULL;
    // which place to use: that of the same result, else an empty one, else the slowest
    for (int i = 0; i < size; i++) {
        if (places[i].ok && places[i].key == result->key) {
            // the same result again: only a faster one counts
            if (places[i].frame <= result->frame) return;
            worst = &places[i];
            break;
        }
        if (worst && !worst->ok) continue;
        if (!worst || !places[i].ok || places[i].frame > worst->frame ||
            (places[i].frame == worst->frame && (random_bits() & 1)))
            worst = &places[i];
    }
    if (worst->ok && worst->frame < result->frame) return;
    worst->ok = 0;
    __sync_synchronize();
    memcpy(&worst->frame, &result->frame, offsetof(result_t, inputs) - offsetof(result_t, frame));
    memcpy(worst->inputs, result->inputs, result->count * sizeof *result->inputs);
    __sync_synchronize();
    worst->ok = 1;
}

// The frame of the hit, plus what it costs later if the boss is not stuck.
static int expected(const result_t *result) {
    return result->frame + (opt.pin ? BAND_COST[band_of(result->room)] : 0);
}

// Which of the kept states to go on from: any of them, or sometimes one that already led to a fast
// hit. With `pin`, half of the time the band is drawn first, because there are often only a few
// states in which the boss is stuck, and they need enough attempts too.
static int pick_parent(void) {
    if (team->level == 1) return 0;
    if (team->hits && chance(.2)) {
        result_t *fastest = NULL;
        for (int i = 0; i < 4; i++) {
            result_t *drawn = &team->pool[random_bits() % POOL];
            if (drawn->ok && (!fastest || expected(drawn) < expected(fastest))) fastest = drawn;
        }
        if (fastest) return fastest->parent;
    }
    int count = team->kept_states[team->level - 1], parent = random_bits() % count;
    if (opt.pin && chance(.5)) {
        int band = random_bits() % BANDS; // may be empty; then any state will do
        for (int tries = 0; tries < 2000; tries++) {
            int drawn = random_bits() % count;
            if (band_of(team->beam[team->level - 1][drawn].room) == band) return drawn;
        }
    }
    return parent;
}

// Gets to a kept state by playing all its inputs, takes a savestate there, and tries plan after
// plan from it. `from` is NULL on the first level, which starts from the start frame.
static void attempts(const result_t *from, int parent, result_t *result) {
    int level = team->level, inputs_before = from ? from->count : 0;
    for (int i = 0; i < inputs_before; i++)
        play_frame(from->inputs[i]);
    if (from && g_frame != from->frame) _exit(3);
    if (inputs_before) memcpy(result->inputs, from->inputs, inputs_before * sizeof *result->inputs);
    snap_alloc();
    snap_take();
    for (int tries = level == 1 ? 100000 : 3000; tries && !team->stop; tries--) {
        result->count = inputs_before;
        int hit = level == CAPSULE     ? plan_capsule(result)
                  : level == 1         ? plan_open(result)
                  : random_bits() % 12 ? plan_spindash(result)
                                       : plan_run(result);
        if (hit) {
            int frame = g_frame, best = team->best;
            __sync_fetch_and_add(&team->hits, 1);
            while (frame < best && !__sync_bool_compare_and_swap(&team->best, best, frame))
                best = team->best;
            if (!late()) keep(result, parent);
        }
        snap_load();
        __sync_fetch_and_add(&team->trials, 1);
    }
    _exit(0);
}

// Picks states and makes attempts from them until the level's time is up. There is one worker per
// processor thread. The attempts run in a child process, which starts as a copy of the game on the
// start frame.
static void worker(int id) {
    random_seed((unsigned long long)(now() * 1e6) ^ ((unsigned long long)(id + 1) << 40));
    result_t *result = shared_memory(sizeof *result);
    local_plans = shared_memory(sizeof *local_plans);
    while (!team->stop) {
        int parent = pick_parent(), status;
        local_plans->count = 0;
        pid_t child = fork();
        if (!child)
            attempts(team->level > 1 ? &team->beam[team->level - 1][parent] : NULL, parent, result);
        waitpid(child, &status, 0);
        if (status) {
            __sync_fetch_and_add(&team->errors, 1);
            break;
        }
    }
    _exit(0);
}

// ---- levels ------------------------------------------------------------------------------------

// For sorting: the earliest hit first; with `pin`, what it costs later counts too.
static int by_expected(const void *a, const void *b) {
    return expected(*(result_t **)a) - expected(*(result_t **)b);
}

// The latest hit that is kept on a level: `slack` frames after `best`, the fastest of its band.
// With `beat`, it must also leave enough time for what is still to come: at least `gap` frames for
// every other hit, more if the boss is not stuck, and `capsule_wait` from the last hit to the
// capsule. Attempts may run longer than this, because a hit that is a little late still shows which
// plans work.
static int keep_until(int level, int band, int best) {
    int latest = best + team->slack[level];
    int needed =
        opt.beat - 1 - (level < CAPSULE ? opt.capsule_wait + opt.gap * (opt.hits - level) : 0);
    if (opt.pin && level < opt.hits) needed -= BAND_COST[band];
    return opt.beat && needed < latest ? needed : latest;
}

// What select_beam() did, for the log.
typedef struct {
    int at_best; // results on the level's fastest frame
    int best[BANDS], kept[BANDS];
} selection_t;

// Chooses the states the next level starts from, and returns how many. Every band gets the same
// share of the beam (without `pin` there is only one). In a band, every frame from its fastest hit
// to the latest allowed one gets the same number of places. Of states that round to the same, only
// one is kept. With `pin`, places that are left over go to the best of the rest.
static int select_beam(int level, selection_t *selected) {
    static result_t *sorted[POOL];
    static uint64_t seen[MAX_BEAM];
    int count = 0, kept = 0, bands = opt.pin ? BANDS : 1;
    memset(selected, 0, sizeof *selected);
    for (int band = 0; band < bands; band++)
        selected->best[band] = 1 << 29;
    for (int i = 0; i < POOL; i++) {
        if (!team->pool[i].ok) continue;
        int band = band_of(team->pool[i].room);
        if (team->pool[i].frame < selected->best[band]) selected->best[band] = team->pool[i].frame;
        selected->at_best += team->pool[i].frame == team->best;
        sorted[count++] = &team->pool[i];
    }
    // shuffle, so that chance decides between hits on the same frame
    for (int i = count - 1; i > 0; i--) {
        int j = random_bits() % (i + 1);
        result_t *swap = sorted[i];
        sorted[i] = sorted[j], sorted[j] = swap;
    }
    qsort(sorted, count, sizeof *sorted, by_expected);
    int on_frame[BANDS][64] = {0}; // how many are kept, by band and frames after its fastest hit
    for (int pass = 0; pass < (opt.pin ? 2 : 1); pass++)
        for (int i = 0; i < count && kept < opt.beam; i++) {
            if (!sorted[i]) continue;
            int band = band_of(sorted[i]->room), best = selected->best[band];
            int latest = keep_until(level, band, best), after = sorted[i]->frame - best;
            if (sorted[i]->frame > latest || after >= 64) continue;
            int quota = opt.beam / bands / (latest - best + 1);
            if (!pass && on_frame[band][after] >= (quota ? quota : 1)) continue;
            int duplicate = 0;
            for (int other = 0; other < kept && !duplicate; other++)
                duplicate = seen[other] == sorted[i]->key;
            if (!duplicate) {
                on_frame[band][after]++;
                selected->kept[band]++;
                seen[kept] = sorted[i]->key;
                team->beam[level][kept++] = *sorted[i];
            }
            sorted[i] = NULL;
        }
    return kept;
}

// Searches one level for its number of seconds. Returns how many states were kept.
static presence_t presence;    // the status in Discord; only the main process uses it
static const char *stage_name; // what the status calls the stage

// Updates the Discord status with the level being searched and the best frame found for it so far.
static void show_level(int level) {
    char details[160], what[48], state[128];
    snprintf(details, sizeof details, "boss: %s", stage_name);
    if (level == CAPSULE)
        snprintf(what, sizeof what, "capsule");
    else
        snprintf(what, sizeof what, "hit %d of %d", level, opt.hits);
    if (team->best >= 1 << 29)
        snprintf(state, sizeof state, "%s: nothing found yet", what);
    else
        snprintf(state, sizeof state, "%s: best at frame %d", what, team->best);
    presence_update(&presence, details, state);
}

static int run_level(int level) {
    double began = now();
    selection_t selected = {0};
    for (int i = 0; i < POOL; i++)
        team->pool[i].ok = 0;
    team->best = 1 << 29;
    team->trials = team->hits = 0;
    team->jump_best = 1 << 29;
    team->level = level;
    team->stop = 0;
    if (level > 2 && level < CAPSULE) { // start with some plans that worked for the hit before
        int known =
            team->plans_found[level - 1] < MAX_PLANS ? team->plans_found[level - 1] : MAX_PLANS;
        for (int i = 0; i < known / 4; i++)
            team->plan[level][i] = team->plan[level - 1][random_bits() % known];
        team->plans_found[level] = known / 4;
    }
    for (int i = 0; i < opt.workers; i++)
        if (!fork()) worker(i + level * 100);
    while (now() - began < opt.seconds[level] && !team->errors) {
        usleep(50000);
        show_level(level);
    }
    team->stop = 1;
    while (wait(NULL) > 0) {
    }
    if (team->errors) {
        printf("STOPPED: a state did not replay, or a worker crashed\n");
        exit(3);
    }
    team->kept_states[level] = team->hits ? select_beam(level, &selected) : 0;
    printf("level %d: best frame %d (%d there, %d kept), %ld trials, %ld hits, %.0fs", level,
           team->hits ? team->best : -1, selected.at_best, team->kept_states[level], team->trials,
           team->hits, now() - began);
    if (opt.jump > 0 && team->jump_best < 1 << 29)
        printf("; without a spindash: %d", team->jump_best);
    if (opt.pin && level < opt.hits) {
        printf("; by the boss's room");
        for (int band = 0; band < BANDS; band++)
            if (selected.best[band] && selected.best[band] < 1 << 29)
                printf(" <=%d: %d (%d kept)", BAND[band], selected.best[band], selected.kept[band]);
    }
    printf("\n");
    return team->kept_states[level];
}

// ---- saved levels ------------------------------------------------------------------------------

// Writes (`out`) or reads this many bytes. Returns 0 if that fails.
static int whole(int file, void *data, size_t bytes, int out) {
    for (size_t done = 0; done < bytes;) {
        ssize_t got = out ? write(file, (char *)data + done, bytes - done)
                          : read(file, (char *)data + done, bytes - done);
        if (got <= 0) return 0;
        done += got;
    }
    return 1;
}

// Writes a level's kept states and good plans to a file in the folder `out`, or reads them back.
// Only use such a file with the same build and the same movie: it checks the start frame and the
// sizes, but cannot notice a changed movie.
static int level_file(const char *out, int level, int save) {
    char path[4200];
    int expected[4] = {sizeof(result_t), opt.start, level, MAX_PLANS}, header[4];
    memcpy(header, expected, sizeof header);
    snprintf(path, sizeof path, "%s/level%d.bin", out, level);
    int file = open(path, save ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0644);
    int ok = file >= 0 && whole(file, header, sizeof header, save) &&
             !memcmp(header, expected, sizeof header) &&
             whole(file, &team->kept_states[level], sizeof(int), save) &&
             team->kept_states[level] > 0 && team->kept_states[level] <= MAX_BEAM &&
             whole(file, (void *)&team->plans_found[level], sizeof(int), save) &&
             whole(file, team->plan[level], sizeof team->plan[level], save) &&
             whole(file, team->beam[level], team->kept_states[level] * sizeof(result_t), save);
    if (file >= 0) ok &= !close(file);
    if (!ok) printf("STOPPED: cannot %s %s\n", save ? "write" : "use", path);
    return ok;
}

int main(int argc, char **argv) {
    snap_reexec(argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    config_t config = {0};
    int ok = argc > 1 && cfg_file(&config, argv[1]), nmovie;
    for (int i = 2; i < argc; i++)
        ok &= cfg_line(&config, argv[i]);
    if (!ok) {
        fprintf(stderr, "usage: boss <config> [key=value ...]\n");
        return 1;
    }
    char *work = strdup(cfg_str(&config, "work", "work")), *out;
    input_t *movie = load_movie(cfg_str(&config, "movie", "movie.bin"), &nmovie);
    if (!(out = realpath(cfg_str(&config, "out", "."), NULL))) {
        perror("out");
        return 1;
    }
    team = shared_memory(sizeof *team);
    opt.start = cfg_num(&config, "start", 0);
    opt.hits = cfg_num(&config, "hits", 8);
    opt.workers = cfg_num(&config, "workers", sysconf(_SC_NPROCESSORS_ONLN));
    opt.from = cfg_num(&config, "from", 1);
    opt.to = cfg_num(&config, "to", opt.hits + 1);
    opt.beat = cfg_num(&config, "beat", 0);
    opt.gap = cfg_num(&config, "gap", 39);
    opt.pin = cfg_num(&config, "pin", 0);
    opt.ties = cfg_num(&config, "ties", 0);
    opt.jump = cfg_num(&config, "jump", 0);
    opt.jump_speed = cfg_num(&config, "jump_speed", 25);
    opt.capsule_wait = cfg_num(&config, "capsule_wait", 172);
    opt.beam = cfg_num(&config, "beam", MAX_BEAM);
    opt.cap_x = cfg_num(&config, "capsule_x", 4480);
    opt.cap_y = cfg_num(&config, "capsule_y", 3712);
    opt.round_position = cfg_num(&config, "quantize_position", 8);
    opt.round_momentum = cfg_num(&config, "quantize_momentum", 1);
    opt.reuse_local = cfg_num(&config, "reuse_local", .2);
    opt.reuse_global = cfg_num(&config, "reuse_global", .2);
    const char *list = cfg_str(&config, "seconds", "150");
    for (int i = 1; i < MAX_LEVEL; i++) { // the last number counts for the levels after it too
        opt.seconds[i] = atof(list);
        if (strchr(list, ',')) list = strchr(list, ',') + 1;
    }
    list = cfg_str(&config, "slack", "10,8,7,6,5,4,4,3");
    for (int i = 1; i < MAX_LEVEL; i++) {
        team->slack[i] = list ? atoi(list) : 2;
        if (list && (list = strchr(list, ','))) list++;
    }
    presence_start(&presence, cfg_str(&config, "discord", NULL));
    stage_name = cfg_str(&config, "discord_stage", presence_default_name(argv[1]));
    if (cfg_unknown(&config)) return 1;
    CAPSULE = opt.hits + 1;
    if (CAPSULE >= MAX_LEVEL || opt.beam < 1 || opt.beam > MAX_BEAM || opt.start >= nmovie ||
        opt.from < 1 || opt.to < opt.from || opt.to > CAPSULE) {
        fprintf(stderr, "a setting is out of range\n");
        return 1;
    }
    team->slack[CAPSULE] = 0;
    random_seed((unsigned long long)(now() * 1e6));
    if (opt.from > 1 && !level_file(out, opt.from - 1, 0)) return 1;
    // play the movie up to the start frame; all workers begin there
    start_game(work);
    while (g_frame < opt.start)
        play_frame(movie[g_frame]);
    go_headless();
    long trials = 0;
    for (int level = opt.from; level <= opt.to; level++) {
        if (!run_level(level)) {
            printf(team->hits ? "nothing fast enough\n" : "nothing landed\n");
            return 2;
        }
        trials += team->trials;
        if (level < CAPSULE && !level_file(out, level, 1)) return 1;
    }
    if (opt.to < CAPSULE) {
        printf("result: stopped after level %d, %ld trials\n", opt.to, trials);
        fflush(stdout);
        _exit(0);
    }
    const result_t *best = &team->beam[CAPSULE][0];
    printf("result: frame %d (%d frames), %ld trials\n", best->frame, best->count, trials);
    if (!save_inputs(out, best->inputs, best->count)) return 1;
    // with `ties`: every other kept press on the same frame too, as tie2.bin, tie3.bin and so on
    for (int i = 1, n = 1; opt.ties && i < team->kept_states[CAPSULE]; i++) {
        const result_t *tie = &team->beam[CAPSULE][i];
        if (tie->frame != best->frame) continue;
        char name[32];
        snprintf(name, sizeof name, "tie%d.bin", ++n);
        if (!save_inputs_as(out, name, tie->inputs, tie->count)) return 1;
    }
    fflush(stdout);
    _exit(0);
}
