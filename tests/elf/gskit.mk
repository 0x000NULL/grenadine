# gsKit examples (TARGETS.md #2, AFL-2.0), built inside the recomp-ps2dev container into
# bin/gskit/<name>.elf (manifest bin/gskit/SHA256SUMS). Included by tests/elf/Makefile;
# `make elf` at the repo root. docs/gskit-baseline.md has the survey of every example, the
# choice, the asset policy and where the pipeline stops today (DECISIONS.md #27).
#
# Source. The ps2dev image installs gsKit's libraries and headers ($GSKIT, built from gsKit
# 8ef73d05f022d14b3ded7c70cba670fe333ed61a: its $GSKIT/lib/pkgconfig/gsKit.pc records that
# commit) but not the examples. They are taken from GitHub's archive of that same commit,
# fetched into a scratch directory inside the container and checked against a pinned sha256
# before anything is built (GSKIT_TARBALL=<path> uses a local copy of the same archive
# instead; the check still applies). Nothing from the archive is edited.
#
# Build. gsKit builds its examples with CMake, which the ps2dev image does not ship. The
# compile and link command lines below are the ones gsKit's own CMakeLists.txt produces at that
# commit with the image's toolchain file ($PS2SDK/ps2dev.cmake), as gsKit's Makefile invokes
# it (RelWithDebInfo; interprocedural optimisation on; libjpeg/libpng/libtiff found through the
# image's pkg-config, hence -DHAVE_LIBJPEG/-DHAVE_LIBPNG/-DHAVE_LIBTIFF), captured verbatim from
# `cmake --build build -v` in a throwaway container. Same working directory (<src>/build),
# same object paths, same flags and library order. The one difference: CMake links the gsKit
# libraries it has just rebuilt in-tree, this file links the image's installed copies
# ($GSKIT/lib, same commit), as samples.mk links the image's ps2sdk. The scratch path is fixed
# because -g records the compile directory and source paths.
#
# Debug sections. CMake's RelWithDebInfo leaves ~5.5 MB of uncompressed DWARF in the examples
# that pull in libjpeg/libtiff (57 MB for the set). The committed copies get
# `objcopy --strip-debug`: .debug_* only; every loadable section, the symbol table and the
# string table are unchanged (recomp never reads DWARF; symtab-driven discovery still works).
#
# Assets. Examples open their data files by relative path, which libcglue resolves against
# host:/ (argc is 0 under the HLE). Only files that are evidently gsKit/ps2dev's own work are
# copied, to bin/gskit/host/<example>/ (the directory to pass as --host-dir). Photographs,
# third-party fonts, stock images, the IJG test image and anything showing a trademark stay out
# (docs/gskit-baseline.md, "Assets"); those examples run without them. linuz-texture is not
# built at all: its source embeds a third-party character drawing.

GSKIT_COMMIT         := 8ef73d05f022d14b3ded7c70cba670fe333ed61a
GSKIT_URL            := https://github.com/ps2dev/gsKit/archive/$(GSKIT_COMMIT).tar.gz
GSKIT_TARBALL_SHA256 := 1d601761eea82fbda2adf28a3cdc73d6c424ff7c33faa9b37391c14014bce313
GSKIT_BUILD          ?= /tmp/gskit-examples-build
GSKIT_SRC            := $(GSKIT_BUILD)/gsKit-$(GSKIT_COMMIT)
GSKIT_BDIR           := $(GSKIT_SRC)/build
GSKIT_OUT            := bin/gskit

GSKIT_PS2DEV := $(if $(PS2DEV),$(PS2DEV),/usr/local/ps2dev)
GSKIT_PS2SDK := $(if $(PS2SDK),$(PS2SDK),$(GSKIT_PS2DEV)/ps2sdk)
GSKIT_INST   := $(if $(GSKIT),$(GSKIT),$(GSKIT_PS2DEV)/gsKit)

