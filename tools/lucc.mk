# Optional mixed toolchain, always separate from normal SDCC builds.
LUCC ?= ../lucc
LUA ?= lua
LUCC_CC = $(LUA) $(LUCC)/lucc.lua --target mcs51 -Isrc -I$(B)
.PHONY: lucc
lucc:
	$(MAKE) B=build/lucc USE_LUCC=1 all

ifeq ($(USE_LUCC),1)
ifneq ($(BOARD),ms2130)
$(error The lucc port currently targets BOARD=ms2130)
endif
# LUCC compiles every C file. SDCC compiles what LUCC cannot: the start of main.c
# (interrupt vectors and the XINIT fix, LUCC_STARTUP), the Timer0 interrupt handler
# (LUCC_AUDIO_ISR) and par_sample's assembly (LUCC_VIDEO_ASM).
LUCC_NATIVE_RELS := $(RELS)
RELS := $(B)/startup.rel $(B)/audio_isr.rel $(B)/video_asm.rel $(RELS)
LUCC_DEPS := tools/lucc.mk $(wildcard $(LUCC)/targets/mcs51/*.lua $(LUCC)/frontend/*.lua $(LUCC)/ir/*.lua) $(LUCC)/lucc.lua
$(LUCC_NATIVE_RELS): $(B)/%.rel: src/%.c $(wildcard src/*.h) $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) -DLUCC_NATIVE=1 -Dmain=firmware_main $< -o $(B)/$*.asm
	$(SDAS) -plosgffw $@ $(B)/$*.asm
	$(PYTHON) tools/outline.py $(B)/$*.asm --area LUCC --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/$*.asm

$(B)/startup.rel: src/main.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) -DLUCC_STARTUP -c $< -o $@

$(B)/audio_isr.rel: src/audio.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) -DLUCC_AUDIO_ISR -c $< -o $@

$(B)/video_asm.rel: src/video.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) -DLUCC_VIDEO_ASM -c $< -o $@
endif

# The reconstruction checkout provides peripherals but omits its sibling CPU.
# Pin upstream emu8051 and fix stack accesses to use indirect RAM above 0x7f.
EMU_DIR = build/lucc/emu8051
MODEL_DIR ?= build/openms213x/emulator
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
