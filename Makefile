# SPDX-License-Identifier: MIT
SDCC ?= sdcc
SDAS ?= sdas8051
PYTHON ?= python3
# An SDCC from tools/get_sdcc.sh goes first, with its assembler and simulator. `make SDCC_DIR=` uses the one from PATH.
SDCC_DIR ?= $(wildcard toolchain/sdcc-4.6.0)
ifneq ($(SDCC_DIR),)
$(if $(wildcard $(SDCC_DIR)/bin/sdcc),,$(error No bin/sdcc in SDCC_DIR=$(SDCC_DIR)))
export PATH := $(abspath $(SDCC_DIR))/bin:$(PATH)
endif
# The flasher for `make flash`; add its options here, e.g. FLASH_ARGS='-s SERIAL'
FLASH_ARGS ?=

# make BOARD=ms2131: build for the MS2131 (own directory, so both can be built side by side)
BOARD ?= ms2130
VERIFY = --verify
ifeq ($(BOARD),ms2131)
B = build-ms2131
BOARD_FLAGS = -DBOARD_MS2131
else ifeq ($(BOARD),ms2130s)
# S_TEMPLATE: the variable that may name a stock backup to take the image header from (docs/MS2130S.md)
B = build-ms2130s
BOARD_FLAGS = -DBOARD_MS2130S
VERIFY = --verify-ms2130s
S_TEMPLATE = MS2130S_TEMPLATE
else ifeq ($(BOARD),ms2131s)
# The MS2130S firmware with its own product ID, plus HDMI OUT and the 3.5 mm jacks (src/board.h)
B = build-ms2131s
BOARD_FLAGS = -DBOARD_MS2130S -DBOARD_MS2131S
VERIFY = --verify-ms2130s
S_TEMPLATE = MS2131S_TEMPLATE
else ifeq ($(BOARD),ms2130)
B = build
else
$(error Unsupported BOARD=$(BOARD). Choose ms2130, ms2131, ms2130s or ms2131s)
endif

# A release build (make release), in a folder of its own, e.g. build-release. RELEASE only switches the trial boot (src/board.h)
ifeq ($(RELEASE),1)
override B := $(B)-release
BOARD_FLAGS += -DRELEASE
endif

CFLAGS = -mmcs51 --model-large --opt-code-size --std-c99 -Isrc -I$(B) $(BOARD_FLAGS)
# Above 0x1FC0: the restart note (src/restart.h) and the S boards' watchdog record (src/watchdog.h)
LDFLAGS = -mmcs51 --model-large --code-loc 0x0000 --code-size 0xFC00 --xram-loc 0x1000 --xram-size 0xFC0

