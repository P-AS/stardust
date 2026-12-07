# Stardust

Searches for faster inputs for tool-assisted speedruns of Sonic Robo Blast 2 2.2, by playing the real
game many thousands of times a second.

It links to the native objects of the [SRB2 core for Chimera](https://github.com/P-AS/chimera-core-srb2),
so a result plays the same in Chimera. Drawing and sound are off, and a savestate inside the process takes
about 0.1 ms to restore.

| Tool | What it does |
|---|---|
| `route` | The fastest way along a stage, starting from a movie that already finishes it |
| `scatter` | The same job as `route`, searched in another way. `route` has done better so far |
| `boss` | The fastest way to land every hit on the Egg Mobile (Greenflower 3) and press the capsule |
| `play` | Plays a movie from power-on without savestates: when each stage starts and ends, and whether every input is legal |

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
3. Search: `build/route examples/gfz1.conf`. Any setting can be changed on the command line, as in
   `build/route examples/gfz1.conf beam=4000`. The result is `best.bin` in the `out` folder.
4. Put it in the movie. What follows moves to fit:
   `scripts/movie.py splice movie.bin <start> <old finish> best.bin new.bin`
5. Check it from power-on: `build/play work new.bin`
6. `scripts/movie.py to-lines new.bin lines.txt` writes Chimera input lines.

The game prints to stderr, so `2>/dev/null` gives a readable log.

A change in one stage can change the random numbers of the next. Stages without random parts just move;
a boss usually has to be searched again.

## How `route` works

All kept states are on the same frame. Every step plays each of them `chunk` frames further in many ways,
then keeps the best `beam` results.

- **Reward**: how many frames a state is ahead of the movie at the same place on the route, plus something
  for speed (`speed_weight`).
  Places only count as the same when both have speed shoes or neither has, so skipping them is not a lead.
- **Distance**: the beam has a share for each distance from the movie's line (under 20, 60, 150 and 300 units, and
  more). A false lead far from the line, such as a missed spring, cannot push out smaller real ones near it.
- **Duplicates**: states that round to the same position and momentum count as one, and only the best is
  kept (`quantize_position`, `quantize_momentum`). This stops copies of one good line from filling the beam.
- **Attempts**: mostly the movie's own inputs from the same place on the route with changed directions,
  jumps and spins; the rest (`explore`) head for a point further on.
- **Finish**: the first step in which a state finishes holds the fastest finish, so the search stops there.
  The movie's own line is always kept, so a round cannot end slower than the movie it started from.
- **Check**: before a state is used, its inputs are replayed and the game's digest must match.

Limits: it samples, so it cannot prove that a result is the fastest possible. It only looks within `max_dev`
units of the movie's line, so it will not find a different route by itself.

| Setting | Default | |
|---|---|---|
| `work`, `movie`, `out` | `work`, `movie.bin`, `.` | Folders and the movie to start from |
| `start` | 0 | The stage's first input frame |
| `goal` | 0 | 0: finish the stage. N: reach the place the movie reaches N frames after `start` |
| `chunk` | 12 | Frames per step (at most 32) |
| `beam` | 2000 | States kept per step |
| `per_parent` | 20 | Results one state may add to the next beam; more in the first steps, when there are few states |
| `trials` | 400000 | Attempts per step |
| `batch` | 200 | Attempts per loaded state |
| `rounds` | 1 | Each round starts from the best line so far |
| `workers` | all threads | |
| `max_dev` | 500 | Furthest distance from the movie's line |
| `z_weight` | 0.5 | How much height counts in that distance |
| `speed_weight` | 4 | |
| `dev_weight` | 0 | Penalty per 100 units from the line |
| `explore` | 0.3 | Share of attempts that do not follow the movie's inputs |
| `quantize_position`, `quantize_momentum` | 16, 2 | |

## How `scatter` works

It remembers the best way found to reach each kind of state, anywhere in the stage. Over and over it picks one,
plays random bursts of `chunk` frames from there, and remembers every new or better state on the way.

- **States**: two states are the same kind when they round to the same position, momentum and time
  (`quantize_position`, `quantize_momentum`, `quantize_time`). Time counts because being early is not always better:
  enemies and platforms move. Of the same kind, the one with the best reward is kept; the reward is `route`'s.
- **Picking**: every place on the route has the same chance. There, the best of a few random states is taken
  (`tournament`), and those picked often before count less (`visits`). Some picks come from the movie's line (`root`)
  or from the way to the fastest finish so far (`hot`).
- **Bursts**: attempts are made as in `route`. After one that found something, another may follow from its end
  (`chain`).
- **Limits**: a state more than `behind` frames behind the fastest finish so far is dropped.
- **Memory**: a burst is kept as its random seed, in 24 bytes. When memory is full, the worst half of every place's
  states goes.
- **Check**: as in `route`, a state is played again before it is used, and must come out the same. A finish is played
  once more without savestates before it is saved.

It does not end by itself: set `seconds`, or `patience` to stop when nothing faster was found for that long. Every
faster finish is saved at once. It reads the same files as `route` and shares the settings `work`, `movie`, `out`,
`start`, `goal`, `chunk`, `workers`, `max_dev`, `z_weight`, `speed_weight`, `dev_weight`, `explore`,
`quantize_position` and `quantize_momentum`; those that only `route` has are ignored. Its own:

| Setting | Default | |
|---|---|---|
| `seconds` | 3600 | How long to search |
| `patience` | 0 | Stop after this many seconds without a faster finish; 0: never |
| `report` | 60 | Seconds between reports |
| `batch` | 100 | Attempts per picked state |
| `behind` | 8 | |
| `quantize_time` | 4 | Frames |
| `root`, `hot` | 0.05, 0.15 | Shares of the picks |
| `tournament`, `visits` | 3, 0.25 | |
| `chain` | 0.5 | Chance that another burst follows |
| `cells`, `bursts` | 8e6, 6e7 | Room for states (rounded up to a power of two) and bursts |

**Compared with `route`**: use `route` first. Both started from the same Greenflower 2 movie, 480 frames before its
finish, with 82 minutes on 24 threads each. `route` (`beam=1500 trials=300000`) gained 4 frames in 11.7 million
attempts, `scatter` (`quantize_position=64 quantize_momentum=8`) 1 frame in 10.7 million, after about 7 minutes and
then no more. Over the last 166 frames, 10 minutes each, `scatter` gained 1 frame with those settings and none with
16 and 2 or 32 and 4. That is one run of each, so the defaults are not tuned.

## Credits

Breadth-first search with a reward, and dropping duplicates by a hash of rounded state, are ideas from
[JaffarPlus](https://github.com/ToolAssisted-run/jaffarPlus) by Sergio Martin (eien86). No code is taken from it.

`scatter` follows the idea of Scattershot, Krithalith's search for Super Mario 64, as read in Tyler Kehne's
[C++ port](https://github.com/TylerKehne/scattershot): keep the best way to every kind of state, go on from random
ones, and store seeds instead of inputs. No code is taken from it.

## License

0BSD, see [LICENSE](LICENSE). The built programs also contain SRB2 and the core, so sharing those has to follow
SRB2's license, the GPL.
