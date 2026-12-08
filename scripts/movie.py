#!/usr/bin/env python3
"""Converts movies between Chimera projects and the .bin files that Trailblazer uses.

  movie.py from-project run.chimeraProject movie.bin [settings]
      Takes the movie out of a project. With a third name, also writes the core's settings there.

  movie.py to-lines movie.bin lines.txt [first] [count]
      Writes the inputs as text, in the form Chimera uses. From frame `first`, `count` frames.

  movie.py splice movie.bin start old_end new.bin out.bin
      Puts new inputs into a movie: the frames from `start` up to, but not including, `old_end` are
      replaced by those in new.bin. If there are fewer or more of them, what follows moves to fit.

A .bin file has five numbers for every frame: forward, side, turn, aim, and the buttons (one bit
each). Each number is a little-endian 32-bit integer.
"""
import json
import re
import struct
import sys
import zipfile

LETTERS = "^v<>{}UDJSFNGCRT+-123PEe"  # the letter Chimera shows for each button, in the core's order
LINE = re.compile(r"\|\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),(.{24})\|")


def read_bin(path):
    data = open(path, "rb").read()
    if len(data) % 20:
        sys.exit(f"{path}: not a movie")
    return [struct.unpack_from("<5i", data, i) for i in range(0, len(data), 20)]


def write_bin(path, frames):
    with open(path, "wb") as f:
        for fr in frames:
            f.write(struct.pack("<5i", *fr))


def parse_line(line):
    m = LINE.match(line)
    if not m:
        sys.exit(f"cannot read: {line!r}")
    bits = sum(1 << i for i, c in enumerate(m[5]) if c != ".")
    return (*map(int, m.groups()[:4]), bits)


def format_line(fr):
    buttons = "".join(LETTERS[i] if fr[4] >> i & 1 else "." for i in range(24))
    return "|%5d,%5d,%5d,%5d,%s|" % (*fr[:4], buttons)


def splice(movie, start, old_end, new):
    return movie[:start] + new + movie[old_end:]


def main(args):
    if len(args) >= 3 and args[0] == "from-project":
        z = zipfile.ZipFile(args[1])
        project = json.loads(z.read("project.json").decode("utf-8-sig"))
        print("core:", project.get("core", {}).get("version", "unknown"))
        lines = z.read("input.input").decode().splitlines()
        write_bin(args[2], [parse_line(l) for l in lines if l.startswith("|")])
        if len(args) > 3:
            with open(args[3], "w") as f:
                json.dump(project["settings"], f)
    elif len(args) >= 3 and args[0] == "to-lines":
        first = int(args[3]) if len(args) > 3 else 0
        frames = read_bin(args[1])[first:]
        if len(args) > 4:
            frames = frames[: int(args[4])]
        with open(args[2], "w") as f:
            f.writelines(format_line(fr) + "\n" for fr in frames)
    elif len(args) == 6 and args[0] == "splice":
        write_bin(args[5], splice(read_bin(args[1]), int(args[2]), int(args[3]), read_bin(args[4])))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
