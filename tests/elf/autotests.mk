# ps2autotests (third_party/ps2autotests, ISC, TARGETS.md #1): upstream's prebuilt ELFs committed
# under bin/autotests/<group>/<test>.elf (the conformance set), plus the tests that still build
# from source inside the recomp-ps2dev container under bin/autotests-own/<group>/<test>.elf, each
# next to the real-hardware <test>.expected. Included by tests/elf/Makefile; `make elf` at the
# repo root.
#
# The submodule stays pristine: it is copied to $(AUTOTESTS_BUILD) (a scratch directory inside
# the container), upstream's committed 2019 .elf files are deleted from the copy so nothing
# prebuilt can leak into the output, and upstream's own Makefiles are run there with variables
# passed on the command line only:
#   EE_PREFIX   the ps2dev image has no `ee-` aliases, only mips64r5900el-ps2-elf-*.
#   EE_CC       a generated wrapper around the compiler that drops `-mno-crt0` (removed from
#               ee-gcc; upstream's link rule hardcodes it) and drops upstream's 2019 crt0-ee.o
#               from the link so the toolchain's current ps2sdk crt0 (+ crti/crtbegin) is used.
#               The 2019 crt0 refers to InitKernel / _ps2sdk_libc_init / _ps2sdk_args_parse /
#               _ps2sdk_libc_deinit, which no longer exist, and linking it with -nostartfiles
#               would also skip .ctors, i.e. libcglue's __fioOpsInitialize that wires printf
#               to the SIF fileio RPC. Everything else in the wrapper is passed through.
#   EE_LDFLAGS  upstream's `-L$(PS2SDK)/ee/lib` plus `-Wl,-zmax-page-size=128`, the current
#               ps2sdk default for EE programs (compact LOAD segments; no code change).
# Upstream's link line then ends with its own `-lstdc++ -lc -lkernel`; the modern libcglue is
# pulled in by the driver's default lib spec.
#
# Not built (upstream's 2019 inline asm no longer assembles with binutils 2.45 / gcc 15, which
# use n32 register names; see docs/autotests-baseline.md for the per-test detail):
#   ee/branchdelay   `jalr $t0, $t0` (rd == rs, a deliberate hardware probe) is rejected by gas
#   ee/muldiv        3-operand `div1/divu1 rd,rs,rt` macro form is no longer accepted
#   ee_cop0/performance   deliberately out-of-range mfpc/mtpc/mfps/mtps register numbers
#   ee_fpu/arithmetic compare convert muldiv sqrt   `$t6` scratch register (no such n32 name)
#   ee_fpu/branch    `$t6`/`$t7`;  ee_fpu/transfer  `$t6` plus C++17 narrowing errors in its tables
#   ee_simd/funnel   `$t6`/`$t7`
#   vu0_macro/integer transfer   bare `vi01` VU register names (gas wants `$vi1`) and `$t0`/`$t6`
# The 13 above are recorded, not patched: a submodule is never edited and no source is rewritten.
#
# Two output trees (DECISIONS.md #11, amended 2026-09-22 for M1.12):
#   bin/autotests/<group>/<test>.elf        the CONFORMANCE set: upstream's prebuilt ELF for all 24
#                                           tests (committed next to each source in the submodule;
#                                           the binaries that produced the real-hardware .expected;
#                                           ISC like the rest of the repo), copied byte for byte.
#                                           Manifest: bin/autotests/SHA256SUMS.upstream.
#   bin/autotests-own/<group>/<test>.elf    the 11 tests that still build with today's toolchain,
#                                           kept as build-reproducibility artifacts only (today's n32
#                                           ee-gcc spills a u128 as two 64-bit halves, so several of
#                                           them print stale stack data in the upper 64 bits and
#                                           cannot match the hardware .expected; ee_fpu/fcr prints
#                                           newlib's `nan` where the 2015 libc printed `NaN`).
#                                           Manifest: bin/autotests-own/SHA256SUMS.
# Both trees carry the .expected next to each ELF.

AUTOTESTS_SRC   := $(abspath ../../third_party/ps2autotests)
AUTOTESTS_BUILD ?= /tmp/ps2autotests-build
AUTOTESTS_OUT   := bin/autotests
AUTOTESTS_OWN_OUT := bin/autotests-own
AUTOTESTS_PS2SDK := $(if $(PS2SDK),$(PS2SDK),/usr/local/ps2dev/ps2sdk)

# <group>/<test> pairs that build with the current toolchain (order = manifest order).
AUTOTESTS := \
  ee/alu ee/branch ee/lsu ee/lsudelay \
  ee_fpu/branchdelay ee_fpu/fcr \
  ee_simd/arithmetic ee_simd/compare ee_simd/logic ee_simd/muldiv ee_simd/shuffle
AUTOTESTS_GROUPS := $(sort $(dir $(AUTOTESTS)))

# <group>/<test> pairs taken as upstream prebuilt ELFs: all 24 EE cpu tests (see the header).
AUTOTESTS_UPSTREAM := \
  ee/alu ee/branch ee/branchdelay ee/lsu ee/lsudelay ee/muldiv \
  ee_cop0/performance \
  ee_fpu/arithmetic ee_fpu/branch ee_fpu/branchdelay ee_fpu/compare ee_fpu/convert ee_fpu/fcr \
  ee_fpu/muldiv ee_fpu/sqrt ee_fpu/transfer \
  ee_simd/arithmetic ee_simd/compare ee_simd/funnel ee_simd/logic ee_simd/muldiv ee_simd/shuffle \
  vu0_macro/integer vu0_macro/transfer