# The first file decides the order of the segments: one with its code in CSEG, or the constants end up behind RLDGAP
SRCS = src/spi_flash.c src/main.c src/hw.c src/dwc3.c src/uvc.c src/video_common.c src/video.c src/video_clock.c src/video_want.c src/video_timing.c src/genlock.c src/audio.c src/audio_clock.c src/nosig.c src/hdmirx.c src/settings.c src/edid.c src/usb_hid.c src/hid_cmd.c
ifeq ($(BOARD),ms2131)
SRCS += src/hdmitx.c src/codec.c
endif
ifeq ($(BOARD),ms2130)
SRCS += src/cpu_clock.c
endif
ifdef S_TEMPLATE
# The MS2131S also has the outputs.
ifeq ($(BOARD),ms2131s)
SRCS += src/hdmitx.c src/codec.c
endif
# Its own video driver instead of these. It enters its ROM loader with a reset (src/restart_rom.c), so no reload.c
SRCS := $(filter-out src/video.c src/video_clock.c src/video_want.c src/video_timing.c src/genlock.c,$(SRCS)) src/video_s.c src/flash_update.c src/flash_image.c src/restart.c src/restart_rom.c
# That reset must be at an address where it was seen to work (src/restart_rom.c). The image has a fixed size, so this
# makes it no longer, but the firmware must end below. `make verify` checks the bytes there.
LDFLAGS += -Wl-bRSTROM=0xF800
PACK_CHECK = --pin F800=C2AFE4F5D075810790000075FA0075FE0180FE
else
# Restart through the mask ROM's flash loader (src/reload.h), on both boards: two short pieces of code at
# fixed addresses, which line up with the ROM's code. The image reaches up to the second one, so it is at least
# 0xF6EB bytes of code whatever the firmware's own size; the bytes in between stay 0xFF, which the flash tool does
# not write.
# PACK_CHECK: `make verify` fails when the bytes are not there, or when the firmware has grown into them.
SRCS += src/reload.c src/reload_catch.c src/handover.c src/restart.c
LDFLAGS += -Wl-bRLDSW=0xF20B -Wl-bRLDCATCH=0xF6E3
# hw.c, main.c and video_want.c go between the two pieces (RLDGAP, 1,203 B from 0xF230 on): they are there on every board, and the MS2131
# needs the room below.
LDFLAGS += -Wl-bRLDGAP=0xF230
SEG_hw = --codeseg RLDGAP
SEG_main = --codeseg RLDGAP
SEG_video_want = --codeseg RLDGAP
PACK_CHECK = --pin F20B=F000000000000080FE --pin F6E3=90FFFF7401F080FE
ifeq ($(BOARD),ms2131)
# The MS2131 has the largest firmware: edid.c goes behind the second piece (RLDEND). At most up to 0xFBCC, so that the
# image ends before the flash page with the card's serial number (0xFC40).
# `make verify` prints what is left there: when edid.c grows too large, put a smaller file there instead.
LDFLAGS += -Wl-bRLDEND=0xF6EB
SEG_edid = --codeseg RLDEND
PACK_CHECK += --max-code-len FBCC
else
PACK_CHECK += --code-len F6EB
endif
endif
ifneq ($(RELEASE),1)
SRCS += src/trial_boot.c
ifndef S_TEMPLATE
SRCS += src/flash_image.c    # the S boards' update needs it in a release, too
endif
endif
# The flash is nearly full, so each file gets the optimizations that make it smallest, as far as the
# direct-addressed internal RAM allows: SDCC's spill locations (sloc) for gcse / loop invariants go in DSEG
# (0x08..0x7F, ~110 B left after bits/overlay), which the linker must fit. Picked by trying all combinations
# of --noinvariant, --noinduction and --nogcse per file; functions that would need too much RAM have a "#pragma nogcse".
# Exception: --noinduction would save 80 B in spi_flash, but every byte read or written takes over 20 % longer with it.
# Check: the link (DSEG must fit) and tools/stack_depth.py vs. the stack space in build/open_ms2130.mem.
NOOPT_audio_clock  = --noinvariant --nogcse
NOOPT_codec        = --noinvariant
NOOPT_dwc3         = --noinvariant --nogcse
NOOPT_edid         = --noinvariant --nogcse
NOOPT_hdmitx       = --noinvariant
NOOPT_nosig        = --noinvariant
NOOPT_spi_flash    = --noinvariant
NOOPT_usb_hid      = --noinvariant --noinduction
NOOPT_uvc          = --noinvariant --nogcse
NOOPT_video        = --noinvariant
NOOPT_video_clock  = --noinvariant
NOOPT_video_s      = --noinvariant --nogcse
NOOPT_video_timing = --noinvariant --noinduction --nogcse

