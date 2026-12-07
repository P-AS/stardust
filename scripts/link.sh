#!/bin/bash
# usage: link.sh <src.c> <output>
# Compiles a tool and links it to the native objects of the SRB2 core for Chimera (which is not changed).
# CORE: a chimera-core-srb2 checkout whose native build exists. MINIBOX: chimera-common-minibox.
set -e
: "${CORE:?set CORE to the chimera-core-srb2 checkout}" "${MINIBOX:?set MINIBOX to chimera-common-minibox}"
SRC=$(realpath "$1"); OUT=$(realpath -m "$2"); mkdir -p "$(dirname "$OUT")"; cd "$CORE/waterbox"
F="-std=gnu2x -O2 -march=native -fwrapv -fno-strict-aliasing -DNDEBUG -DMAXVIDWIDTH=3840 -DMAXVIDHEIGHT=2160
 -DUNIXCOMMON -DLINUX -DLINUX64 -D_LARGEFILE64_SOURCE -DHAVE_ZLIB -DHAVE_PNG -DHAVE_OPENMPT -DHWRENDER
 -DGL_NO_LOGFILE -DNOMUMBLE -DNOEXECINFO -DNOUPNP"
I="-Iplatform -Icompat -I../extern/openmpt -I../extern/SRB2/src -I../extern/SRB2/src/blua
 -I../extern/SRB2/libs/zlib -I../extern/SRB2/libs/libpng-src -I../build/pngconf -I$MINIBOX/extern/libco
 -Inative-shim -I$MINIBOX/source/guest/include -I$MINIBOX/extern/jsmn -I."
# on aarch64 the core computes as x86-64 does (no fused multiply-add, signed char), and so must the tool
ARITH=$(printf 'include sources.mk\n$(info $(ARITH_FLAGS))\nx:;@:\n' | make -s -f -)
gcc $F $ARITH $I -g -Wall -Wno-unused-function -c -o "$OUT.o" "$SRC"
# the core's own makefiles know which objects and wrapped symbols belong together
WRAP=$(printf 'include sources.mk\n$(info $(WRAP_FLAGS))\nx:;@:\n' | make -s -f -)
OBJS=$(printf 'include native.mk\n$(info $(CORE_OBJS) $(SRB2_OBJS) $(PNG_OBJS) $(XIPH_OBJS) $(GME_OBJS) $(OPENMPT_OBJS) $(MIDIFM_OBJS) $(ZLIB_OBJS))\nnone:;@:\n.DEFAULT_GOAL := none\n' | make -s -f - MINIBOX_DIR="$MINIBOX")
g++ -rdynamic -o "$OUT" "$OUT.o" $OBJS $WRAP -Wl,--wrap=srb2_world_update \
  -Wl,--wrap=fread -Wl,--wrap=fseek -Wl,--wrap=ftell -Wl,--wrap=fclose -lm
