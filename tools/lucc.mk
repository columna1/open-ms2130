# Optional LUCC build, always separate from normal SDCC builds: LUCC compiles the
# firmware's C files, unchanged, as one program, and SDCC assembles and links it
# with its library (startup, multiplication and division helpers).
LUCC ?= ../lucc
LUA ?= lua
# __SDCC: the firmware's assembly is behind #ifdef __SDCC (host tests leave it out), and LUCC takes it as SDCC does.
LUCC_CC = $(LUA) $(LUCC)/lucc.lua --target mcs51 -D__SDCC -Isrc -I$(B)
.PHONY: lucc lucc-test-boot
lucc:
	$(MAKE) B=$(B)/lucc USE_LUCC=1 all
# MS2130S/MS2131S: the simulated boot test (uCsim) on the LUCC build.
lucc-test-boot:
	$(MAKE) B=$(B)/lucc USE_LUCC=1 test-boot

ifeq ($(USE_LUCC),1)
LUCC_DEPS := tools/lucc.mk $(wildcard $(LUCC)/targets/mcs51/*.lua $(LUCC)/frontend/*.lua $(LUCC)/ir/*.lua) $(LUCC)/lucc.lua
RELS := $(B)/firmware.rel
# One program, so no C file goes into the gap between the reload pieces (RLDGAP). CSEG goes there
# instead: the naked assembly functions and SDCC's library helpers (about 1.1 KB of its 1,203 B).
# PACK_CHECK fails the build if it grows into the second piece.
# Nothing goes behind the second piece either (RLDEND, edid.c on the MS2131 with SDCC).
LDFLAGS := $(filter-out -Wl-bRLDGAP=% -Wl-bRLDEND=%,$(LDFLAGS)) $(patsubst -Wl-bRLDGAP=%,-Wl-bCSEG=%,$(filter -Wl-bRLDGAP=%,$(LDFLAGS)))

$(B)/firmware.rel: $(SRCS) $(wildcard src/*.h) $(B)/fw_version.h $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) $(BOARD_FLAGS) $(SRCS) -o $(B)/firmware.asm
	$(SDAS) -plosgffw $@ $(B)/firmware.asm
	$(PYTHON) tools/outline.py --out $(B) --area LUCC --keep "$(OUTLINE_KEEP)" $(B)/firmware.asm
	$(SDAS) -plosgffw $@ $(B)/firmware.asm
	# The boot test finds the SPI code in spi_flash.rst; here it is all in firmware.rst.
	ln -sf firmware.rst $(B)/spi_flash.rst
endif

# The reconstruction checkout provides peripherals but omits its sibling CPU.
# Pin upstream emu8051 and fix stack accesses to use indirect RAM above 0x7f.
EMU_DIR = build/lucc/emu8051
MODEL_DIR ?= ../openms213x/emulator
$(EMU_DIR)/opcodes-stack.c:
	mkdir -p $(EMU_DIR)
	git -C $(EMU_DIR) init -q
	git -C $(EMU_DIR) fetch -q --depth=1 https://github.com/jarikomppa/emu8051.git 5dc681275151c4a5d7b85ec9ff4ceb1b25abd5a8
	git -C $(EMU_DIR) checkout -q FETCH_HEAD -- core.c disasm.c emu8051.h opcodes.c LICENSE
	sed '/_mem(aCPU, aCPU->mSFR\[REG_SP\]/s/_mem(/_mem_indir(/' $(EMU_DIR)/opcodes.c > $@

build/lucc/sim: tools/lucc_sim.c $(EMU_DIR)/opcodes-stack.c $(MODEL_DIR)/ms2130_model.h $(wildcard $(MODEL_DIR)/*.c)
	$(CC) -O2 -I$(EMU_DIR) -I$(MODEL_DIR) $(filter %.c,$^) $(EMU_DIR)/core.c $(EMU_DIR)/disasm.c -o $@

.PHONY: lucc-sim
lucc-sim: lucc build/lucc/sim
	$(PYTHON) tools/pack_fw.py --verify build/lucc/open_ms2130.bin
	$(PYTHON) tools/stack_depth.py build/lucc
	build/lucc/sim build/lucc/open_ms2130.bin build/lucc/open_ms2130.map $(if $(FLASH_SNAPSHOT),"$(FLASH_SNAPSHOT)")
