#!/usr/bin/env python3
"""Movies between Chimera projects and the tools' .bin files (5 little-endian int32 a frame:
forward, side, turn, aim, button bits).

  movie.py from-project run.chimeraProject movie.bin [settings]   also writes the core's settings
  movie.py to-lines movie.bin lines.txt [first] [count]           Chimera input lines
  movie.py splice movie.bin start old_end new.bin out.bin         replaces frames start..old_end-1;
                                                                  what follows moves to fit
"""
import json
import re
import struct
import sys
import zipfile

LETTERS = "^v<>{}UDJSFNGCRT+-123PEe"  # the core's mnemonics, in its button order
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


def main(a):
    if len(a) >= 3 and a[0] == "from-project":
        z = zipfile.ZipFile(a[1])
        project = json.loads(z.read("project.json").decode("utf-8-sig"))
        print("core:", project.get("core", {}).get("version", "unknown"))
        lines = z.read("input.input").decode().splitlines()
        write_bin(a[2], [parse_line(l) for l in lines if l.startswith("|")])
        if len(a) > 3:
            with open(a[3], "w") as f:
                json.dump(project["settings"], f)
    elif len(a) >= 3 and a[0] == "to-lines":
        first = int(a[3]) if len(a) > 3 else 0
        frames = read_bin(a[1])[first:]
        if len(a) > 4:
            frames = frames[: int(a[4])]
        with open(a[2], "w") as f:
            f.writelines(format_line(fr) + "\n" for fr in frames)
    elif len(a) == 6 and a[0] == "splice":
        write_bin(a[5], splice(read_bin(a[1]), int(a[2]), int(a[3]), read_bin(a[4])))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
