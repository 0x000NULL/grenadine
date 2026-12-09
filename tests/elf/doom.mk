# Doom target (TARGETS.md #5, DECISIONS.md #56 / #60), built inside the recomp-ps2dev container
# into bin/doom/{doom,doomdemo}.elf (manifest bin/doom/SHA256SUMS; the manifest is committed, the
# ELFs are not, DECISIONS #70: `make doom-elf`). Included by tests/elf/Makefile;
# `make elf` at the repo root. docs/doom-baseline.md has the baseline.
#
# Source. The engine is ozkl/doomgeneric at DOOM_COMMIT, from GitHub's archive of that commit,
# unmodified: the engine objects of doomgeneric's own Makefile (doom/engine.list, its SRC_DOOM minus
# the X11 backend). The archive comes from the cache tools/doom-fetch.sh fills
# (../../cache/doom/dl/, the repo-root cache/ is on the bind mount) when it is there, otherwise it
# is fetched with wget into the scratch directory, as gskit.mk does (DOOM_TARBALL=<path> names
# another local copy). Its identity is checked either way before anything is built
# (../../tools/doom-archive-check.sh: the recorded archive sha256, or its extracted tree's). The platform
# layer is ours, GPL-2: doom/doomgeneric_ps2.c + doom/dg_common.h (doom/LICENSE).
#
# Build. ps2sdk's sample conventions (Makefile.eeglobal: -D_EE -G0 -O2 -Wall, crt0 through
# $(PS2SDK)/ee/startup/linkfile, -Wl,-zmax-page-size=128) without debug information, plus the
# defines of doomgeneric's Makefile (-DNORMALUNIX -DLINUX -DSNDSERV -D_DEFAULT_SOURCE) and a
# 320x200 framebuffer; tools/doom-native.sh builds the native reference with the same defines.
# The engine is compiled once, from inside its source directory with bare file names (the
# Z_ChangeTag macro records __FILE__), into a fixed scratch path; the two ELFs differ only in the
# layer object (doomdemo: -DDG_DEMO). Sound is off (doomgeneric's FEATURE_SOUND is not defined).
# No WAD is needed to build; it is read at run time from host:/freedoom2.wad.

DOOM_COMMIT         := e257a09527062bfb986b6e5e0780839b6cbd5b71
DOOM_URL            := https://github.com/ozkl/doomgeneric/archive/$(DOOM_COMMIT).tar.gz
DOOM_CACHE_TARBALL  := ../../cache/doom/dl/doomgeneric-$(DOOM_COMMIT).tar.gz
DOOM_TARBALL        ?= $(if $(wildcard $(DOOM_CACHE_TARBALL)),$(DOOM_CACHE_TARBALL),)
DOOM_BUILD          ?= /tmp/doom-ps2-build
DOOM_SRC            := $(DOOM_BUILD)/doomgeneric-$(DOOM_COMMIT)/doomgeneric
DOOM_OUT            := bin/doom
DOOM_LAYER          := $(CURDIR)/doom

DOOM_PS2DEV := $(if $(PS2DEV),$(PS2DEV),/usr/local/ps2dev)
DOOM_PS2SDK := $(if $(PS2SDK),$(PS2SDK),$(DOOM_PS2DEV)/ps2sdk)
DOOM_GSKIT  := $(if $(GSKIT),$(GSKIT),$(DOOM_PS2DEV)/gsKit)

DOOM_CC     := mips64r5900el-ps2-elf-gcc
DOOM_CFLAGS := -D_EE -G0 -O2 -Wall -I$(DOOM_PS2SDK)/ee/include -I$(DOOM_PS2SDK)/common/include \
  -I$(DOOM_GSKIT)/include -DNORMALUNIX -DLINUX -DSNDSERV -D_DEFAULT_SOURCE \
  -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 '-DDG_IWAD="host:/freedoom2.wad"'
