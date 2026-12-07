#!/bin/bash
# usage: core.sh <file>
# Writes what the tools need to know about the SRB2 core as shell variables: its commit, and the compile flags,
# objects and wrapped symbols from its own makefiles. The file changes only when one of them does.
# CORE: a chimera-core-srb2 checkout whose native build exists. MINIBOX: chimera-common-minibox.
set -e
: "${CORE:?set CORE to the chimera-core-srb2 checkout}" "${MINIBOX:?set MINIBOX to chimera-common-minibox}"
unset MAKEFLAGS MFLAGS MAKELEVEL # of the make that runs this
OUT=$(realpath -m "$1"); mkdir -p "$(dirname "$OUT")"; cd "$CORE/waterbox"

# flags_stamp would write to the core's build folder
ask() {
  printf 'include native.mk\n$(info %s)\nnone:;@:\n.DEFAULT_GOAL := none\n' "$2" |
    make -s --no-print-directory -f - MINIBOX_DIR="$MINIBOX" "flags_stamp=$1"
}
# without the folders, which differ from one miniBox checkout to another
options() { tr -s ' \n' '\n\n' | sed '/^-I/d; /^$/d'; }

CFLAGS=$(ask '' '$(CORE_CFLAGS)')
OBJS=$(ask '' '$(CORE_OBJS) $(SRB2_OBJS) $(PNG_OBJS) $(XIPH_OBJS) $(GME_OBJS) $(OPENMPT_OBJS) $(MIDIFM_OBJS) $(ZLIB_OBJS)')
WRAP=$(ask '' '$(WRAP_FLAGS)')
for o in $OBJS; do
  [ -f "$o" ] || { echo "the core's native build is missing or not complete: no $o" >&2; exit 1; }
done

# the same form as the core version in a Chimera project
VERSION=$(git rev-parse --short=12 HEAD 2>/dev/null) || VERSION=unknown
[ $VERSION = unknown ] || git diff --quiet --ignore-submodules=dirty HEAD || VERSION=$VERSION-dirty
OLD=
[ "$(ask '$(info $(2))' '' | options)" = "$(options < ../build/native/flags)" ] || OLD=1
make -q -f native.mk MINIBOX_DIR="$MINIBOX" flags_stamp= -o ../build/native/flags $OBJS >/dev/null 2>&1 || OLD=1
[ -z "$OLD" ] || VERSION="$VERSION, native build may be older"

{
  printf '%s=%q\n' CORE_VERSION "$VERSION" CORE_CFLAGS "$CFLAGS" CORE_OBJS "$OBJS" CORE_WRAP "$WRAP"
  stat -c '# %n %Y %s' $OBJS | sha256sum
} | sed 's/^\([0-9a-f]\{64\}\).*/# objects \1/' > "$OUT.new"
if cmp -s "$OUT.new" "$OUT"; then rm "$OUT.new"; else mv "$OUT.new" "$OUT"; fi
[ -z "$OLD" ] || echo "warning: the core's source is newer than its native build; see \"Updating the core\" in README.md" >&2
