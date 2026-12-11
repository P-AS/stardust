# CORE: chimera-core-srb2, with its native build done. MINIBOX: chimera-common-minibox.
# Set both here, in the environment, or in config.mk (not in git).
-include config.mk
export CORE MINIBOX

TOOLS = build/route build/scatter build/boss build/play build/shot
HEADERS = $(wildcard src/*.h)
LINK = $(HEADERS) scripts/link.sh build/core.sh

all: $(TOOLS)

# looked at every time, but it only changes when the core does, and then every tool is built again
build/core.sh: FORCE
	@scripts/core.sh $@

build/%: src/%.c $(LINK)
	scripts/link.sh build/core.sh $< $@

build/snapshot: tests/snapshot.c $(LINK)
	scripts/link.sh build/core.sh $< $@

build/unit: tests/unit.c src/config.h src/dedup.h src/archive.h
	@mkdir -p build
	gcc -std=gnu2x -O2 -Wall -Wno-unused-function -o $@ $< -lm

# no game needed
test: build/unit
	build/unit
	python3 tests/test_movie.py

# make test-game WORK=folder MOVIE=movie.bin FRAMES="200 1960"
test-game: build/snapshot build/play
	for f in $(FRAMES); do build/snapshot $(WORK) $(MOVIE) $$f 2>/dev/null | grep -a "snapshot test\|differs" || exit 1; done
	build/play $(WORK) $(MOVIE) 2>/dev/null | grep -a "^core\|^frame\|^[0-9]* frames"

clean:
	rm -rf build

FORCE:

.PHONY: all test test-game clean FORCE
