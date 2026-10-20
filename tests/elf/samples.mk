# ps2sdk samples (TARGETS.md #2, AFL-2.0) plus own ps2sdk programs, built inside the
# recomp-ps2dev container into bin/samples/<name>.elf (manifest bin/samples/SHA256SUMS).
# Included by tests/elf/Makefile; `make elf` at the repo root. See docs/samples-baseline.md
# for the survey of every EE sample, why these were chosen, and where the pipeline stops today.
#
# Source: the samples the ps2dev image installs under $(PS2SDK)/samples. For every directory
# used here they are byte-identical to ps2sdk 3304cd864748ce40b1ff9fb41cc5a700f5e573a0 (each
# upstream Makefile.sample is installed as Makefile; checked when this file was written). They
# are copied to $(SAMPLES_BUILD) (a scratch directory inside the container) and built there with
# the samples' own Makefiles and ps2sdk's samples/Makefile.eeglobal, unchanged, with no variable
# overrides at all: `make -r -C <dir>` exactly as the image's samples/Makefile does it. The
# scratch path is fixed because -gdwarf-2 records the compile directory in the ELF.
#
# The own programs (tests/elf/ee/kthread.c, kintr.c, padscript.c; our code, not ps2sdk's) cover
# what no sample exercises: thread scheduling and semaphores, the INTC VBLANK handler, kernel alarms
# (SetAlarm / iSetAlarm / ReleaseAlarm), a DMAC handler, and (padscript, M4.1, linked with -lpad)
# the per-field pad state a --pad-script drives. rpc/pad (rom0:PADMAN, libpad) and rpc/padx
# (rom0:XPADMAN, libpadx) are ps2sdk's own pad samples: modes, DualShock, pressure. Each is built by a generated
# two-line Makefile that includes the same Makefile.pref/Makefile.eeglobal as the samples, so
# both families use identical flags, crt0 and libraries. Their .expected files are hand-written
# from the EE kernel semantics (tests/elf/ee/*.expected, DERIVED, NOT HARDWARE) and copied here.
#
# libcglue/regress (ps2tests) reads host: files relative to its working directory; its
# Makefile's `input` rule writes testfiles/dummy ("hello world\n"), which is kept as
# bin/samples/host/testfiles/dummy for the M2 host: I/O work.

SAMPLES_PS2SDK := $(if $(PS2SDK),$(PS2SDK),/usr/local/ps2dev/ps2sdk)
SAMPLES_SRC    := $(SAMPLES_PS2SDK)/samples
SAMPLES_BUILD  ?= /tmp/ps2sdk-samples-build
SAMPLES_OUT    := bin/samples

# <out name>:<sample dir under $(PS2SDK)/samples>:<ELF the sample's Makefile writes>
SAMPLES_PS2SDK_LIST := \
  timer_alarm:kernel/timer_alarm:test_alarm.elf \
  timer_alarm_stop:kernel/timer_alarm_stop:test_alarm_stop.elf \
  timer_alarm_sleep:kernel/timer_alarm_sleep:test_alarm_sleep.elf \
  systemTime:kernel/systemTime:test_systemTime.elf \
  nanosleep:libcglue/nanosleep:nanosleep_test.elf \
  regress:libcglue/regress:ps2tests.elf \
  rewinddir:libcglue/rewinddir:rewinddir_test.elf \
  graph:graph:graph.elf \
  pad:rpc/pad:pad_example.elf \
  padx:rpc/padx:padx_sample.elf
SAMPLES_OWN := kthread kintr padscript
# Extra libraries of an own program (its generated Makefile's EE_LIBS line; none = no line).
SAMPLES_OWN_LIBS_padscript := -lpad

sample_name = $(word 1,$(subst :, ,$(1)))
sample_dir  = $(word 2,$(subst :, ,$(1)))
sample_elf  = $(word 3,$(subst :, ,$(1)))

