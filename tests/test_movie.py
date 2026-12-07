#!/usr/bin/env python3
"""Tests of scripts/movie.py."""
import os
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import movie

line = "|   50,  -12, -819,    0,....{...JS............E.|"
frame = movie.parse_line(line)
assert frame == (50, -12, -819, 0, 1 << 4 | 1 << 8 | 1 << 9 | 1 << 22)
assert movie.format_line(frame) == line
for bit in range(24):
    f = (0, 0, 0, 0, 1 << bit)
    assert movie.parse_line(movie.format_line(f)) == f

with tempfile.TemporaryDirectory() as d:
    path = os.path.join(d, "m.bin")
    frames = [(i, 0, -i, 0, i) for i in range(10)]
    movie.write_bin(path, frames)
    assert movie.read_bin(path) == frames
    assert movie.splice(frames, 2, 5, [frame]) == frames[:2] + [frame] + frames[5:]
print("movie tests passed")
