# SPDX-License-Identifier: MIT
SDCC ?= sdcc
PYTHON ?= python3
MS213X_FLASH ?= ms213x_flash

CFLAGS = -mmcs51 --model-large --opt-code-size --nolospre --noinvariant --noinduction --nogcse --std-c99 -Isrc -Ibuild
LDFLAGS = -mmcs51 --model-large --code-loc 0x0000 --code-size 0xFC00 --xram-loc 0x1000 --xram-size 0x1000

SRCS = src/main.c src/spi_flash.c src/dwc3.c src/uvc.c src/video.c src/audio.c src/nosig.c src/hdmirx.c src/settings.c src/edid.c src/usb_hid.c
RELS = $(patsubst src/%.c,build/%.rel,$(SRCS))

all: build/open_ms2130.bin

build:
	mkdir -p build

# Git build ID (HID status page 11); only rewritten when it changes
build/fw_version.h: FORCE | build
	$(PYTHON) tools/gen_version.py $@

build/usb_hid.rel: build/fw_version.h

build/%.rel: src/%.c src/ms2130_regs.h src/spi_flash.h src/dwc3.h src/uvc.h src/video.h src/audio.h src/nosig.h src/hdmirx.h src/settings.h src/edid.h src/usb_hid.h | build
	$(SDCC) $(CFLAGS) -c $< -o $@

build/open_ms2130.ihx: $(RELS)
	$(SDCC) $(LDFLAGS) $(RELS) -o $@

build/open_ms2130.bin: build/open_ms2130.ihx tools/pack_fw.py
	$(PYTHON) tools/pack_fw.py $< $@
	$(PYTHON) tools/pack_fw.py --verify $@

verify: build/open_ms2130.bin
	$(PYTHON) tools/pack_fw.py --verify $<

flash: build/open_ms2130.bin
	$(MS213X_FLASH) -w $<

# Host-side telemetry CLI (needs libusb-1.0 development files)
ctl: build/open-ms2130-ctl

build/open-ms2130-ctl: tools/open_ms2130_ctl.c | build
	$(CC) -O2 -Wall -Wextra $< -o $@ $$(pkg-config --cflags --libs libusb-1.0)

clean:
	rm -rf build

.PHONY: all verify flash ctl clean FORCE
FORCE:
