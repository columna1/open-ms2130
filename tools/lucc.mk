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
RELS := $(B)/startup.rel $(B)/rescue_spi.rel $(B)/rescue_settings.rel $(B)/audio_isr.rel $(B)/uvc_boot.rel $(B)/video_timed.rel $(B)/dwc3_boot.rel $(B)/usb_hid_boot.rel $(RELS)
# The boot settings reader and HID reflasher must use SDCC SPI.
RESCUE_FLAGS = -DLUCC_RESCUE -DRESCUE_SPI
$(B)/rescue_spi.rel: src/spi_flash.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) $(NOOPT_spi_flash) $(RESCUE_FLAGS) -c $< -o $@

$(B)/rescue_settings.rel: src/settings.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) $(RESCUE_FLAGS) -DRESCUE_SETTINGS -c $< -o $@

SDCC_INCLUDE ?= $(shell $(SDCC) -mmcs51 --print-search-dirs | grep -m1 "/sdcc/include$$")
LUCC_DEPS := tools/lucc.mk $(wildcard $(LUCC)/targets/mcs51/*.lua $(LUCC)/frontend/*.lua $(LUCC)/ir/*.lua) $(LUCC)/lucc.lua
LUCC_NATIVE_RELS := $(addprefix $(B)/,main.rel spi_flash.rel edid.rel settings.rel hdmi_info.rel hdmirx.rel nosig.rel audio.rel uvc.rel video.rel dwc3.rel usb_hid.rel)
$(LUCC_NATIVE_RELS): $(B)/%.rel: src/%.c $(wildcard src/*.h) $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) -DLUCC_NATIVE=1 -Dmain=firmware_main $< -o $(B)/$*.asm
	$(SDAS) -plosgffw $@ $(B)/$*.asm
	$(PYTHON) tools/outline.py $(B)/$*.asm --area LUCC --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/$*.asm

# LUCC has no inline assembly or interrupt handlers: SDCC builds the Timer0 handler
# and its tick counter from audio.c, and LUCC the rest of the file.
$(B)/audio_isr.rel: src/audio.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) -DLUCC_AUDIO_ISR -c $< -o $@

# The recovery loop enumerates with uvc.c's descriptors and stops streams on USB reset:
# SDCC builds that part (LUCC_UVC_BOOT), LUCC the probe, control and streaming code.
$(B)/uvc_boot.rel: src/uvc.c $(wildcard src/*.h) tools/lucc.mk Makefile tools/outline.py | $(B)
	$(SDCC) $(CFLAGS) $(NOOPT_uvc) -DLUCC_RESCUE -DLUCC_UVC_BOOT -S $< -o $(B)/uvc_boot.asm
	$(SDAS) -plosgffw $@ $(B)/uvc_boot.asm
	$(PYTHON) tools/outline.py $(B)/uvc_boot.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/uvc_boot.asm

# video.c's main-loop timing code, what it calls, par_sample's assembly and the parts the
# recovery loop reaches stay SDCC (LUCC_VIDEO_TIMED); LUCC compiles the rest.
$(B)/video_timed.rel: src/video.c $(wildcard src/*.h) tools/lucc.mk Makefile tools/outline.py | $(B)
	$(SDCC) $(CFLAGS) $(NOOPT_video) -DLUCC_VIDEO_TIMED -S $< -o $(B)/video_timed.asm
	$(SDAS) -plosgffw $@ $(B)/video_timed.asm
	$(PYTHON) tools/outline.py $(B)/video_timed.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/video_timed.asm

# The recovery loop's USB stack stays SDCC (LUCC_RESCUE). LUCC compiles the streaming
# endpoint routines of dwc3.c and the settings and EDID commands of usb_hid.c.
$(B)/dwc3_boot.rel: src/dwc3.c $(wildcard src/*.h) $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) -DLUCC_RESCUE -I$(SDCC_INCLUDE) -E $< > $(B)/dwc3_boot.c
	$(SDCC) $(CFLAGS) $(NOOPT_dwc3) -S $(B)/dwc3_boot.c -o $(B)/dwc3_boot.asm
	$(SDAS) -plosgffw $@ $(B)/dwc3_boot.asm
	$(PYTHON) tools/outline.py $(B)/dwc3_boot.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/dwc3_boot.asm

$(B)/usb_hid_boot.rel: src/usb_hid.c $(wildcard src/*.h) $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) $(RESCUE_FLAGS) -I$(SDCC_INCLUDE) -E $< > $(B)/usb_hid_boot.c
	$(SDCC) $(CFLAGS) $(NOOPT_usb_hid) -S $(B)/usb_hid_boot.c -o $(B)/usb_hid_boot.asm
	$(SDAS) -plosgffw $@ $(B)/usb_hid_boot.asm
	$(PYTHON) tools/outline.py $(B)/usb_hid_boot.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/usb_hid_boot.asm

$(B)/startup.rel: src/main.c $(wildcard src/*.h) tools/lucc.mk Makefile | $(B)
	$(SDCC) $(CFLAGS) $(RESCUE_FLAGS) -DLUCC_STARTUP -c $< -o $@

# Retain the SDCC optimizer and outliner for the remaining SDCC files.
$(filter-out $(B)/rescue_settings.rel $(B)/rescue_spi.rel $(B)/startup.rel $(B)/audio_isr.rel $(B)/uvc_boot.rel $(B)/video_timed.rel $(B)/dwc3_boot.rel $(B)/usb_hid_boot.rel $(LUCC_NATIVE_RELS),$(RELS)): $(B)/%.rel: src/%.c $(wildcard src/*.h) $(LUCC_DEPS) Makefile tools/outline.py | $(B)
	$(LUCC_CC) $(LUCC_CPP_$*) -I$(SDCC_INCLUDE) -E $< > $(B)/$*.c
	$(SDCC) $(CFLAGS) $(NOOPT_$*) -S $(B)/$*.c -o $(B)/$*.asm
	$(SDAS) -plosgffw $@ $(B)/$*.asm
	$(PYTHON) tools/outline.py $(B)/$*.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/$*.asm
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
