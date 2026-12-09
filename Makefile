# Top-level loop. Outside the build container every target is forwarded to
# `docker compose run --rm build make <target>`; inside it we drive cmake/ninja/ctest/recomp
# directly. Works with GNU make and mingw32-make.
#
#   make check    build all presets, unit tests under ASan/UBSan, hello.elf end to end (linux run,
#                 windows cross-build), legal scan. Prints RECOMP_CHECK_OK on success.
#   make build    release build of the host tool only
#   make elf      rebuild tests/elf/bin/* in the ps2dev container
#   make doom-elf build only the Doom test ELFs (tests/elf/bin/doom/, never committed, DECISIONS #70)
#   make image    (re)build the recomp-build docker image
#   make shell    interactive shell in the build container
#   make legal    run tools/legal-scan.sh
#   make oracle-image  (re)build the recomp-oracle image (Play! libretro + retroarch; not in check)
#   make oracle-smoke  run tools/oracle/smoke.sh in it (graph/hello/alu under Play!, docs/oracle.md)

.PHONY: all configure build check test elf doom-elf image shell legal clean oracle-image oracle-smoke

ifeq ($(RECOMP_IN_CONTAINER),)
# ---------------------------------------------------------------- host side
COMPOSE := docker compose
# JOBS / BUILD_DIR given on the host command line (`make check JOBS=8 BUILD_DIR=build/t1`) are
# passed on to the container's make; without this they were silently dropped (DECISIONS #55).
FWD := $(foreach v,JOBS BUILD_DIR,$(if $(filter command line,$(origin $(v))),$(v)=$($(v))))
all build configure check test legal clean:
	$(COMPOSE) run --rm build make $@ $(FWD)
# As the host user, and committed ELFs back to 0644 (the linker writes 0755), so a byte-identical
# rebuild leaves `git status` clean (DECISIONS #55).
elf:
	$(COMPOSE) run --rm --user "$$(id -u):$$(id -g)" ps2dev sh -c \
	  'make -C tests/elf && find tests/elf/bin -name "*.elf" -exec chmod 644 {} +'
doom-elf:
	$(COMPOSE) run --rm --user "$$(id -u):$$(id -g)" ps2dev sh -c \
	  'make -C tests/elf doom && chmod 644 tests/elf/bin/doom/*.elf'
image:
	$(COMPOSE) build build
shell:
	$(COMPOSE) run --rm build bash
# Play! oracle (M3.2): heavy, never part of `make check`.
oracle-image:
	$(COMPOSE) build oracle
oracle-smoke:
	$(COMPOSE) run --rm oracle sh tools/oracle/smoke.sh
else
# ----------------------------------------------------------- container side
# JOBS caps ninja so several agents can build concurrently inside the 6-CPU / 16 GB Docker VM
# (two unbounded builds at once have already OOM-restarted the VM, DECISIONS #9).
BUILD_DIR ?= build
JOBS ?= 3
NINJA := ninja -j$(JOBS)
REL := $(BUILD_DIR)/linux-release
CHK := $(BUILD_DIR)/linux-check
WIN := $(BUILD_DIR)/win-release
RECOMP := $(REL)/recomp

all: build

configure: $(REL)/build.ninja $(CHK)/build.ninja $(WIN)/build.ninja
$(REL)/build.ninja: CMakeLists.txt CMakePresets.json
	cmake --preset linux-release -B $(REL)
$(CHK)/build.ninja: CMakeLists.txt CMakePresets.json
	cmake --preset linux-check -B $(CHK)
$(WIN)/build.ninja: CMakeLists.txt CMakePresets.json cmake/toolchain-x86_64-windows.cmake
	cmake --preset win-release -B $(WIN)

build: $(REL)/build.ninja
	$(NINJA) -C $(REL)

check: configure
	$(NINJA) -C $(CHK)
	$(NINJA) -C $(REL)
	$(NINJA) -C $(WIN)
	mkdir -p runs
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
	  ctest --test-dir $(CHK) --output-on-failure 2>&1 | tee runs/check.log
	@grep -q "100% tests passed" runs/check.log
	python3 tools/oracle/ssim_test.py > runs/ssim_test.log 2>&1 || { cat runs/ssim_test.log; exit 1; }
	@tail -n 1 runs/ssim_test.log
	sh tools/legal-scan.sh
	@echo RECOMP_CHECK_OK

test: check

legal:
	sh tools/legal-scan.sh

clean:
	rm -rf $(REL) $(CHK) $(WIN)
endif
