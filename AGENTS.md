# AGENTS.md - Trailblazer

Trailblazer searches for faster inputs for tool-assisted speedruns of Sonic Robo Blast 2. README.md says how to
build and use it, and how the searches work.

## Commits

- Never credit an AI model or tool in a commit or pull request: no
  `Co-Authored-By:` (or similar) trailer for it, and no "Generated with"
  line.
- Title: brief, `topic: what changed`, for example `route: keep the movie's own line in every step`.
- Description: only when the title does not say enough. Bullet points with `-`, and sub bullet points where
  they help:

  ```
  boss: merge results that round to the same state

  - Copies of one fight no longer fill the beam
    - quantize_position and quantize_momentum set the rounding
  - Tested: make test, and a GFZ3 search from start to capsule
  ```

## Write for people

The readers are people who make TASes. They know frames, savestates, movies and RNG. They may not know search
algorithms, the insides of an operating system, or this project. Code, comments, settings files, logs and documentation
must make sense to them, not only to an AI model or to whoever wrote them.

- Explain a term where it is first used, or add it to "Words used here" in README.md. This goes for every word with a
  special meaning here, such as chunk, beam, reward, burst or slack. Use one word for one thing everywhere.
- Every setting is in a README.md table that says what it does, in what unit, and what a higher or lower number changes
  if that is not obvious.
- Start every source file with what it does and how, in plain words. Number the steps if it has steps.
- Put a comment above a function that says what it does and returns, unless its name already says it all. Inside, explain
  why, not what the next line plainly says.
- Use names that say what something is: `line_dist`, not `dev`; `team`, not `G`. Short names such as `i`, `x` or `dx` are
  fine inside a few lines.
- Give numbers a unit: frames, map units, degrees, seconds.
- Use short, complete sentences, and an example with real numbers where that helps. Don't squeeze comments into notes
  that only make sense if you already know the answer.
- When a name changes, change the comments that mention it too.

## Layout

- `src/route.c`, `src/scatter.c`, `src/boss.c`, `src/play.c`: the tools.
- `src/line.h`: the movie's line, how far along it a state is, and what to try next, for `route` and `scatter`.
  `src/archive.h`: `scatter`'s memory of states.
- `src/engine.h`: starts the game, plays a frame, reads the player. `src/snap.h`: the savestate.
  `src/files.h`: the game's file reads during a search. `src/dedup.h`: finds duplicates and keeps the best.
  `src/config.h`: settings files. `src/presence.h`: the Discord status; only a tool's main process may call it.
- `scripts/core.sh`: asks the SRB2 core's makefiles for flags and objects, and git for its commit.
  `scripts/link.sh`: compiles a tool and links it to the core. `scripts/movie.py`: converts movies.
- `tests/`: `unit.c` and `test_movie.py` need no game; `snapshot.c` does.

## Rules

- Run `make test` before a commit. After a change to `engine.h`, `snap.h` or `files.h`, also run
  `make test-game` with frames from several stages.
- A result counts only when `play` reproduces it from power-on.
- Never change the core's checkout from here, and never commit game data or movies.
- Write files with `open()`, as `save_inputs()` does: the core redirects `fopen()` writes to memory.
- Keep x86-64 and aarch64 working. Never assume 4 KB pages: `snap.h` asks the system for the page size.
- Take compile flags from the core through `core.sh`; never copy them here.
- Format C with `clang-format`.