# Functions that run on every main-loop pass while streaming and the register accessors they call: tools/outline.py
# leaves their code inline, so the passes stay short (the 2560x1440 genlock needs passes under 250 us; see the
# script). Not listed: gl_on_output and the other parts of the genlock that only run once per output frame, and the
# statistics and frame rate parts of the 10 Hz poll.
# audio_poll to edge_far: every pass with sound. With shared code edge_poll took 4,520 cycles (3,200 without), and with
# status reads next to a sound recording tearfree took the host for too slow and tore now and then.
# The line with spi_xfer: the loops that run for every byte of a firmware update.
OUTLINE_KEEP = main led_poll reg_wait aclk_write aclk_t0_isr evt_waiting evt_next video_genlock_poll gl_time gl_avi_event gl_arm par_poll par_sample par_wait rd_poll rd_hold rd_base_clock rd_long_line rd_restore \
            video_watchdog_poll \
            hdmirx_poll hdmirx_watch hdmirx_input_wrong hdmirx_timing_ready hdmirx_read_avi hdmirx_is_dvi hdmirx_muted audio_watchdog_poll audio_poll_rate \
            audio_poll pkt_start edge_poll edge_step edge_far \
            usb_hid_poll handle_dwc3_event uvc_poll nosig_poll uvc_stream_on_xfer_complete \
            dwc3_uframe dwc3_reg_read dwc3_reg_write dwc3_mem_read32 dwc3_mem_write32 \
            spi_xfer spi_read_end spi_flash_write_page dwc3_mem_read_bytes ep0_put ep0_flush \
            dwc_hdmi_read32 dwc_hdmi_write32 dwc_hdmi_mod32 \
            hdmirx_get_pixclk_raw video_pkt_progress hdmitx_poll hdmitx_has_monitor \
            reload_switch reload_go reload_catch handover_isr flash_trial_poll restart_go
ifdef S_TEMPLATE
# Every pass or every byte; wd_restart and restart_go_rom move the stack, so they can't call anything (nor can restart_go)
OUTLINE_KEEP += wd_restart restart_go_rom audio_stall_poll uvc_stall_poll \
            spi_queue_wait spi_flash_read_page_fast spi_flash_write_page_fast dwc3_mem_read_page dwc3_mem_write_page
endif
RELS = $(patsubst src/%.c,$(B)/%.rel,$(SRCS))

all: $(B)/open_ms2130.bin

$(B) $(B)/raw $(B)/long:
	mkdir -p $@

# Git build ID (HID status page 11); only rewritten when it changes
$(B)/fw_version.h: FORCE | $(B)
	$(PYTHON) tools/gen_version.py $@

$(B)/raw/hid_cmd.rel: $(B)/fw_version.h

