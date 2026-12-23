# SPDX-License-Identifier: MIT
SDCC ?= sdcc
SDAS ?= sdas8051
PYTHON ?= python3
MS213X_FLASH ?= ms213x_flash

# make BOARD=ms2131: build for the MS2131 (own directory, so both can be built side by side)
BOARD ?= ms2130
VERIFY = --verify
ifeq ($(BOARD),ms2131)
B = build-ms2131
BOARD_FLAGS = -DBOARD_MS2131
else ifeq ($(BOARD),ms2130s)
B = build-ms2130s
BOARD_FLAGS = -DBOARD_MS2130S
VERIFY = --verify-ms2130s
else ifeq ($(BOARD),ms2130)
B = build
else
$(error Unsupported BOARD=$(BOARD). Choose ms2130, ms2131 or ms2130s)
endif

CFLAGS = -mmcs51 --model-large --opt-code-size --std-c99 -Isrc -I$(B) $(BOARD_FLAGS)
LDFLAGS = -mmcs51 --model-large --code-loc 0x0000 --code-size 0xFC00 --xram-loc 0x1000 --xram-size 0x1000

SRCS = src/main.c src/hw.c src/spi_flash.c src/dwc3.c src/uvc.c src/video.c src/audio.c src/nosig.c src/hdmirx.c src/settings.c src/edid.c src/usb_hid.c
ifeq ($(BOARD),ms2131)
SRCS += src/hdmitx.c src/codec.c
endif
ifeq ($(BOARD),ms2130s)
SRCS := $(patsubst src/video.c,src/video_s.c,$(SRCS)) src/flash_update.c
endif
# The flash is nearly full, so each file gets the optimizations that make it smallest, as far as the
# direct-addressed internal RAM allows: SDCC's spill locations (sloc) for gcse / loop invariants go in DSEG
# (0x08..0x7F, ~110 B left after bits/overlay), which the linker must fit. Picked by trying all 16 combinations
# of these four flags per file; functions that would need too much RAM have a "#pragma nogcse".
# Check: the link (DSEG must fit) and tools/stack_depth.py vs. the stack space in build/open_ms2130.mem.
NOOPT_dwc3      = --noinvariant --nogcse
NOOPT_edid      = --noinvariant
NOOPT_flash_update = --noinvariant --nogcse
NOOPT_hw        = --nogcse
NOOPT_nosig     = --noinvariant
NOOPT_spi_flash = --noinvariant
NOOPT_uvc       = --noinvariant --noinduction

# Functions that run on every main-loop pass while streaming (or every frame, or at 10 Hz) and the register
# accessors they call: tools/outline.py leaves their code inline, so the passes stay as short as before (the
# 2560x1440 genlock needs passes under 250 us; see the script). Not listed: gl_on_output and the other parts of the
# genlock that only run once per output frame; with the flash nearly full (MS2131) their size counts more.
OUTLINE_KEEP = aclk_t0_isr video_genlock_poll gl_time gl_avi_event gl_arm par_poll par_sample par_wait rd_poll rd_base_clock rd_long_line rd_restore \
            video_watchdog_poll video_stats_poll \
            hdmirx_poll hdmirx_poll_framerate hdmirx_get_frame_ticks audio_watchdog_poll audio_poll_rate \
            usb_hid_poll handle_dwc3_event uvc_poll nosig_poll uvc_stream_on_xfer_complete \
            dwc3_uframe dwc3_reg_read dwc3_reg_write dwc3_mem_read32 dwc3_mem_write32 \
            dwc_hdmi_read32 dwc_hdmi_write32 dwc_hdmi_mod32 \
            hdmirx_get_input_size hdmirx_get_pixclk_raw hdmirx_dc_to_px hdmirx_clk_band hdmirx_clk_moved \
            hdmirx_hpd_poll hdmirx_read_frame_ticks u32_abs_diff write_u16le \
            video_pkt_progress jpeg_read_frame_size hdmitx_poll hdmitx_has_monitor
RELS = $(patsubst src/%.c,$(B)/%.rel,$(SRCS))

all: $(B)/open_ms2130.bin

$(B):
	mkdir -p $(B)

# Git build ID (HID status page 11); only rewritten when it changes
$(B)/fw_version.h: FORCE | $(B)
	$(PYTHON) tools/gen_version.py $@

$(B)/usb_hid.rel: $(B)/fw_version.h