AUTOTESTS_ELFS     := $(addprefix $(AUTOTESTS_OWN_OUT)/,$(addsuffix .elf,$(AUTOTESTS)))
AUTOTESTS_EXPECTED := $(addprefix $(AUTOTESTS_OWN_OUT)/,$(addsuffix .expected,$(AUTOTESTS)))
AUTOTESTS_MANIFEST := $(AUTOTESTS_OWN_OUT)/SHA256SUMS

AUTOTESTS_UPSTREAM_ELFS     := $(addprefix $(AUTOTESTS_OUT)/,$(addsuffix .elf,$(AUTOTESTS_UPSTREAM)))
AUTOTESTS_UPSTREAM_EXPECTED := $(addprefix $(AUTOTESTS_OUT)/,$(addsuffix .expected,$(AUTOTESTS_UPSTREAM)))
AUTOTESTS_UPSTREAM_MANIFEST := $(AUTOTESTS_OUT)/SHA256SUMS.upstream

AUTOTESTS_MAKEVARS := EE_PREFIX=mips64r5900el-ps2-elf- EE_CC=$(AUTOTESTS_BUILD)/ee-cc \
  EE_LDFLAGS="-L$(AUTOTESTS_PS2SDK)/ee/lib -Wl,-zmax-page-size=128"

define AUTOTESTS_EE_CC
#!/bin/sh
# generated by tests/elf/autotests.mk: see the comment there
for a in "$$@"; do shift; case "$$a" in -mno-crt0|*/crt0-ee.o) continue;; esac; set -- "$$@" "$$a"; done
exec mips64r5900el-ps2-elf-gcc "$$@"
endef
export AUTOTESTS_EE_CC

autotests: $(AUTOTESTS_MANIFEST) $(AUTOTESTS_UPSTREAM_MANIFEST)

# One build of every group in a fresh scratch copy; the stamp keeps the copy/elf rules in sync.
$(AUTOTESTS_BUILD)/.built: $(AUTOTESTS_SRC)/common/common-ee.mk autotests.mk
	rm -rf $(AUTOTESTS_BUILD)
	mkdir -p $(AUTOTESTS_BUILD)
	cp -r $(AUTOTESTS_SRC)/common $(AUTOTESTS_SRC)/tests $(AUTOTESTS_BUILD)/
	find $(AUTOTESTS_BUILD) -name '*.elf' -delete
	find $(AUTOTESTS_BUILD) -type f ! -name '*.o' -exec sed -i 's/\r$$//' {} +
	printf '%s\n' "$$AUTOTESTS_EE_CC" > $(AUTOTESTS_BUILD)/ee-cc
	chmod +x $(AUTOTESTS_BUILD)/ee-cc
	$(foreach g,$(AUTOTESTS_GROUPS),\
	  $(MAKE) -C $(AUTOTESTS_BUILD)/tests/cpu/$(g) $(AUTOTESTS_MAKEVARS) \
	    $(addsuffix .elf,$(notdir $(filter $(g)%,$(AUTOTESTS)))) &&) true
	touch $@

$(AUTOTESTS_ELFS): $(AUTOTESTS_OWN_OUT)/%.elf: $(AUTOTESTS_BUILD)/.built
	@mkdir -p $(dir $@)
	cp $(AUTOTESTS_BUILD)/tests/cpu/$*.elf $@

# Upstream prebuilt ELFs: byte-for-byte copies out of the pristine submodule (*.elf is binary in
# its .gitattributes, so no checkout setting touches them).
$(AUTOTESTS_UPSTREAM_ELFS): $(AUTOTESTS_OUT)/%.elf: $(AUTOTESTS_SRC)/tests/cpu/%.elf
	@mkdir -p $(dir $@)
	cp $< $@

# The .expected files are the real-hardware truth, copied from the pristine submodule. Upstream's
# blobs are LF; a Windows checkout of the submodule (core.autocrlf=true) has CRLF in its working
# tree, so CRs are stripped on the copy, which gives back the upstream blob byte for byte. The
# scratch source copy above is LF-normalised the same way so the build does not depend on the
# host's checkout settings.
$(AUTOTESTS_OUT)/%.expected: $(AUTOTESTS_SRC)/tests/cpu/%.expected
	@mkdir -p $(dir $@)
	tr -d '\r' < $< > $@

$(AUTOTESTS_OWN_OUT)/%.expected: $(AUTOTESTS_SRC)/tests/cpu/%.expected
	@mkdir -p $(dir $@)
	tr -d '\r' < $< > $@

# Deterministic manifest (LC_ALL=C sort on the path); its sha256 is the TARGETS.md #1 row and
# tools/legal-scan.sh check 5 accepts any ELF under bin/autotests-own/ named in it.
$(AUTOTESTS_MANIFEST): $(AUTOTESTS_ELFS) $(AUTOTESTS_EXPECTED)
	cd $(AUTOTESTS_OWN_OUT) && sha256sum $(addsuffix .elf,$(AUTOTESTS)) $(addsuffix .expected,$(AUTOTESTS)) \
	  | LC_ALL=C sort -k2 > SHA256SUMS

# Same format for the upstream prebuilt (conformance) set; legal-scan check 5 accepts any ELF
# under bin/autotests/ named in it.
$(AUTOTESTS_UPSTREAM_MANIFEST): $(AUTOTESTS_UPSTREAM_ELFS) $(AUTOTESTS_UPSTREAM_EXPECTED)
	cd $(AUTOTESTS_OUT) && sha256sum $(addsuffix .elf,$(AUTOTESTS_UPSTREAM)) \
	  $(addsuffix .expected,$(AUTOTESTS_UPSTREAM)) | LC_ALL=C sort -k2 > SHA256SUMS.upstream

autotests-clean:
	rm -rf $(AUTOTESTS_OUT) $(AUTOTESTS_OWN_OUT) $(AUTOTESTS_BUILD)

.PHONY: autotests autotests-clean
