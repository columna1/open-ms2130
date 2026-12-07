# open-ms2130

Open-source 8051 firmware and register documentation for MacroSilicon / UltraSemi **MS2130** USB 3.0 HDMI capture sticks.

## Design Goals
1. **Always USB-reflashable:** Keep a minimal, rock-solid `ms213x_flash`-compatible USB HID bootloader/handler (`0xB5`/`0xB6`/`0xC5`/`0xC6`/`0xF7`/`0xF8`/`0xFE`) running first on boot, before any experimental video/HDMI/SDRAM code, so firmware iteration stays over USB without falling back to an external SPI programmer.
2. **Low latency by default:** Single-buffer SDRAM mode, tight front-porch output timing (preserving full H-back-porch for SDRAM line prefetch), and clean video pass-through (sharpening and luma/chroma range-lift disabled).
3. **Customizable modes & EDID:** Clean, declarative USB 3.0 UVC descriptors and EDID generation.

## Toolchain
The MS2130 uses an 8051 (MCS-51) MCU with 64 KB code space loaded from external SPI NOR flash.

Install **SDCC** (Small Device C Compiler):
```bash
# Arch Linux
sudo pacman -S sdcc

# Debian / Ubuntu
sudo apt install sdcc
```

## Build
```bash
make
```
This compiles the 8051 firmware with `sdcc` and packs `build/open_ms2130.bin` in the MS2130 `3C C3` flash format with verified header and code checksums.

## Safety Before First Flash
> **Do not flash Stage 0 until the `0xF8xx` USB SIE register init in `src/usb_hid.c` is verified against your stock dump!**
> If USB fails to enumerate, the device will require either the mask-ROM bootloader (`534d:2130`) or an external SOIC-8 SPI programmer to recover.

## Layout
- `src/` — SDCC 8051 C firmware (`main.c`, `ms2130_regs.h`, `spi_flash.c`, `usb_hid.c`)
- `tools/pack_fw.py` — Packs Intel HEX / raw 8051 binary into MS2130 `3C C3` flash image and verifies checksums
- `docs/registers.md` — Mapped MS2130 XDATA register reference and flash format
