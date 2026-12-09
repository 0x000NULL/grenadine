# Freestanding EE test programs. Built inside the recomp-ps2dev container:
#   make elf            (from the repo root; runs this file in the container)
# Outputs are committed to bin/ so `make check` never needs the cross toolchain.
#
# Programs print through the EE SIO TX register (0x1000F180) and exit through the
# runtime-only debug port 0x1000FFF0 (32-bit write = exit code). Each program is committed
# twice: stripped (<name>.elf, the "retail-like" input) and with its symbol table
# (<name>_sym.elf, for symtab-driven discovery tests).

EE_CC     ?= mips64r5900el-ps2-elf-gcc
EE_STRIP  ?= mips64r5900el-ps2-elf-strip

EE_CFLAGS := -D_EE -O2 -G0 -Wall -Wextra -ffreestanding -nostdlib -fno-builtin \
             -fno-pic -mno-abicalls -mno-gpopt -fno-stack-protector
EE_LDFLAGS:= -nostdlib -T ee/link.ld -Wl,--gc-sections

EE_TESTS := hello
EE_ELFS  := $(addprefix bin/,$(addsuffix .elf,$(EE_TESTS))) $(addprefix bin/,$(addsuffix _sym.elf,$(EE_TESTS)))

all: $(EE_ELFS) autotests samples gskit doom

# ps2autotests (submodule) -> bin/autotests/; see autotests.mk.
include autotests.mk

# ps2sdk samples + own ps2sdk kernel programs -> bin/samples/; see samples.mk.
include samples.mk

# gsKit examples -> bin/gskit/; see gskit.mk.
include gskit.mk

# Doom (doomgeneric + our GPL-2 layer) -> bin/doom/, never committed (DECISIONS #70); see doom.mk.
include doom.mk

bin/%_sym.elf: ee/%.c ee/crt0.S ee/link.ld ee/ps2test.h
	@mkdir -p bin
	$(EE_CC) $(EE_CFLAGS) $(EE_LDFLAGS) -o $@ ee/crt0.S $<

bin/%.elf: bin/%_sym.elf
	cp $< $@
	$(EE_STRIP) --strip-all $@

clean: autotests-clean samples-clean gskit-clean doom-clean
	rm -f bin/*.elf

.PHONY: all clean