.DELETE_ON_ERROR:
$(B)/%.rel: src/%.c Makefile tools/outline.py $(wildcard src/*.h) | $(B)
	$(SDCC) $(CFLAGS) $(NOOPT_$*) -S $< -o $(B)/$*.asm
	$(SDAS) -plosgffw $@ $(B)/$*.asm
	$(PYTHON) tools/outline.py $(B)/$*.asm --keep "$(OUTLINE_KEEP)"
	$(SDAS) -plosgffw $@ $(B)/$*.asm

$(B)/open_ms2130.ihx: $(RELS)
	$(SDCC) $(LDFLAGS) $(RELS) -o $@

$(B)/open_ms2130.bin: $(B)/open_ms2130.ihx tools/pack_fw.py
ifeq ($(BOARD),ms2130s)
	@test -n "$(MS2130S_TEMPLATE)" || { echo "Set MS2130S_TEMPLATE to a verified stock backup"; exit 1; }
	$(PYTHON) tools/pack_fw.py --ms2130s-template "$(MS2130S_TEMPLATE)" $< $@
else
	$(PYTHON) tools/pack_fw.py $< $@
endif
	$(PYTHON) tools/pack_fw.py $(VERIFY) $@

verify: $(B)/open_ms2130.bin
	$(PYTHON) tools/pack_fw.py $(VERIFY) $<

ifeq ($(BOARD),ms2130s)
# Exercise the linked image without a stock header or physical hardware.
.PHONY: test-boot
test-boot: $(B)/open_ms2130.ihx
	$(PYTHON) tests/ms2130s_boot.py $(B)

# Never reuse a header from an earlier build with a different template.
$(B)/open_ms2130.bin: FORCE
flash: $(B)/open_ms2130.bin $(B)/open-ms2130-flash
	$(B)/open-ms2130-flash $<
else
flash: $(B)/open_ms2130.bin
	$(MS213X_FLASH) -w $<
endif

# Host-side telemetry CLI. Linux/macOS: needs libusb-1.0 development files. Windows: no libusb,
# it uses the Windows HID driver (hid.dll); `make ctl` in MSYS2, or cross-compile with
# `make ctl-win` (mingw-w64; or WIN_CC="zig cc -target x86_64-windows-gnu"). One static .exe.
WIN_CC ?= x86_64-w64-mingw32-gcc
ifeq ($(OS),Windows_NT)
ctl: ctl-win
WIN_CC = $(CC)
else
ctl: $(B)/open-ms2130-ctl
endif
ctl-win: $(B)/open-ms2130-ctl.exe

$(B)/open-ms2130-ctl: tools/open_ms2130_ctl.c | $(B)
	$(CC) -O2 -Wall -Wextra $< -o $@ $$(pkg-config --cflags --libs libusb-1.0)

# Our own flasher, MS2130S only for now (Linux/macOS, libusb-1.0)
flash-tool: $(B)/open-ms2130-flash
$(B)/open-ms2130-flash: tools/open_ms2130_flash.c | $(B)
	$(CC) -O2 -Wall -Wextra $< -o $@ $$(pkg-config --cflags --libs libusb-1.0)

$(B)/open-ms2130-ctl.exe: tools/open_ms2130_ctl.c | $(B)
	$(WIN_CC) -O2 -Wall -Wextra -static $< -o $@ -lsetupapi -lhid

# The CLI's Windows HID transport against a simulated stick with another program on the
# interface (built for Windows, run under Wine; natively in MSYS2 with WINE=)
WINE ?= wine
ctl-win-test: tests/ctl_win_test.c tools/open_ms2130_ctl.c | $(B)
	$(WIN_CC) -O1 -Wall -Wextra -static tests/ctl_win_test.c -o $(B)/ctl_win_test.exe -lsetupapi -lhid
	$(WINE) $(B)/ctl_win_test.exe

# Host-side test of the HDMI OUT hot-plug / EDID code with simulated registers
TEST_CC = $(CC) -O1 -g -Wall -Wextra -fsanitize=undefined -fsanitize-trap=all -D_FORTIFY_SOURCE=2 -D__xdata= -D__code= '-D__interrupt(n)=' -D__naked= -DBOARD_MS2131 -Isrc
test: $(wildcard tests/*_test.c) tests/nosig_check.py tests/test_ms2130s.py tools/nosig_jpeg.py $(wildcard src/*.c) $(wildcard src/*.h) | $(B)
	$(PYTHON) -m unittest discover -s tests -p 'test_*.py'
	$(TEST_CC) tests/hdmitx_test.c -o $(B)/hdmitx_test
	$(TEST_CC) tests/codec_test.c -o $(B)/codec_test
	$(TEST_CC) -UBOARD_MS2131 -DBOARD_MS2130S tests/flash_update_test.c -o $(B)/flash_update_test
	$(TEST_CC) -UBOARD_MS2131 -DBOARD_MS2130S -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment tests/hdmirx_s_test.c -o $(B)/hdmirx_s_test
	$(TEST_CC) -UBOARD_MS2131 -DBOARD_MS2130S -Wno-int-to-pointer-cast -Wno-unknown-pragmas tests/video_s_test.c -o $(B)/video_s_test
	$(TEST_CC) -UBOARD_MS2131 -DBOARD_MS2130S -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment,shift tests/audio_s_test.c -o $(B)/audio_s_test
	$(TEST_CC) -Wno-unknown-pragmas -fno-sanitize=alignment tests/nosig_test.c -o $(B)/nosig_test
	$(B)/hdmitx_test
	$(B)/codec_test
	$(B)/flash_update_test
	$(B)/hdmirx_s_test
	$(B)/video_s_test
	$(B)/audio_s_test
	mkdir -p $(B)/nosig_frames
	$(B)/nosig_test $(B)/nosig_frames
	$(PYTHON) tests/nosig_check.py $(B)/nosig_frames
	$(TEST_CC) -UBOARD_MS2131 -DBOARD_MS2130S -Wno-unknown-pragmas -fno-sanitize=alignment tests/nosig_test.c -o $(B)/nosig_s_test
	$(B)/nosig_s_test $(B)/nosig_frames
	$(PYTHON) tests/nosig_check.py $(B)/nosig_frames ms2130s

# Leave local research, backups and release artifacts alone.
GENERATED = *.rel *.asm *.lst *.rst *.sym open_ms2130.ihx open_ms2130.lk open_ms2130.map \
            open_ms2130.mem open_ms2130.bin fw_version.h open-ms2130-ctl open-ms2130-ctl.exe \
            ctl_win_test.exe hdmitx_test codec_test flash_update_test hdmirx_s_test video_s_test audio_s_test nosig_test nosig_s_test nosig_frames/* \
            open-ms2130-flash
clean:
	rm -f $(foreach dir,build build-ms2131 build-ms2130s,$(addprefix $(dir)/,$(GENERATED)))

.PHONY: all verify flash flash-tool ctl ctl-win ctl-win-test test clean FORCE
FORCE:
