# Trailblazer

Trailblazer is a bruteforcer for tool-assisted speedruns of Sonic Robo Blast 2 2.2. You give it a movie that already
works. It loads a savestate, tries changed inputs, looks at what happened, and does that again thousands of times a
second, until it has found a faster way.

It runs the real game: the same code as the [SRB2 core for Chimera](https://github.com/P-AS/chimera-core-srb2), so a
result plays the same in Chimera. It is fast because it draws nothing, plays no sound, uses every processor thread,
and loads a savestate in about 0.1 ms.

| Tool | What it does |
|---|---|
| `route` | The fastest way along a stage, starting from a movie that already finishes it |
| `scatter` | The same job as `route`, searched in another way. `route` has done better so far |
| `boss` | The fastest way to land every hit on the Egg Mobile (Greenflower 3) and press the capsule |
| `play` | Plays a movie from power-on without savestates: when each stage starts and ends, and whether every input is legal |
| `shot` | A screenshot of a movie on one frame, as a PNG, without opening Chimera |

New here? Read [Words used here](#words-used-here) first, then [Use](#use).

## Words used here

| Word | Meaning |
|---|---|
| **Frame** | One frame of input in the movie. The game runs 35 a second |
| **State** | Everything about the game at one moment: what a savestate holds |
| **The movie's line** | The path your movie takes through the stage: where the player is on every frame |
| **Attempt**, or trial | One try: load a savestate, play some changed inputs, see where that leads |
| **Step**, `chunk` | `route` does not try whole stages at once. It goes through the stage in steps of a few frames. `chunk` is how many |
| **Beam**, `beam` | The states that are kept after a step, because they look best. The next step starts from them, and everything else is forgotten. `beam` is how many are kept |
| **Parent** | The state an attempt started from |
| **Ahead** | How many frames earlier than the movie a state gets to the same place |
| **Reward** | The score that decides which states are kept: how far ahead, plus something for speed |
| **Round** | One search through the whole stage. The next round starts from the best result so far |
| **Map unit** | The game's unit of distance |
| **Momentum** | Speed with a direction, in map units per frame |
| **Duplicates** | States that are almost the same. Position and momentum are rounded ("quantized") to compare them |
| **Seed** | The number that random numbers are made from. The same seed gives the same numbers again |
| **Worker** | One copy of the search. They all run at the same time, one for every processor thread |
| **Digest** | A number made from the whole state of the game. If two digests match, the game is in the same state |

`scatter` and `boss` have a few words of their own, explained in their sections.

## Build

Linux, on x86-64 or aarch64. Needs gcc, make, python3, and a `chimera-core-srb2` checkout whose native build is done.

aarch64 is new and has only run in emulators so far, with 4 KB and 16 KB pages. macOS is not supported.

```
cat > config.mk <<END
CORE = /path/to/chimera-core-srb2
MINIBOX = /path/to/chimera-common-minibox
END
make
make test        # needs no game data
```

### Updating the core

The core is built into the tools, so they keep the version they were built with.

1. Update the checkout, then do its native build again. Run `make -f native.mk clean` in its `waterbox` folder
   first: its makefile does not notice every changed SRB2 header.
2. `make` here. It notices the new build and builds every tool again, with the core's own compile flags.
3. `make test-game WORK=work MOVIE=movie.bin FRAMES="200 1960"`. If stages finish on other frames than before, the
   update changed the game and the movie no longer fits.

Every tool starts by printing the core's commit, and `movie.py from-project` prints the one the project was made
with. Use the same one in both. `-dirty` means uncommitted changes. "native build may be older" means that the
core's source files or flags are newer than its native build; switching branches can cause that too, and a new
native build clears it.

## Use

1. Make a work folder with the game's `srb2.pk3`, `zones.pk3` and `characters.pk3` (links will do). `music.pk3` is
   optional.
2. Take the movie and the core's settings out of a project:
   `scripts/movie.py from-project run.chimeraProject movie.bin work/settings`
3. Copy an example from `examples/`, set `start` to your movie's frame, and make its `out` folder.
   Then search: `build/route my-gfz1.conf`. Any setting can be changed on the command line, as in
   `build/route my-gfz1.conf beam=4000`. The result is `best.bin` in the `out` folder.
4. Put it in the movie. The stages after it move to fit:
   `scripts/movie.py splice movie.bin <start> <old finish> best.bin new.bin`. Both are frame numbers: the `start`
   setting, and the frame on which the old movie finishes (the search prints it).
5. Check it from power-on: `build/play work new.bin`
6. `scripts/movie.py to-lines new.bin lines.txt` writes Chimera input lines.

To see where a movie is on some frame, take a screenshot: `build/shot work new.bin 3162 shot.png 2`. It plays the movie
from power-on up to that frame (3162 frames) and saves the picture as Chimera would show it on that frame, in the
resolution of the project's settings, here made twice as big. A search's partial.bin starts at its `start` frame, so
splice it into the movie first. It takes about as long as playing the movie with pictures, some 15 seconds for 3,000
frames.

The game prints a lot of messages of its own. Put `2>/dev/null` after the command to see only the search's log.

A change in one stage can change the random numbers of the next. Stages without random parts just move;
a boss usually has to be searched again.

## How `route` works

The stage is searched in steps. With `chunk=12 beam=2000 trials=400000`, every step goes like this:

1. Start from the 2000 states kept by the step before, which are all on the same frame.
2. Play each of them 12 frames further, in about 200 random ways. That gives up to 400,000 results.
3. Of results that are almost the same, keep only the best.
4. Keep the best 2000 of the rest. They are the beam for the next step.

The first step has only one state to start from: the start of the stage. The search ends at the first step in which an
attempt finishes the stage.

Why keep 2000 states, and not just the best one? The fastest start is often not part of the fastest run. A state that
is a little behind now may be the one that takes the next spring better. A larger beam gives such states more of a
chance, but the attempts are then spread over more states, so raise `trials` with it.

- **What counts as good** (the reward): how many frames a state is ahead of the movie at the same place, plus something
  for speed (`speed_weight`). Places only count as the same when both have speed shoes or neither has, so skipping them
  is not a lead.
- **Distance from the movie's line**: the beam is divided into five shares: up to 20, 60, 150 and 300 map units from the
  line, and further. Some attempts look far ahead but lead nowhere, such as a missed spring. They are usually far from
  the line, so this keeps them from pushing out the smaller but real gains near it.
- **Duplicates**: states with the same rounded position and momentum count as one, and only the best is kept. Otherwise
  copies of one good idea would fill the beam.
- **What is tried**: mostly the movie's own inputs from the same place, with changed directions, jumps and spins. The
  rest (`explore`) run straight for a point further along the line.
- **Never slower**: the movie's own line always stays in the beam, so the result cannot be slower than the movie.
- **Check**: before a state is used, its inputs are played again, and the digest must be the same.

What it cannot do: it tries random inputs, so it never proves that a result is the fastest possible, and another run may
find more. It stays within `max_dev` map units of the movie's line, so it will not find a completely different route by
itself. For that, give it a movie that takes the other route.

**The log** has one line per step. "ahead (by distance from the line) <20: 1.30 <60: 2.10" means that the best state up
to 20 units from the line has a reward of 1.30, and the best one from 20 to 60 units has 2.10. These are not saved frames
yet: a lead can disappear at the next jump. Only the finish counts.

### Settings

| Setting | Default | What it does |
|---|---|---|
| `work`, `movie`, `out` | `work`, `movie.bin`, `.` | The folder with the game files, the movie to start from, and the folder for the result |
| `start` | 0 | The stage's first input frame |
| `goal` | 0 | 0: search to the finish. N: only to the place the movie reaches N frames after `start` |
| `chunk` | 12 | Frames per step, at most 32. With short steps, weak ideas are dropped sooner; long ones give an idea time to pay off |
| `beam` | 2000 | States kept after every step |
| `trials` | 400000 | Attempts per step. Twice as many take twice as long |
| `rounds` | 1 | How often to go through the stage. Each round starts from the best result so far |
| `per_parent` | 20 | The most results one state may add to the next beam. Higher in the first steps, when there are few states |
| `batch` | 200 | Attempts made each time a state is loaded |
| `workers` | all threads | How many searches run at the same time |
| `max_dev` | 500 | Attempts further than this from the movie's line are given up, in map units |
| `z_weight` | 0.5 | How much height counts in that distance: 0 not at all, 1 as much as the other directions |
| `speed_weight` | 4 | How much speed counts in the reward. With 4, being 10% faster than the movie counts like being 0.4 frames ahead |
| `dev_weight` | 0 | How many frames the reward drops for every 100 map units from the line |
| `explore` | 0.3 | The share of attempts that run for a point further on, from 0 to 1 |
| `quantize_position`, `quantize_momentum` | 16, 2 | What position (map units) and momentum (map units per frame) are rounded to when looking for duplicates. Larger numbers make more states count as the same |
| `dash_weight` | 0 | How much Metal Sonic's dash mode counts in the reward: this many frames for every 100 **dash tics**. Dash tics are the game's dash counter (up to 108; dash mode starts at 105) plus the ground tics in dash mode that raised his top speed (0.2 a tic, from 36 to 72, so up to 180). With 6, reaching dash mode counts like being about 6 frames ahead. Use it where the route needs dash mode later, so that states which lose it are not kept |
| `line` | none | A text file with a line to follow, for a stage that has no movie yet. See below |

### A stage without a movie: `line`

`route` normally needs a movie that already finishes the stage. For a new stage, give it a line to follow instead:
`line = path.txt`, a text file with one point for every frame, `x y z` in map units, such as the positions of a ghost
(someone else's replay) or points you wrote yourself. Lines starting with `#` are skipped. The first point is where the
player is on the `start` frame.

- Only the points are used. The line's own inputs are made up: forward 50 toward the next point, no buttons. Attempts
  change them as usual, and they keep holding the buttons the player already holds, so a jump held for a float or a
  spindash being charged can last longer than one step.
- The movie only has to reach `start`. The first finish is kept whatever its time, and later rounds follow its line.
- Speed shoes are not known on such a line, so states with and without them are compared as if they were the same.
- Set `goal` to search only part of the stage, up to that many points along the line. The result is saved as `best.bin`.

### `partial.bin`

After every step `route` saves the inputs of the best kept state, from `start`, as `partial.bin` in the `out` folder, and
also as `partial-<frame>.bin`, named after the frame the step ended on, so earlier steps are kept too. If
a search goes wrong part of the way, for example when every kept state is stuck behind a wall, a new search can start
from that file (splice it into the movie) instead of from the beginning.

## How `scatter` works

`route` goes through the stage in order. `scatter` jumps around in it. It remembers the best way it has found to get to
each kind of state, anywhere in the stage. Over and over, it picks one of those states, plays random inputs from there,
and remembers every state on the way that is new or better.

It has three more words:

- **Cell**: one kind of state. States with the same rounded position, momentum and time share a cell, and only the one
  with the best reward is remembered. Time counts because being early is not always better: enemies and platforms move.
- **Burst**: `chunk` frames of random inputs, made the same way as an attempt in `route`. If a burst found something new,
  another may follow from where it ended.
- **Place**: one frame of the movie's line. Every place has the same chance of being picked, so the whole stage gets
  searched.

More about it:

- **Picking**: at the chosen place, a few states are drawn at random and the best of them is taken. States that were
  picked often before count as worse. Some picks come from the movie's line, or from the way to the fastest finish so far.
- **Giving up**: an attempt that falls too far behind the fastest finish so far ends there (`behind`).
- **Memory**: a burst is stored as its seed, not its inputs, which takes only 24 bytes. When memory is nearly full, the
  worst half of every place's states is removed.
- **Check**: as in `route`, the way to a state is played again before it is used, and must come out the same. A finish is
  played once more without savestates before it is saved.

It does not end by itself. Set `seconds`, or `patience` to stop when nothing faster was found for a while. Every faster
finish is saved at once.

It can use the same settings file as `route`. These settings mean the same: `work`, `movie`, `out`, `start`, `goal`,
`chunk`, `workers`, `max_dev`, `z_weight`, `speed_weight`, `dev_weight`, `dash_weight`, `explore`, `quantize_position` and
`quantize_momentum`. It ignores `beam`, `trials`, `rounds` and `per_parent`. Its own:

| Setting | Default | What it does |
|---|---|---|
| `seconds` | 3600 | How long to search |
| `patience` | 0 | Stop after this many seconds without a faster finish. 0: never |
| `report` | 60 | Seconds between lines in the log |
| `batch` | 100 | Attempts made each time a state is picked |
| `behind` | 8 | Give up an attempt that is this many frames behind the fastest finish so far |
| `quantize_time` | 4 | What time is rounded to for the cells, in frames |
| `root` | 0.05 | The share of picks from the movie's line, from 0 to 1 |
| `hot` | 0.15 | The share of picks from the way to the fastest finish so far |
| `tournament` | 3 | How many states are drawn at a place; the best of them is taken |
| `visits` | 0.25 | How much worse a state counts for having been picked before: about this many frames each time its number of picks doubles |
| `chain` | 0.5 | The chance that another burst follows one that found something |
| `cells`, `bursts` | 8e6, 6e7 | How many of each fit in memory (8e6 is 8 million). `cells` is rounded up to a power of two |

**Compared with `route`**: use `route` first. Both started from the same Greenflower 2 movie, 480 frames before its
finish, with 82 minutes on 24 threads each. `route` (`beam=1500 trials=300000`) gained 4 frames in 11.7 million
attempts, `scatter` (`quantize_position=64 quantize_momentum=8`) 1 frame in 10.7 million, after about 7 minutes and
then no more. Over the last 166 frames, 10 minutes each, `scatter` gained 1 frame with those settings. It gained none
when position and momentum were rounded to 16 and 2 (the defaults), or to 32 and 4. That is only one run of each, so the
defaults may not be the best.

## How `boss` works

It is made for one fight: Metal Sonic against the Egg Mobile in Greenflower 3. It searches one hit at a time:

1. Start from the states kept after the hit before.
2. For `seconds` seconds, try random plans for the next hit. Most are the same idea with other numbers: land, brake,
   charge a spindash until the boss has picked a side, then jump into him.
3. Keep the states right after the fastest hits, at most 600 (`beam`).

The search for one hit is called a **level**: level 1 is the first hit, and with 8 hits, level 9 is the press of the
capsule's button.

**Slack**: the fastest hit can leave Metal in a bad place for the next one. So hits that come a few frames later than the
fastest are kept too. `slack` says how many frames later, for every hit.

**Getting the boss stuck** (`pin=1`): after a hit he flies about 300 map units away. If a wall or a step in the floor
stops him, he stays there, and the next hit can come after 39 frames instead of 42 or more. So after every hit, the search
measures his **room**: how far he can fly before something stops him, in the direction where that is shortest. The beam is
divided into five shares by that distance: up to 20, 80, 160 and 280 map units, and more. Without this, early hits out in
the open push out later ones that leave him at a wall.

The log has one line per level. "level 3: best frame 2062 (30 there, 65 kept)" means that the fastest third hit landed on
frame 2062, that 30 results did so, and that the next level starts from 65 states.

**Going on from a hit**: after every level, the kept states are saved in `out` as `level1.bin`, `level2.bin` and so on.
With `to=3` the search stops after the third hit. With `from=4` it goes on from `level3.bin`, for example to give the
fourth hit more time. Use the same build, movie and `start` for both.

| Setting | Default | What it does |
|---|---|---|
| `work`, `movie`, `out`, `start`, `workers` | | As in `route`. The movie only has to reach the stage, but must have at least one frame after `start` |
| `seconds` | 150 | How long to search for each hit. A list such as `900,900,1200` gives every level its own time; the last number also counts for the levels after it |
| `slack` | 10,8,7,6,5,4,4,3 | See above, one number per hit |
| `beat` | 0 | The frame of a capsule press you want to beat. States that are already too late for that are dropped. 0: off |
| `gap`, `capsule_wait` | 39, 172 | What `beat` counts with: the fewest frames from one hit to the next, and from the last hit to the capsule |
| `pin` | 0 | 1: also try to get the boss stuck, see above. 0: only look for early hits |
| `jump`, `jump_speed` | 0, 25 | The share of new plans that only jump, without stopping to charge a spindash, from 0 to 1. They are used when Metal moves at no more than `jump_speed` map units per frame after the hit |
| `from`, `to` | 1, the capsule | The first and last level to search |
| `ties` | 0 | 1: also save the other capsule presses on the best frame, as `tie2.bin`, `tie3.bin` and so on, to pick from. They are the kept states, so no two are the same |
| `hits` | 8 | Hits the boss takes |
| `beam` | 600 | States kept per level, at most 600 |
| `capsule_x`, `capsule_y` | 4480, 3712 | Where the capsule's button is, in map units |
| `reuse_local`, `reuse_global` | 0.2, 0.2 | The share of plans that are changed copies of one that worked from the same state, or from any state on this level. The rest are new |
| `quantize_position`, `quantize_momentum` | 8, 1 | As in `route` |

## Discord status

The three searches can show what they are doing in your Discord profile ("Playing ..."), for example:

```
route: Greenflower 1
best: finish on frame 598, step 12 at frame 450
```

Discord shows the time since the search began, too. It is off unless you set `discord`. You need an application ID once:

1. Go to https://discord.com/developers/applications and create a new application. Its name is what Discord shows
   after "Playing", so call it for example "Trailblazer".
2. Copy its **Application ID** (a long number, also called client ID) from the General Information page.
3. Put it in the settings file or on the command line: `discord = 123456789012345678`.

The Discord app must be running on the same computer as the search. It talks to the app through a local socket, with
no library and no internet connection of its own. If Discord is not running, the search goes on as before and tries
again once a minute. The status changes at most every 15 seconds, and only the main process of a search sends it,
never a worker.

| Setting | Default | What it does |
|---|---|---|
| `discord` | off | The application ID, as above. Without it nothing is sent |
| `discord_stage` | the settings file's name | The stage's name in the status. `gfz1.conf` shows "gfz1"; set `Greenflower 1` to show that instead |

What each tool shows: `route` the best finish so far and the step it is at; `scatter` the best finish so far and the
seconds it has run; `boss` the hit (or the capsule) being searched and the best frame found for it.

## Credits

Searching step by step with a reward ("breadth-first search"), and finding duplicates by rounding, are ideas from
[JaffarPlus](https://github.com/ToolAssisted-run/jaffarPlus) by Sergio Martin (eien86). No code is taken from it.

`scatter` follows the idea of Scattershot, Krithalith's search for Super Mario 64, as read in Tyler Kehne's
[C++ port](https://github.com/TylerKehne/scattershot): remember the best way to every kind of state, go on from
random ones, and store seeds instead of inputs. No code is taken from it.

## License

0BSD, see [LICENSE](LICENSE). The built programs also contain SRB2 and the core, so sharing those has to follow
SRB2's license, the GPL.
