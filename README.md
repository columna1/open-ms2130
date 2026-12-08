# open-ms2130

100% open-source 8051 C firmware and hardware register reference for MacroSilicon / UltraSemi **MS2130** USB 3.0 HDMI capture sticks, written from scratch with SDCC.

## Hardware-Verified Capabilities
- **USB 3.0 SuperSpeed UVC 1.10 (`345f:2130`)**: Uncompressed YUY2 Bulk streaming on EP `0x83` via the MS2130 hardware video packetizer (`0xF120`–`0xF12F`) and Synopsys DWC3 circular 3-TRB DMA ring (**0% 8051 CPU usage** during streaming).
- **USB UAC 1.0 HDMI Audio**: 48 kHz 16-bit stereo LPCM Isochronous IN streaming on EP `0x82` (IF 2 Audio Control with Master Mute + IF 3 Audio Streaming Alt 0/1) via the `0xF100`–`0xF109` hardware audio packetizer and automatic HDMI ACR (`N`/`CTS`) sample-rate detection + hardware ASRC (`0xF841`–`0xF847`), running simultaneously with 1080p60/720p120 video at **0% 8051 CPU usage**.
- **Live HDMI RX Capture & Animated `NO SIGNAL` Indicator**: Open-source 256-byte EDID (`1080p60`, `720p60`, `720p120`), Synopsys DWC HDMI RX + Gen3 TMDS PHY lock with clean hot-unplug/replug recovery, and a crisp firmware-rendered **`NO SIGNAL`** screen with a live animated status bar in DWC3 SRAM whenever HDMI is disconnected (seamlessly hands over to hardware DMA on exact frame boundaries when HDMI locks).
- **Supported UVC Modes & Hardware Scaling**:
  - `1920×1080` @ `60` / `50` / `30` fps (verified `60.01 fps`, 248 MB/s, **34 ms** end-to-end latency in `llmon`)
  - `1280×720` @ `120` / `60` / `50` / `30` fps (verified `119.99 fps` & `59.99 fps`)
  - Automatic hardware pre-scaler (downscale, e.g. 1080p HDMI → 720p120 UVC) and post-scaler (upscale, e.g. 720p HDMI → 1080p60 UVC), updated live on HDMI resolution changes.
- **Native Low-Latency Tuning Out of the Box**:
  - Single-buffer SDRAM FRC mode (`0xF596=0x00, 0xF589=0x0F`, saving ~17 ms end-to-end latency)
  - Sharpening and luma/chroma range-lift bypassed (`0xF6B0=0x00, 0xF6BE=0x11, 0xF6BF=0x11`)
  - Exact 60.01 Hz / 67.51 kHz line-rate matched output timing at 1080p60
- **Always USB-Reflashable**: Full `ms213x_flash` / `ms2130_reg` HID vendor protocol on Interface 4 (`0xB5`/`0xB6`/`0xC5`/`0xC6`/`0xF7`/`0xF8`/`0xFE`), initialized before video/HDMI so firmware updates always stay over USB 3.0.

## Toolchain
Install **SDCC** (Small Device C Compiler) and Python 3:
```bash
# Arch Linux
sudo pacman -S sdcc python

# Debian / Ubuntu
sudo apt install sdcc python3
```

## Build & Flash
```bash
make
```
Compiles the 8051 C firmware (~23.5 KB) with `sdcc` and packs `build/open_ms2130.bin` in the MS2130 `3C C3` flash image format with verified header and code checksums.

Flash over USB 3.0 using [`ms213x_flash`](https://github.com/steve-m/ms213x_flash) (always back up your stock flash first with `-r backup.bin`):
```bash
ms213x_flash -w build/open_ms2130.bin
```
Unplug and replug the stick to boot the new firmware.

## Repository Layout
- `src/main.c` — Boot sequence and non-blocking USB + HDMI poll loop
- `src/spi_flash.c` / `.h` — Hardware SPI NOR flash controller (`SFR 0xC7`–`0xCA`, `P2.2`)
- `src/dwc3.c` / `.h` — Synopsys DWC3 USB 3.0 core driver & async `DEPENDXFER` state machine
- `src/usb_hid.c` / `.h` — USB 3.0/2.0 enumeration, EP0 control engine, HID flasher/register server
- `src/uvc.c` / `.h` — UVC 1.10 descriptors and `VS_PROBE`/`VS_COMMIT` negotiation
- `src/video.c` / `.h` — PLL2/VPLL, SDRAM auto-calibration & single-buffer FRC, hardware scaler, timing generator, `0xF12x` packetizer
- `src/nosig.c` / `.h` — Pre-rendered DWC3 SRAM **`NO SIGNAL`** screen with animated live indicator & clean EOF handover to hardware DMA
- `src/audio.c` / `.h` — HDMI RX audio extraction, ACR sample-rate detection, `0xF84x` hardware ASRC & `0xF10x` Isoch IN audio packetizer
- `src/hdmirx.c` / `.h` — Open-source EDID, Synopsys DWC HDMI RX, Gen3 TMDS PHY I2C lock & resolution detection
- `src/ms2130_regs.h` — MS2130 SFR & XDATA register definitions
- `tools/pack_fw.py` — Packs Intel HEX into MS2130 `3C C3` flash image and verifies checksums
- `docs/registers.md` — Hardware-verified MS2130 register map and architecture notes