DOOM_LDFLAGS := -T$(DOOM_PS2SDK)/ee/startup/linkfile -O2 -L$(DOOM_PS2SDK)/ee/lib \
  -L$(DOOM_GSKIT)/lib -Wl,-zmax-page-size=128
DOOM_LIBS := -lgskit -ldmakit -lpad -lm

DOOM_ENGINE_OBJS := $(addsuffix .o,$(shell grep -v '^\#' doom/engine.list))
DOOM_LAYER_SRCS  := doom/doomgeneric_ps2.c doom/dg_common.h
DOOM_ELFS        := $(DOOM_OUT)/doom.elf $(DOOM_OUT)/doomdemo.elf
DOOM_MANIFEST    := $(DOOM_OUT)/SHA256SUMS

doom: $(DOOM_MANIFEST)

# Fetch (or copy), verify, unpack, compile the engine.
$(DOOM_BUILD)/.engine: doom.mk doom/engine.list
	rm -rf $(DOOM_BUILD)
	mkdir -p $(DOOM_BUILD)
	if [ -n "$(DOOM_TARBALL)" ]; then cp "$(DOOM_TARBALL)" $(DOOM_BUILD)/doomgeneric.tar.gz; \
	else wget -q -O $(DOOM_BUILD)/doomgeneric.tar.gz $(DOOM_URL) || \
	  { echo "doom.mk: cannot fetch $(DOOM_URL); run tools/doom-fetch.sh or pass DOOM_TARBALL=<path>"; exit 1; }; fi
	sh ../../tools/doom-archive-check.sh $(DOOM_BUILD)/doomgeneric.tar.gz
	tar -xzf $(DOOM_BUILD)/doomgeneric.tar.gz -C $(DOOM_BUILD)
	cd $(DOOM_SRC) && for o in $(DOOM_ENGINE_OBJS); do \
	  $(DOOM_CC) $(DOOM_CFLAGS) -w -c $${o%.o}.c -o $$o || exit 1; done
	touch $@

$(DOOM_OUT)/doom.elf: $(DOOM_BUILD)/.engine $(DOOM_LAYER_SRCS)
	@mkdir -p $(DOOM_OUT)
	cd $(DOOM_SRC) && $(DOOM_CC) $(DOOM_CFLAGS) -I. -c $(DOOM_LAYER)/doomgeneric_ps2.c -o dg_ps2.o && \
	  $(DOOM_CC) $(DOOM_LDFLAGS) -o $(DOOM_BUILD)/doom.elf $(DOOM_ENGINE_OBJS) dg_ps2.o $(DOOM_LIBS)
	cp $(DOOM_BUILD)/doom.elf $@

$(DOOM_OUT)/doomdemo.elf: $(DOOM_BUILD)/.engine $(DOOM_LAYER_SRCS)
	@mkdir -p $(DOOM_OUT)
	cd $(DOOM_SRC) && $(DOOM_CC) $(DOOM_CFLAGS) -DDG_DEMO -I. -c $(DOOM_LAYER)/doomgeneric_ps2.c -o dg_ps2_demo.o && \
	  $(DOOM_CC) $(DOOM_LDFLAGS) -o $(DOOM_BUILD)/doomdemo.elf $(DOOM_ENGINE_OBJS) dg_ps2_demo.o $(DOOM_LIBS)
	cp $(DOOM_BUILD)/doomdemo.elf $@

# Deterministic manifest; its sha256 is the TARGETS.md #5 row and tools/legal-scan.sh check 5
# accepts any ELF under bin/doom/ named in it.
$(DOOM_MANIFEST): $(DOOM_ELFS)
	cd $(DOOM_OUT) && sha256sum doom.elf doomdemo.elf | LC_ALL=C sort -k2 > SHA256SUMS

doom-clean:
	rm -rf $(DOOM_OUT) $(DOOM_BUILD)

.PHONY: doom doom-clean