SAMPLES_NAMES    := $(foreach s,$(SAMPLES_PS2SDK_LIST),$(call sample_name,$(s))) $(SAMPLES_OWN)
SAMPLES_ELFS     := $(addprefix $(SAMPLES_OUT)/,$(addsuffix .elf,$(SAMPLES_NAMES)))
SAMPLES_EXPECTED := $(addprefix $(SAMPLES_OUT)/,$(addsuffix .expected,$(SAMPLES_OWN)))
SAMPLES_HOSTDATA := $(SAMPLES_OUT)/host/testfiles/dummy
SAMPLES_MANIFEST := $(SAMPLES_OUT)/SHA256SUMS

samples: $(SAMPLES_MANIFEST)

# One build of every sample and own program in a fresh scratch tree.
$(SAMPLES_BUILD)/.built: samples.mk $(addprefix ee/,$(addsuffix .c,$(SAMPLES_OWN)))
	rm -rf $(SAMPLES_BUILD)
	mkdir -p $(SAMPLES_BUILD)
	$(foreach s,$(SAMPLES_PS2SDK_LIST),\
	  mkdir -p $(SAMPLES_BUILD)/$(dir $(call sample_dir,$(s))) && \
	  cp -r $(SAMPLES_SRC)/$(call sample_dir,$(s)) $(SAMPLES_BUILD)/$(call sample_dir,$(s)) && \
	  $(MAKE) -r -C $(SAMPLES_BUILD)/$(call sample_dir,$(s)) &&) true
	$(foreach o,$(SAMPLES_OWN),\
	  mkdir -p $(SAMPLES_BUILD)/own/$(o) && \
	  sed 's/\r$$//' ee/$(o).c > $(SAMPLES_BUILD)/own/$(o)/$(o).c && \
	  printf '%s\n' 'EE_BIN = $(o).elf' 'EE_OBJS = $(o).o' $(if $(SAMPLES_OWN_LIBS_$(o)),'EE_LIBS = $(SAMPLES_OWN_LIBS_$(o))') \
	    'all: $$(EE_BIN)' 'include $$(PS2SDK)/samples/Makefile.pref' 'include $$(PS2SDK)/samples/Makefile.eeglobal' \
	    > $(SAMPLES_BUILD)/own/$(o)/Makefile && \
	  $(MAKE) -r -C $(SAMPLES_BUILD)/own/$(o) &&) true
	touch $@

define SAMPLES_COPY_RULE
$(SAMPLES_OUT)/$(call sample_name,$(1)).elf: $(SAMPLES_BUILD)/.built
	@mkdir -p $(SAMPLES_OUT)
	cp $(SAMPLES_BUILD)/$(call sample_dir,$(1))/$(call sample_elf,$(1)) $$@
endef
$(foreach s,$(SAMPLES_PS2SDK_LIST),$(eval $(call SAMPLES_COPY_RULE,$(s))))

$(addprefix $(SAMPLES_OUT)/,$(addsuffix .elf,$(SAMPLES_OWN))): $(SAMPLES_OUT)/%.elf: $(SAMPLES_BUILD)/.built
	@mkdir -p $(SAMPLES_OUT)
	cp $(SAMPLES_BUILD)/own/$*/$*.elf $@

$(SAMPLES_EXPECTED): $(SAMPLES_OUT)/%.expected: ee/%.expected
	@mkdir -p $(SAMPLES_OUT)
	tr -d '\r' < $< > $@

$(SAMPLES_HOSTDATA): $(SAMPLES_BUILD)/.built
	@mkdir -p $(dir $@)
	cp $(SAMPLES_BUILD)/libcglue/regress/testfiles/dummy $@

# Deterministic manifest (LC_ALL=C sort on the path); its sha256 is the TARGETS.md #2 row and
# tools/legal-scan.sh check 5 accepts any ELF under bin/samples/ named in it.
$(SAMPLES_MANIFEST): $(SAMPLES_ELFS) $(SAMPLES_EXPECTED) $(SAMPLES_HOSTDATA)
	cd $(SAMPLES_OUT) && sha256sum $(addsuffix .elf,$(SAMPLES_NAMES)) \
	  $(addsuffix .expected,$(SAMPLES_OWN)) host/testfiles/dummy | LC_ALL=C sort -k2 > SHA256SUMS

samples-clean:
	rm -rf $(SAMPLES_OUT) $(SAMPLES_BUILD)

.PHONY: samples samples-clean
