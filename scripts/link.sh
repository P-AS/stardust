#!/bin/bash
# usage: link.sh <core file from core.sh> <src.c> <output>
# Compiles a tool as the core compiles itself, and links it to the core's native objects (the core is not changed).
set -e
. "$1"
SRC=$(realpath "$2"); OUT=$(realpath -m "$3"); mkdir -p "$(dirname "$OUT")"; cd "$CORE/waterbox"
gcc $CORE_CFLAGS -march=native "-DCORE_VERSION=\"$CORE_VERSION\"" -c -o "$OUT.o" "$SRC"
g++ -rdynamic -o "$OUT" "$OUT.o" $CORE_OBJS $CORE_WRAP -Wl,--wrap=srb2_world_update \
  -Wl,--wrap=fread -Wl,--wrap=fseek -Wl,--wrap=ftell -Wl,--wrap=fclose -lm