# <name>:<sources under examples/, comma-separated>:<extra libraries, comma-separated>
GSKIT_EXAMPLES := \
  alpha:alpha/alpha.c: \
  atlas:atlas/atlas.c: \
  basic:basic/basic.c: \
  bigtex:bigtex/bigtex.c: \
  clut:clut/clut.c: \
  clutcsm:clutcsm/clutcsm.c: \
  coverflow:coverflow/coverflow.c: \
  cube:cube/cube.c:-ldraw,-lmath3d \
  fb:fb/fb.c: \
  fhdbg:fhdbg/fhdbg.c: \
  font:font/font.c: \
  fontm:fontm/fontm.c: \
  hires:hires/main.c:-ldraw,-lgraph,-lmath3d,-lpacket,-ldma \
  modetest:modetest/modetest.c,modetest/pad.c:-lpad \
  modetesthires:modetesthires/modetesthires.c,modetesthires/pad.c:-lpad \
  pixelperfect:pixelperfect/pixelperfect.c: \
  png-texture:png-texture/textures.c: \
  texstream:texstream/texstream.c: \
  textures:textures/textures.c: \
  vsync:vsync/vsync.c:

# <example>:<file under examples/<example>/> copied to bin/gskit/host/<example>/<file>.
GSKIT_ASSETS := \
  alpha:alpha.tiff \
  fontm:test.bmp \
  pixelperfect:128x128.png \
  pixelperfect:132x132.png \
  png-texture:test.png \
  texstream:texstream.png \
  textures:ps2dev.jpg

gskit_name = $(word 1,$(subst :, ,$(1)))
gskit_srcs = $(subst $(comma), ,$(word 2,$(subst :, ,$(1))))
gskit_libs = $(subst $(comma), ,$(word 3,$(subst :, ,$(1))))
comma := ,

GSKIT_CC := mips64r5900el-ps2-elf-gcc
GSKIT_OBJCOPY := mips64r5900el-ps2-elf-objcopy

# Toolchain-file flags (CMAKE_C_FLAGS_INIT) + RelWithDebInfo + CMake's GCC IPO flags.
GSKIT_FLAGS := -I$(GSKIT_PS2SDK)/ee/include -I$(GSKIT_PS2SDK)/common/include \
  -I$(GSKIT_PS2DEV)/gsKit/include -I$(GSKIT_PS2SDK)/ports/include -D_EE -DPS2 -D__PS2__ -O2 -G0 \
  -O2 -g -DNDEBUG -flto=auto -fno-fat-lto-objects
GSKIT_DEFS_INCS := -DHAVE_LIBJPEG -DHAVE_LIBPNG -DHAVE_LIBTIFF \
  -I$(GSKIT_PS2SDK)/ports/lib/pkgconfig/../../include/libpng16 \
  -I$(GSKIT_SRC)/ee/gs/include -I$(GSKIT_SRC)/ee/dma/include -I$(GSKIT_SRC)/ee/toolkit/include
GSKIT_LDFLAGS := -L$(GSKIT_PS2SDK)/ee/lib -L$(GSKIT_PS2DEV)/gsKit/lib -L$(GSKIT_PS2SDK)/ports/lib \
  -Wl,-zmax-page-size=128 -T$(GSKIT_PS2SDK)/ee/startup/linkfile
GSKIT_LIBS := $(GSKIT_INST)/lib/libgskit_toolkit.a $(GSKIT_INST)/lib/libgskit.a \
  $(GSKIT_INST)/lib/libdmakit.a
GSKIT_EXT1 := -ljpeg -ltiff -lz -ljpeg -llzma -lpng16 -lm -lz
GSKIT_EXT2 := -ljpeg -ltiff -llzma -lpng16 -lm

GSKIT_NAMES    := $(foreach e,$(GSKIT_EXAMPLES),$(call gskit_name,$(e)))
GSKIT_ELFS     := $(addprefix $(GSKIT_OUT)/,$(addsuffix .elf,$(GSKIT_NAMES)))
GSKIT_HOSTDATA := $(foreach a,$(GSKIT_ASSETS),host/$(subst :,/,$(a)))
GSKIT_MANIFEST := $(GSKIT_OUT)/SHA256SUMS

gskit: $(GSKIT_MANIFEST)

# Fetch (or copy), verify, unpack; then compile and link every example exactly as CMake does.
$(GSKIT_BUILD)/.built: gskit.mk
	rm -rf $(GSKIT_BUILD)
	mkdir -p $(GSKIT_BUILD)
	if [ -n "$(GSKIT_TARBALL)" ]; then cp "$(GSKIT_TARBALL)" $(GSKIT_BUILD)/gsKit.tar.gz; \
	else wget -q -O $(GSKIT_BUILD)/gsKit.tar.gz $(GSKIT_URL) || \
	  { echo "gskit.mk: cannot fetch $(GSKIT_URL); pass GSKIT_TARBALL=<path>"; exit 1; }; fi
	echo "$(GSKIT_TARBALL_SHA256)  $(GSKIT_BUILD)/gsKit.tar.gz" | sha256sum -c -
	tar -xzf $(GSKIT_BUILD)/gsKit.tar.gz -C $(GSKIT_BUILD)
	mkdir -p $(GSKIT_BDIR)
	$(foreach e,$(GSKIT_EXAMPLES),\
	  $(foreach s,$(call gskit_srcs,$(e)),\
	    mkdir -p $(GSKIT_BDIR)/CMakeFiles/$(call gskit_name,$(e)).dir/examples/$(dir $(s)) && \
	    cd $(GSKIT_BDIR) && $(GSKIT_CC) $(GSKIT_DEFS_INCS) $(GSKIT_FLAGS) \
	      -o CMakeFiles/$(call gskit_name,$(e)).dir/examples/$(s).obj -c $(GSKIT_SRC)/examples/$(s) && cd $(CURDIR) &&) \
	  cd $(GSKIT_BDIR) && $(GSKIT_CC) $(GSKIT_FLAGS) $(GSKIT_LDFLAGS) \
	    $(foreach s,$(call gskit_srcs,$(e)),CMakeFiles/$(call gskit_name,$(e)).dir/examples/$(s).obj) \
	    -o $(call gskit_name,$(e)).elf $(GSKIT_LIBS) $(GSKIT_EXT1) $(call gskit_libs,$(e)) \
	    $(GSKIT_EXT2) $(call gskit_libs,$(e)) && cd $(CURDIR) &&) true
	touch $@

$(GSKIT_ELFS): $(GSKIT_OUT)/%.elf: $(GSKIT_BUILD)/.built
	@mkdir -p $(GSKIT_OUT)
	$(GSKIT_OBJCOPY) --strip-debug $(GSKIT_BDIR)/$*.elf $@

$(addprefix $(GSKIT_OUT)/,$(GSKIT_HOSTDATA)): $(GSKIT_OUT)/host/%: $(GSKIT_BUILD)/.built
	@mkdir -p $(dir $@)
	cp $(GSKIT_SRC)/examples/$* $@

# Deterministic manifest (LC_ALL=C sort on the path); its sha256 is the TARGETS.md #2 gsKit row
# and tools/legal-scan.sh check 5 accepts any ELF under bin/gskit/ named in it.
$(GSKIT_MANIFEST): $(GSKIT_ELFS) $(addprefix $(GSKIT_OUT)/,$(GSKIT_HOSTDATA))
	cd $(GSKIT_OUT) && sha256sum $(addsuffix .elf,$(GSKIT_NAMES)) $(GSKIT_HOSTDATA) \
	  | LC_ALL=C sort -k2 > SHA256SUMS

gskit-clean:
	rm -rf $(GSKIT_OUT) $(GSKIT_BUILD)

.PHONY: gskit gskit-clean