.DELETE_ON_ERROR:
# C -> $(B)/raw/*.asm, then tools/outline.py makes all of them smaller together -> $(B)/long/*.asm. The link of these tells
# tools/short_calls.py the addresses, with which it makes the calls shorter -> $(B)/*.asm
RAW = $(patsubst src/%.c,$(B)/raw/%.rel,$(SRCS))
LONG = $(patsubst src/%.c,$(B)/long/%.rel,$(SRCS))
$(B)/raw/%.rel: src/%.c Makefile $(wildcard src/*.h) | $(B)/raw
	$(SDCC) $(CFLAGS) $(NOOPT_$*) $(SEG_$*) -S $< -o $(B)/raw/$*.asm
	$(SDAS) -plosgffw $@ $(B)/raw/$*.asm

$(B)/outline.stamp: $(RAW) tools/outline.py | $(B)/long
	$(PYTHON) tools/outline.py --out $(B)/long --keep "$(OUTLINE_KEEP)" $(RAW:.rel=.asm)
	touch $@

$(B)/long/%.rel: $(B)/outline.stamp
	$(SDAS) -plosgffw $@ $(B)/long/$*.asm

$(B)/long/open_ms2130.ihx: $(LONG)
	$(SDCC) $(LDFLAGS) $(LONG) -o $@

$(B)/short.stamp: $(B)/long/open_ms2130.ihx tools/short_calls.py tools/outline.py
	$(PYTHON) tools/short_calls.py --out $(B) --map $(B)/long/open_ms2130.map $(LONG:.rel=.asm)
	touch $@

$(B)/%.rel: $(B)/short.stamp
	$(SDAS) -plosgffw $@ $(B)/$*.asm

$(B)/open_ms2130.ihx: $(RELS)
	$(SDCC) $(LDFLAGS) $(RELS) -o $@
	$(PYTHON) tools/short_calls.py --check $(RELS:.rel=.rst)

$(B)/open_ms2130.bin: $(B)/open_ms2130.ihx tools/pack_fw.py
ifdef S_TEMPLATE
	$(PYTHON) tools/pack_fw.py $(if $($(S_TEMPLATE)),--ms2130s-template "$($(S_TEMPLATE))",--ms2130s) $< $@
else
	$(PYTHON) tools/pack_fw.py $< $@
endif
	$(PYTHON) tools/pack_fw.py $(VERIFY) $(PACK_CHECK) $@

verify: $(B)/open_ms2130.bin
	$(PYTHON) tools/pack_fw.py $(VERIFY) $(PACK_CHECK) $<

# The images of a release, for all boards. To test them: make RELEASE=1 BOARD=... test-boot, or flash
BOARDS = ms2130 ms2131 ms2130s ms2131s
.PHONY: release $(BOARDS:%=release-%)
release: $(BOARDS:%=release-%)
$(BOARDS:%=release-%): release-%:
	$(MAKE) RELEASE=1 BOARD=$* verify

# Exercise the linked program without physical hardware.
.PHONY: test-boot
test-boot: $(B)/open_ms2130.ihx
	$(PYTHON) tests/$(if $(S_TEMPLATE),ms2130s,ms2130)_boot.py $(B) $(BOARD)

ifdef S_TEMPLATE
# Never reuse a header from an earlier build with a different template.
$(B)/open_ms2130.bin: FORCE
endif

# Our own flasher. Linux/macOS: libusb-1.0. Windows: no libusb, it uses the Windows HID driver
# like open-ms2130-ctl below, and so only the slow HID protocol; `make flash-tool` in MSYS2, or
# cross-compile with `make flash-tool-win` (WIN_CC as for ctl-win). One static .exe.
WIN_CC ?= x86_64-w64-mingw32-gcc
ifeq ($(OS),Windows_NT)
FLASH_TOOL = $(B)/open-ms2130-flash.exe
else
FLASH_TOOL = $(B)/open-ms2130-flash
endif
flash-tool: $(FLASH_TOOL)
flash-tool-win: $(B)/open-ms2130-flash.exe

# Writes nothing when the card is another board than BOARD
flash: $(B)/open_ms2130.bin $(FLASH_TOOL)
	$(FLASH_TOOL) $(FLASH_ARGS) $<

$(B)/open-ms2130-flash: tools/open_ms2130_flash.c tools/host_common.h | $(B)
	$(CC) -O2 -Wall -Wextra $< -o $@ $$(pkg-config --cflags --libs libusb-1.0)

$(B)/open-ms2130-flash.exe: tools/open_ms2130_flash.c tools/host_common.h | $(B)
	$(WIN_CC) -O2 -Wall -Wextra -static $< -o $@ -lsetupapi -lhid

# For the tests that run on this machine
SANITIZE = -O1 -g -Wall -Wextra -fsanitize=undefined -fsanitize-trap=all

# Its board checks and both protocols against simulated cards, then once more built as for
# Windows: through a simulated HID class driver, with the slow protocol alone (needs the
# libusb header, no card)
flash-test: tests/flash_tool_test.c tests/test_common.h tools/open_ms2130_flash.c tools/host_common.h | $(B)
	$(CC) $(SANITIZE) tests/flash_tool_test.c -o $(B)/flash_tool_test $$(pkg-config --cflags libusb-1.0)
	$(B)/flash_tool_test
	$(CC) $(SANITIZE) -DFLASH_SIM_HIDCLASS tests/flash_tool_test.c -o $(B)/flash_tool_hid_test $$(pkg-config --cflags libusb-1.0)
	$(B)/flash_tool_hid_test

# The libusb build's choice of a card, against a simulated list of USB devices
flash-test: flash-select-test
flash-select-test: tests/flash_select_test.c tests/test_common.h tools/open_ms2130_flash.c tools/host_common.h | $(B)
	$(CC) $(SANITIZE) tests/flash_select_test.c -o $(B)/flash_select_test $$(pkg-config --cflags libusb-1.0)
	cd $(B) && ./flash_select_test

# The Windows build's choice of a card: its real _WIN32 code against a simulated Windows API
# (tests/fakewin), for the cases no test machine has, like a card Windows gets no details from.
# Not on Windows, where the real headers are in the way.
ifneq ($(OS),Windows_NT)
flash-test: flash-win-select-test
endif
flash-win-select-test: tests/flash_win_select_test.c tests/test_common.h tools/open_ms2130_flash.c tools/host_common.h $(wildcard tests/fakewin/*.h) | $(B)
	$(CC) $(SANITIZE) -Itests/fakewin tests/flash_win_select_test.c -o $(B)/flash_win_select_test
	$(B)/flash_win_select_test

# Host-side telemetry CLI. Linux/macOS: needs libusb-1.0 development files. Windows: no libusb,
# it uses the Windows HID driver (hid.dll); `make ctl` in MSYS2, or cross-compile with
# `make ctl-win` (mingw-w64; or WIN_CC="zig cc -target x86_64-windows-gnu"). One static .exe.
ifeq ($(OS),Windows_NT)
ctl: ctl-win
WIN_CC = $(CC)
else
ctl: $(B)/open-ms2130-ctl
endif
ctl-win: $(B)/open-ms2130-ctl.exe

$(B)/open-ms2130-ctl: tools/open_ms2130_ctl.c tools/host_common.h | $(B)
	$(CC) -O2 -Wall -Wextra $< -o $@ $$(pkg-config --cflags --libs libusb-1.0)

$(B)/open-ms2130-ctl.exe: tools/open_ms2130_ctl.c tools/host_common.h | $(B)
	$(WIN_CC) -O2 -Wall -Wextra -static $< -o $@ -lsetupapi -lhid

# Its command line against simulated sticks (needs the libusb header, no stick)
ctl-test: tests/ctl_test.c tests/test_common.h tools/open_ms2130_ctl.c tools/host_common.h | $(B)
	$(CC) $(SANITIZE) tests/ctl_test.c -o $(B)/ctl_test $$(pkg-config --cflags libusb-1.0)
	$(B)/ctl_test

# The CLI's Windows HID transport against a simulated stick with another program on the
# interface (built for Windows, run under Wine; natively in MSYS2 with WINE=)
WINE ?= wine
ctl-win-test: tests/ctl_win_test.c tests/test_common.h tools/open_ms2130_ctl.c tools/host_common.h | $(B)
	$(WIN_CC) -O1 -Wall -Wextra -static tests/ctl_win_test.c -o $(B)/ctl_win_test.exe -lsetupapi -lhid
	$(WINE) $(B)/ctl_win_test.exe

# Host-side test of the HDMI OUT hot-plug / EDID code with simulated registers
TEST_CC = $(CC) $(SANITIZE) -D_FORTIFY_SOURCE=2 -D__xdata= -D__code= -D__data= '-D__interrupt(n)=' -D__naked= -D__bit=_Bool -DBOARD_MS2131 -Isrc
# The same for the other boards
AS_MS2130  = -UBOARD_MS2131
AS_MS2130S = -UBOARD_MS2131 -DBOARD_MS2130S
AS_MS2131S = $(AS_MS2130S) -DBOARD_MS2131S
# For tests that only have stand-ins for what they reach: anything else that is called crashes the test
LINK_REACHED = -no-pie -Wl,--unresolved-symbols=ignore-all
test: $(wildcard tests/*_test.c tests/test_*.h) tests/nosig_check.py tests/pack_fw_test.py tools/pack_fw.py tests/test_ms2130s.py tools/nosig_jpeg.py $(wildcard src/*.c) $(wildcard src/*.h) | $(B)
	$(PYTHON) -m unittest discover -s tests -p 'test_*.py'
	$(TEST_CC) tests/hdmitx_test.c -o $(B)/hdmitx_test
	$(TEST_CC) $(AS_MS2131S) tests/hdmitx_test.c -o $(B)/hdmitx_s_test
	$(TEST_CC) tests/codec_test.c -o $(B)/codec_test
	$(TEST_CC) $(AS_MS2131S) tests/codec_test.c -o $(B)/codec_s_test
	$(TEST_CC) tests/settings_test.c -o $(B)/settings_test
	$(TEST_CC) tests/spi_flash_test.c -o $(B)/spi_flash_test
	$(TEST_CC) $(AS_MS2130S) tests/flash_update_test.c -o $(B)/flash_update_test
	$(TEST_CC) $(AS_MS2130) tests/flash_update_test.c -o $(B)/flash_trial_test
	$(TEST_CC) $(AS_MS2130S) tests/restart_test.c -o $(B)/restart_test
	$(TEST_CC) $(AS_MS2130S) -DRELEASE tests/restart_test.c -o $(B)/restart_test_release
	$(TEST_CC) $(AS_MS2130S) -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment tests/hdmirx_s_test.c -o $(B)/hdmirx_s_test
	$(TEST_CC) $(AS_MS2130S) -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment tests/video_s_test.c -o $(B)/video_s_test
	$(TEST_CC) $(AS_MS2130S) -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment,shift tests/audio_s_test.c -o $(B)/audio_s_test
	$(TEST_CC) $(AS_MS2131S) -Wno-int-to-pointer-cast -Wno-unknown-pragmas -fno-sanitize=alignment,shift tests/audio_s_test.c -o $(B)/audio_s31_test
	$(TEST_CC) -Wno-unknown-pragmas -fno-sanitize=alignment tests/nosig_test.c -o $(B)/nosig_test
	$(TEST_CC) -fno-sanitize=alignment,shift tests/audio_clock_test.c -o $(B)/audio_clock_test -lm
	$(B)/hdmitx_test
	$(B)/hdmitx_s_test
	$(B)/codec_test
	$(B)/codec_s_test
	$(B)/settings_test
	$(B)/spi_flash_test
	$(B)/flash_update_test
	$(B)/flash_trial_test
	$(B)/restart_test
	$(B)/restart_test_release
	$(B)/hdmirx_s_test
	$(TEST_CC) -Wno-unknown-pragmas -Wno-unused -Wno-int-to-pointer-cast $(LINK_REACHED) tests/hdmirx_test.c -o $(B)/hdmirx_test
	$(B)/hdmirx_test
	$(TEST_CC) $(AS_MS2130) -Wno-unknown-pragmas -Wno-unused -Wno-int-to-pointer-cast $(LINK_REACHED) tests/hdmirx_test.c -o $(B)/hdmirx_test_ms2130
	$(B)/hdmirx_test_ms2130
	$(B)/video_s_test
	$(B)/audio_s_test
	$(B)/audio_s31_test
	$(TEST_CC) -Wno-unused -fno-sanitize=alignment -fpack-struct=1 tests/uvc_test.c -o $(B)/uvc_test
	$(B)/uvc_test
	$(TEST_CC) $(AS_MS2130S) -Wno-unused -fno-sanitize=alignment -fpack-struct=1 tests/uvc_test.c -o $(B)/uvc_s_test
	$(B)/uvc_s_test
	$(B)/audio_clock_test
	$(TEST_CC) $(AS_MS2130) -fno-sanitize=alignment,shift tests/audio_clock_test.c -o $(B)/audio_clock_test_ms2130 -lm
	$(B)/audio_clock_test_ms2130
	$(TEST_CC) $(AS_MS2130) tests/settings_test.c -o $(B)/settings_test_ms2130
	$(B)/settings_test_ms2130
	mkdir -p $(B)/nosig_frames
	$(B)/nosig_test $(B)/nosig_frames
	$(PYTHON) tests/nosig_check.py $(B)/nosig_frames
	$(TEST_CC) $(AS_MS2130S) -Wno-unknown-pragmas -fno-sanitize=alignment tests/nosig_test.c -o $(B)/nosig_s_test
	$(B)/nosig_s_test $(B)/nosig_frames
	$(PYTHON) tests/nosig_check.py $(B)/nosig_frames ms2130s
	$(TEST_CC) -I$(B) -Wno-unknown-pragmas -Wno-unused -Wno-int-to-pointer-cast $(LINK_REACHED) tests/usb_hid_test.c -o $(B)/usb_hid_test
	$(B)/usb_hid_test
	$(TEST_CC) $(AS_MS2130) -I$(B) -Wno-unknown-pragmas -Wno-unused -Wno-int-to-pointer-cast $(LINK_REACHED) tests/usb_hid_test.c -o $(B)/usb_hid_test_ms2130
	$(B)/usb_hid_test_ms2130
	$(TEST_CC) $(AS_MS2130S) -I$(B) -Wno-unknown-pragmas -Wno-unused -Wno-int-to-pointer-cast -fno-sanitize=alignment $(LINK_REACHED) tests/usb_hid_s_test.c -o $(B)/usb_hid_s_test
	$(B)/usb_hid_s_test
	$(TEST_CC) $(AS_MS2130) tests/cpu_clock_test.c -o $(B)/cpu_clock_test
	$(B)/cpu_clock_test
	$(TEST_CC) tests/dwc3_test.c -o $(B)/dwc3_test
	$(B)/dwc3_test
	$(TEST_CC) $(AS_MS2130) tests/handover_test.c -o $(B)/handover_test
	$(B)/handover_test
	$(TEST_CC) tests/video_clock_test.c -o $(B)/video_clock_test
	$(B)/video_clock_test
	$(TEST_CC) $(AS_MS2130) tests/video_clock_test.c -o $(B)/video_clock_test_ms2130
	$(B)/video_clock_test_ms2130
	$(TEST_CC) -Wno-sign-compare -Wno-int-to-pointer-cast $(LINK_REACHED) tests/video_timing_test.c -o $(B)/video_timing_test
	$(B)/video_timing_test
	$(TEST_CC) -Wno-sign-compare -Wno-pointer-to-int-cast tests/genlock_test.c -o $(B)/genlock_test
	$(B)/genlock_test
	$(PYTHON) tests/pack_fw_test.py
test: $(B)/fw_version.h

# Leave local research, backups and release artifacts alone.
GENERATED = raw/* long/* outline.stamp short.stamp *.rel *.asm *.lst *.rst *.sym open_ms2130.ihx open_ms2130.lk open_ms2130.map \
            open_ms2130.mem open_ms2130.bin fw_version.h open-ms2130-ctl open-ms2130-ctl.exe \
            ctl_win_test.exe hdmitx_test hdmitx_s_test codec_test codec_s_test audio_clock_test flash_tool_test spi_flash_test flash_update_test flash_trial_test restart_test restart_test_release hdmirx_s_test hdmirx_test hdmirx_test_ms2130 video_s_test audio_s_test audio_s31_test nosig_test nosig_s_test nosig_frames/* \
            open-ms2130-flash open-ms2130-flash.exe settings_test audio_clock_test_ms2130 usb_hid_test usb_hid_test_ms2130 usb_hid_s_test uvc_test uvc_s_test \
            flash_tool_hid_test flash_select_test flash_win_select_test ctl_test \
            settings_test_ms2130 cpu_clock_test dwc3_test handover_test video_clock_test video_clock_test_ms2130 video_timing_test genlock_test
clean:
	rm -f $(foreach dir,$(foreach b,build build-ms2131 build-ms2130s build-ms2131s,$(b) $(b)-release),$(addprefix $(dir)/,$(GENERATED)))

.PHONY: all verify flash flash-tool flash-tool-win flash-test flash-select-test flash-win-select-test ctl ctl-win ctl-test ctl-win-test test clean FORCE
FORCE:
