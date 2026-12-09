# open-ms2130

Open-source 8051 C firmware and hardware register reference for MacroSilicon / UltraSemi **MS2130** USB 3.0 HDMI capture sticks, written from scratch with SDCC.

> [!WARNING]
> **Always back up your existing SPI flash before flashing:** `ms213x_flash -r backup.bin`.
> Flashing custom firmware is at your own risk. While `open-ms2130` initializes the USB HID flasher before video/HDMI so updates stay over USB 3.0, a bad or interrupted flash requires an external SPI programmer (e.g. CH341A + SOIC8 clip) to recover.

## Correct Aspect Ratio, in Hardware: Pillarbox & Letterbox
Stock MS2130 firmware stretches every HDMI input to fill whatever UVC mode the host picks, so 4:3 retro consoles, 5:4 office monitors and 16:10 laptops come out squashed and wide. `open-ms2130` uses the MS2130's own scaler to keep the input's shape. It places a centered active window inside the full UVC frame and fills the rest with black bars, so circles stay round and pixels stay square.

Real captures through the stick (Raspberry Pi 5 source, test chart):

| Stretch (stock behaviour) | `open-ms2130` (pillarbox / letterbox, default) |
| :---: | :---: |
| ![1024×768 input stretched to 1920×1080](docs/images/pillarbox_off.png) | ![1024×768 input pillarboxed in 1920×1080](docs/images/pillarbox_on.png) |
| ![1920×1080 input squashed into 1024×768](docs/images/letterbox_off.png) | ![1920×1080 input letterboxed in 1024×768](docs/images/letterbox_on.png) |

- **Works both ways:** 4:3, 5:4 and 16:10 inputs (`640×480`, `800×600`, `1024×768`, `1280×800`, `1280×1024`, `1440×900`) are pillarboxed in 16:9 output modes. 16:9 inputs are letterboxed in the 4:3 output modes (`1024×768`, `640×480`).
- **Free:** the hardware scaler does all the work, in both YUY2 and MJPEG, with no CPU cost, added latency or host-side processing. OBS, `ffplay` and video calls all get the right picture without any crop or scale filters.
- **Switch it live from any UVC app:** it's exposed as the standard *Backlight Compensation* control (`1` = keep aspect, the default; `0` = stretch), e.g. `v4l2-ctl -d /dev/video0 -c backlight_compensation=0` or the OBS device properties.
- **Choose your boot default:** `open-ms2130-ctl pillarbox off --save` makes stretch the default across replugs. `pillarbox on --save` or `settings reset` restores aspect-preserving mode.

## Hardware-Verified Capabilities
- **USB 3.0 SuperSpeed & USB 2.0 High-Speed UVC 1.10 (`345f:2130`)**: Both uncompressed **YUY2** and hardware-encoded **MJPEG** (`0xF800`–`0xF827`, baseline YUV 4:2:2, ITU-T T.81 Q=75) Bulk streaming on EP `0x83` via the MS2130 hardware video packetizer (`0xF120`–`0xF12F`) and Synopsys DWC3 circular 3-TRB DMA ring (**0% 8051 CPU usage** during live video streaming).
- **USB UAC 1.0 HDMI Audio**: 48 kHz 16-bit stereo LPCM Isochronous IN streaming on EP `0x82` (IF 2 Audio Control with Master Mute and Volume, 0 to −40 dB on a hardware gain stage; IF 3 Audio Streaming Alt 0/1) via the `0xF100`–`0xF109` hardware audio packetizer and automatic HDMI ACR (`N`/`CTS`) sample-rate detection + hardware ASRC (`0xF841`–`0xF847`), running simultaneously with 1080p60/720p120 video at **0% 8051 CPU usage**.
- **Live HDMI RX Capture & Animated `NO SIGNAL` Screen**:
  - Open-source 256-byte EDID (`640×480`, `480p`, `576p`, `800×600`, `1024×768`, `720p60/120`, `1280×800`, `1280×1024`, `1440×900`, `1600×900`, `1080p24/30/50/60`, `2560×1440@60`, `3840×2160@30`), Synopsys DWC HDMI RX + multi-band Gen3 TMDS PHY lock, live HDMI AVI InfoFrame color-space auto-CSC (`RGB` / `YCbCr 4:4:4` / `4:2:2` / `4:2:0` + DVI fallback), and clean hot-unplug/replug recovery.
  - Firmware-rendered **`NO SIGNAL`** screen with a subtle animated status indicator streamed from DWC3 SRAM whenever HDMI is disconnected, in both YUY2 and MJPEG (the MJPEG frame is a CPU-composed DC-only baseline JPEG with one restart interval per MCU row, ~17 KB at 1080p, paced to the committed frame rate). Switches seamlessly to/from live HDMI hardware DMA on exact frame boundaries.
- **Supported UVC Modes & Hardware Scaling**:
  - **YUY2**: `1920×1080` @ `60`/`50`/`30` fps (248 MB/s), `1280×720` @ `120`/`60`/`50`/`30` fps, `1024×768` @ `60`/`30` fps, and `640×480` @ `60`/`30` fps
  - **Hardware MJPEG**: `1920×1080` @ `60`/`50`/`30` fps (~12–15 MB/s — USB 2.0 High-Speed friendly), `1280×720` @ `60`/`50`/`30` fps, `1024×768` @ `60`/`30` fps, and `640×480` @ `60`/`30` fps
  - Automatic hardware pre-scaler (downscale, e.g. `4K30` / `1440p60` → `1080p`, `1080p` → `720p120`) and post-scaler (upscale, e.g. `480p` / `720p` → `1080p60`), with hardware aspect-ratio pillarboxing/letterboxing (`0xF62E`/`0xF646` inside `0xF63A`) and live stretch toggle via UVC Backlight Compensation (`0` = Stretch, `1` = Pillarbox/Letterbox).
- **UVC 1.10 Processing Unit Controls**: Live hardware Brightness (`-128..127`), Contrast (`0..255`), Saturation (`0..255`), Hue (`-128..127`), and Backlight Compensation (`0..1` = Stretch / Aspect-Ratio Pillarbox) via standard V4L2/OBS/UVC controls, with automatic per-stage BCSH bypass (`0xF6BE`/`0xF6BF`) preserving bit-exact full-range passthrough when neutral.
- **Native Low-Latency Tuning & Exact Frame-Rate Matching Out of the Box**:
  - Live-switchable SDRAM FRC buffer mode: tear-free double-buffer by default (for OBS/recording), or single-buffer low-latency (`0xF596=0x00, 0xF589=0x0F`, ~17 ms less latency, which llmon selects automatically) via HID op `0xA2` / `open-ms2130-ctl latency low|tearfree`
- **Persistent Settings**: boot defaults for the FRC latency mode and pillarbox are saved in SPI flash (`open-ms2130-ctl latency low --save`, `pillarbox off --save`, `settings [reset]`) as CRC-checked records in a 4 KB sector at `0x10000`. They survive replugs and `ms213x_flash -w` reflashes.
  - Sharpening and luma/chroma range-lift bypassed (`0xF6B0=0x00, 0xF6BE=0x11, 0xF6BF=0x11` when neutral)
  - Dynamic input-to-output frame-rate matching using `HDMI_MD_FRAME_TICKS` (`0xE160`) and an incremental 2D `(htot, vtot, 0xF006)` solver — locks within ~3–20 ppm across 23.976/24/29.97/30/40/50/59.94/60/119.88/120 Hz to eliminate cadence judder and rolling tears (~34 ms end-to-end latency in low-latency viewers)
- **Live EDID Switching, No Reflash**: `open-ms2130-ctl edid set 1080p60` swaps the EDID the source sees and pulses HPD so it renegotiates on the spot. Presets: `1080p` (cap at 1080p, no 1440p/4K30), `1080p60` (force it), `720p120`, `4x3` (retro/BIOS); you can also load any 128/256-byte `.bin`, e.g. one dumped from your monitor. `--save` keeps it across replugs and reflashes (own SPI flash sector at `0x11000`), `edid default --save` goes back to the built-in one, and `edid get` dumps the live EDID for `edid-decode`.
- **Live Signal Telemetry & Unique Serials**: Read-only HID status op (`0xA1`) with the companion `open-ms2130-ctl` CLI (`make ctl`) reporting HDMI input mode, exact refresh rate, color space, TMDS clock, audio sample rate, the committed UVC mode, FRC mode, and the firmware's git build ID while streaming. The USB serial number is the SPI flash factory 128-bit Unique ID, so multiple sticks get distinct, stable IDs.
- **Always USB-Reflashable**: Full [`ms213x_flash`](https://github.com/steve-m/ms213x_flash)-compatible HID vendor protocol on Interface 4 (`0xB5`/`0xB6`/`0xC5`/`0xC6`/`0xF7`/`0xF8`/`0xFE`), initialized before video/HDMI so firmware updates stay over USB 3.0. `0xFE` erases only the 64 KB image block (not the whole chip) when the flash has room for the settings sector.

## Supported Hardware & Current Scope
- **Tested on:** MS2130 USB 3.0 HDMI capture sticks (standard 25-series SPI NOR flash, USB 3.0 SuperSpeed & USB 2.0 High-Speed).
- **Not yet tested on:** MS2130S / MS2131 / MS2131S variants (different loop-through/GPIO wiring — back up flash first before experimenting).
- **Current scope:** Uncompressed YUY2 and hardware-encoded MJPEG output (`1920×1080`, `1280×720`, `1024×768`, `640×480`, scaling HDMI inputs from `640×480` up to `3840×2160@30`) and 48 kHz 16-bit stereo PCM audio (32 and 44.1 kHz HDMI audio is resampled to 48 kHz by the hardware ASRC at the correct pitch, but with audible-quality limits (~−35 dBc images); 88.2–192 kHz is not supported, and the EDIDs only advertise 32/44.1/48 kHz). Idle power gating is in (132 → 100 mA idle); further improvements are planned — see [ROADMAP.md](ROADMAP.md).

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
Compiles the 8051 C firmware (~23.5 KB) with `sdcc` and packs `build/open_ms2130.bin` in the MS2130 `3C C3` flash image format with verified header and code checksums (`make verify` re-checks an existing image).

Back up your existing firmware and flash over USB 3.0 using [`ms213x_flash`](https://github.com/steve-m/ms213x_flash):
```bash
ms213x_flash -r backup.bin
make flash   # or: ms213x_flash -w build/open_ms2130.bin
```
Unplug and replug the stick to boot the new firmware.

## Repository Layout
- `src/main.c` — Safe-boot initialization order and non-blocking USB + HDMI poll loop
- `src/spi_flash.c` / `.h` — Hardware SPI NOR flash controller (`SFR 0xC7`–`0xCA`, `P2.2`)
- `src/dwc3.c` / `.h` — Synopsys DWC3 USB 3.0/2.0 core driver & async `DEPENDXFER` state machine
- `src/usb_hid.c` / `.h` — USB 3.0/2.0 enumeration, EP0 control engine, HID flasher/register server
- `src/uvc.c` / `.h` — UVC 1.10 / UAC 1.0 descriptors, `VS_PROBE`/`VS_COMMIT`, live ↔ no-signal switching
- `src/video.c` / `.h` — PLL2/VPLL, SDRAM auto-calibration & single-buffer FRC, hardware scaler, timing generator, `0xF12x` packetizer
- `src/nosig.c` / `.h` — Pre-rendered DWC3 SRAM **`NO SIGNAL`** screen (YUY2 rows and composed MJPEG) with animated live indicator & clean EOF handover to hardware DMA
- `tools/nosig_jpeg.py` — Byte-exact reference model of the MJPEG `NO SIGNAL` encoder (`python3 tools/nosig_jpeg.py 1920 1080 0 out.jpg`)
- `src/audio.c` / `.h` — HDMI RX audio extraction, ACR sample-rate detection, `0xF84x` hardware ASRC & `0xF10x` Isoch IN audio packetizer
- `src/hdmirx.c` / `.h` — Built-in EDID, Synopsys DWC HDMI RX, Gen3 TMDS PHY I2C lock, hot-plug detection & live EDID reload (HPD pulse)
- `src/edid.c` / `.h` — Live EDID upload (HID `0xA3`) and the saved boot EDID in SPI flash
- `src/ms2130_regs.h` — MS2130 SFR & XDATA register definitions
- `tools/open_ms2130_ctl.c` — Host telemetry CLI (`make ctl`, libusb-1.0)
- `tools/pack_fw.py` — Packs Intel HEX into MS2130 `3C C3` flash image and verifies checksums
- `docs/registers.md` — Hardware-verified MS2130 register map and architecture notes
- `docs/DEVELOPMENT.md` — Contributor workflow: building, safe flashing, live HID register debugging, and V4L2/FFmpeg/ALSA verification recipes
- `ROADMAP.md` — Planned features, compatibility goals, and future improvements

## Disclaimer & License
`open-ms2130` is an independent open-source project and is **not affiliated with, endorsed by, or associated with MacroSilicon or UltraSemi**. USB VID:PID `345f:2130` is used strictly for compatibility with existing MS2130 hardware, OS UVC/UAC drivers, and `ms213x_flash`.

Released under the **MIT License** — see [LICENSE](LICENSE). Built with [SDCC](https://sdcc.sourceforge.net/) and tested with [`ms213x_flash`](https://github.com/steve-m/ms213x_flash).
