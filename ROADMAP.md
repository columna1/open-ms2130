# open-ms2130 Roadmap & TODO

Planned features, compatibility work, and improvements over stock MS2130 firmware. Contributions and hardware test reports are welcome!


## Compatibility & Core Parity
- [x] **USB 3.0 UVC 1.10 (`1080p60` / `720p120` / `720p60` YUY2) + UAC 1.0 (48 kHz Stereo Audio)**
  - Hardware-accelerated video (`0xF12x`) and audio (`0xF10x`) DMA streaming at 0% 8051 CPU usage, with automatic pre/post scaling and HDMI ACR sample-rate detection into the hardware ASRC.
- [x] **Clean HDMI Hot-Unplug / Replug Recovery**
  - Debounced 5V + TMDS lock detection, video-to-USB bridge stall watchdog, and clean audio mute/unmute across unplug/replug cycles.
- [x] **UVC 1.10 Processing Unit Controls (Brightness, Contrast, Hue, Saturation)**
  - Standard UVC Processing Unit (Unit ID 3) backed by hardware BCSH (`0xF6C0`–`0xF6C3`), with per-stage auto-bypass (`0xF6BE`/`0xF6BF`) that keeps bit-exact full-range passthrough whenever controls are at neutral default.
- [x] **HDMI AVI InfoFrame & Auto Color-Space Conversion (CSC)**
  - Parses HDMI RX AVI InfoFrame packets (`0xE3A0`/`0xE3A4`, with DVI fallback to RGB) to detect RGB vs YCbCr 4:4:4 / 4:2:2 / 4:2:0 and automatically configures the MS2130 input CSC (`0xF038`/`0xF039`) live on lock and mode changes.
- [x] **Wider Input Resolutions & EDID Modes**
  - Expanded EDID (validated with `edid-decode`) & `hdmirx_get_input_size()` to support PC/BIOS/retro modes (`640×480`, `480p`, `576p`, `800×600`, `1024×768`, `1280×800`, `1280×1024`, `1440×900`, `1600×900`), **1440p60 (`2560×1440@60`)**, and **4K30 (`3840×2160@30`)** with multi-band TMDS PHY PLL locking (`0xFC05`/`0xFC08`), `0xF038` bit 5 wide-input mode + `mem_w <= in_w / 2` SDRAM bandwidth cap, and multi-ratio pre-scaler filters (`0xF601`/`0xF609`).
- [ ] **Windows & macOS Descriptor Verification**
  - Audit and test UVC 1.10 / UAC 1.0 descriptors against Windows (`usbvideo.sys` / `usbaudio.sys`) and macOS CoreMediaIO for plug-and-play cross-platform compatibility.
- [x] **USB 2.0 High-Speed Usability & Hardware MJPEG**
  - Enabled the MS2130's built-in hardware baseline YUV 4:2:2 MJPEG encoder (`0xF800`–`0xF827`, `0xF04C` bit 1) with ITU-T T.81 Q=75 quantization tables and VPLL `2 × pixel_clk` locking (`320 / 160 / 80 MHz`), exposing `1920×1080`, `1280×720`, `1024×768`, and `640×480` MJPEG (at ~12–15 MB/s for 1080p60 — well within USB 2.0 High-Speed bandwidth) alongside native 4:3 YUY2 modes.
- [ ] **RGB Quantization Range (Full vs Limited) Handling**
  - **Bug:** the input CSC (`video_set_input_colorspace()`) only looks at the AVI colour space (`Y1:Y0`). It ignores the AVI RGB quantization bits (`0xE3A4` `(PB >> 18) & 3`: `0` default, `1` limited, `2` full), so full-range and limited-range RGB go through the same conversion. Sources follow CTA-861 defaults: CE timings (a VIC, e.g. 1080p60) are sent as limited RGB, IT timings (PC modes such as 1024×768) as full RGB. One of the two is therefore converted wrongly.
  - **Seen:** a Raspberry Pi 5 test chart (background `#181A20`) captured at 1024×768 (IT, full range) comes out with visibly crushed blacks (~`#080C10`) and more contrast than the same chart at 1080p60 (CE, limited). See the `docs/images/pillarbox_*.png` vs `letterbox_*.png` captures.
  - **Fix:** read the Q bits on lock and on every AVI change (as is already done for colour space), fall back to the CTA-861 default from the AVI VIC (`(PB >> 24) & 0x7F`: non-zero = limited, zero = full) when Q = 0, and program the CSC for the input range so the output stays BT.601 limited-range YCbCr. This needs the CSC coefficient / offset registers mapped (compare the stock firmware's RGB path). Also check the YCbCr `YQ` bits.
  - **Then:** the EDID presets (`open-ms2130-ctl`) and the built-in EDID can add `QS=1` in the Video Capability Data Block. Today they deliberately leave it clear, which is the only `edid-decode --check` failure left.
- [ ] **Multi-Rate Audio Verification & UAC Volume**
  - Hardware-verify 44.1 kHz, 96 kHz, and 192 kHz HDMI audio inputs through the `0xF84x` ASRC, zero audio SRAM cleanly on HDMI unlock, and optionally add UAC 1.0 Volume control.
- [ ] **MS2130S / MS2131 / MS2131S Support**
  - Map and support HDMI loop-through and GPIO differences across the wider MS213x stick family.


## Improvements Over Stock Firmware
- [x] **Native Low-Latency Tuning Out of the Box**
  - Single-buffer SDRAM FRC mode (~17 ms latency saved), sharpening & range-lift bypass, and line-rate matched 60.01 Hz output timing (~34 ms end-to-end latency).
- [x] **Firmware-Rendered Animated `NO SIGNAL` Screen**
  - Pre-rendered DWC3 SRAM `NO SIGNAL` screen with a subtle animated status indicator when HDMI is disconnected, switching cleanly to/from live HDMI hardware DMA on exact frame boundaries.
- [x] **Exact Input-to-Output Frame Rate Matching (Zero Cadence Judder)**
  - Reads the exact VSYNC-to-VSYNC HDMI input period (`0xE160`, 24 MHz ticks) and runs a fast single-division incremental 2D `(htot, vtot, 0xF006)` search to lock output cadence within ~1–20 ppm across 23.976/24/29.97/30/40/50/59.94/60/119.88/120 Hz (including 2:1 / 1:2 harmonics).
- [ ] **Idle Power & Thermal Reduction**
  - MS2130 sticks run hot even when idle. Gate off unused video clocks, SDRAM, and HDMI analog PHY (`0xFC01`) when no UVC/UAC stream is active, waking cleanly on stream start.
- [x] **Aspect-Ratio-Preserving 4:3 Pillarbox Mode**
  - Hardware pillarboxing/letterboxing via centered active windows (`0xF62E`/`0xF646` inside full `0xF63A` UVC frame) so 4:3, 5:4, and 16:10 inputs (`640×480`, `800×600`, `1024×768`, `1280×800`, `1280×1024`, `1440×900`) preserve exact square pixels without stretching, plus a live UVC `Backlight Compensation` toggle (`0` = Stretch, `1` = Pillarbox/Letterbox) and native 4:3 UVC modes (`1024×768@60/30` and `640×480@60/30`).
- [ ] **Smart Diagnostic Status Screens (`OUT OF RANGE` / `HDCP`)**
  - Extend the DWC3 SRAM status renderer beyond `NO SIGNAL` to detect and clearly display `OUT OF RANGE` or `HDCP BLOCKED` instead of a confusing black screen.
- [x] **Live EDID Upload & Preset Switching over HID (No Reflashing)**
  - Add a vendor HID command to write a custom 256-byte EDID into `0xF900`–`0xF9FF` and toggle HPD on the fly.
  - Done: HID op `0xA3` stages 256 bytes, applies them (header and extension count checked, checksums recomputed), and holds HPD low for ~600 ms without blocking, so the source re-reads the EDID. `--save` keeps it in its own flash sector at `0x11000`, which is loaded at boot. `open-ms2130-ctl edid [info|get|set PRESET|FILE [--save]|default [--save]|presets|export]`, with presets generated host-side (`1080p`, `1080p60`, `720p120`, `4x3`, all `edid-decode`-checked). Status protocol 6 (page 4 `d5`). Verified with a Raspberry Pi 5 source: it renegotiated to each preset's mode (1024×768@60, 1080p60, 720p120) with no replug, 4 switches during 1080p YUY2 + UAC capture gave 1200/1200 full frames (max delta 17.4 ms), the saved EDID was applied at boot after a replug, and `edid default --save` / `settings reset` cleared it. The firmware rejected a bad header and an extension count of 2 without applying or saving. Still to do: a UVC Extension Unit path (for Windows tools), and a "clone my monitor" helper.
- [x] **Live Low-Latency vs Tear-Free Mode Toggle**
  - Keep single-buffer low-latency (~34 ms) as the default within llmon, with a runtime toggle (HID / UVC Extension Unit) to switch to double-buffer FRC for guaranteed tear-free recording, have the default as double-buffer elsewhere unless set long term with the below feature.
  - Done: the firmware boots tear-free (stock Buffer 1 = `0x100000..0x1FFFFF`). HID op `0xA2` key 1 switches it live, and status page 4 `d3` reports the mode. `open-ms2130-ctl latency low|tearfree`. llmon selects low-latency on connect, toggles with `L` and restores the previous mode on exit, and its title bar shows `LOW LATENCY` / `TEAR-FREE`. Verified with 12 live switches during 1080p60 YUY2 (600/600 full frames, max frame delta 16.8 ms) and 10 during MJPEG with UAC recording (no frame or audio dropouts). Still to do: the UVC Extension Unit path (see below). Persistent default: `open-ms2130-ctl latency low|tearfree --save` (see Persistent Settings).
- [x] **Persistent Settings in Unused SPI Flash**
  - Store user preferences (default latency mode, custom EDID, BCSH defaults) in a dedicated high SPI flash sector so settings persist across unplugs without recompiling.
  - Done: a 4 KB sector at `0x10000` holds an append-only log of CRC-16 records with 12 one-byte fields (`0xFF` = unset; 2 used, 10 reserved), loaded at boot by `settings_init()`. HID `0xA2` keys `0x81`/`0x82` save the latency and pillarbox boot defaults, `0xFE` clears them, and status page 12 reports the store (protocol 5). `open-ms2130-ctl latency|pillarbox … --save` and `settings [reset]`. HID `0xFE` (`ms213x_flash -w`) now erases only the 64 KB image block, so settings survive reflashing. UVC Backlight Compensation `GET_DEF` reports the saved pillarbox default. Verified on the Zbit 1 MB part: save, apply at boot (pillarbox off after a replug), survive an `ms213x_flash -w` reflash, and reset. Still to do: BCSH defaults and the custom EDID (which needs its own 256-byte area, with the Live EDID item).
- [x] **Live HDMI Signal Telemetry & Companion CLI (`open-ms2130-ctl`)**
  - Read-only HID status op `0xA1` exposes HDMI lock/+5V/TMDS clock, input resolution, exact refresh rate (`0xE160`), AVI color space, detected audio sample rate, committed UVC mode, USB link speed, and flash UID; `tools/open_ms2130_ctl.c` (`make ctl`) prints it as text, JSON, or a live `watch` view, including live USB bandwidth (exact YUY2 rate, measured MJPEG frame sizes from the encoder's `0xF829` counter, and link utilization). EDID switching and configuration commands will land in the same CLI with the items below.
- [x] **Unique USB Serial Numbers from SPI Flash UID (Multi-Card Support)**
  - Read the SPI NOR flash factory Unique ID (`0x4B 00 00 00`, 128-bit on the Zbit parts these sticks ship with) at boot to populate the USB serial string descriptor (32 hex chars; falls back to `00000001` if the part has no UID), so plugging in multiple MS2130 sticks gives each card a distinct persistent ID for OBS and Linux `udev` rules.
- [ ] **Built-In Hardware Test-Pattern Generator Mode**
  - Expose the MS2130's hardware test patterns (`0xF6EA`: color bars, grayscale ramp, solid black) via HID to turn any stick into an instant 1080p60/720p120 calibration source.
- [ ] **Integer Scaling & Center-Crop Presets**
  - Use the hardware pre/post scalers and active windows to offer crisp integer scaling or border-crop presets for letterboxed retro/handheld sources.
- [ ] **Soft Reboot / USB Re-Enumeration over HID**
  - A HID command that soft-disconnects (`DCTL` Run/Stop = 0) and restarts the firmware, or drops into the mask ROM loader, so a flash → test cycle no longer needs a physical replug. Needs research into how the mask ROM reloads code RAM from SPI.
  - **Research so far (2026-12, no reset mechanism found):**
    - *Stock firmware* (`25ce_b559` / `25f7_08bc`, Ghidra + linear disassembly): it never reboots the chip. The vendor HID dispatch (Keil `?C?CCASE` table at code `0x209E` in `b559`) has ops `A6 B5–BA C5 C6 D5 D6 E5 E6 F5–F8 FB FE`; none is a reset (`B7–BA`/`D5`/`D6` are 32-bit bus accessors that set SFR `0x8E |= 0x07` (MOVX stretch, CKCON-like) around the access, `FB`/`FE` are flash ops). There is no `LJMP 0000`, no `SJMP $` watchdog wait, and no watchdog SFR (`0xBC–0xBF = FF C9 91 FE` is Timer1 setup followed by `TR1`/`ET1`). The vendor SFR read/write ops expose `80 88 89 8E 90 98 99 A0 A1 A2 AA B0 B1 B2 BA BC–BF C7–CA` only.
    - *Code RAM is not reachable from XDATA*: live `0xDC` CODE reads vs `0xB5` XDATA reads show no aliasing (XDATA `0x0000–0x7FFF` is separate RAM; CODE above the image end is uninitialized SRAM). So the firmware cannot simply re-read SPI into code memory and jump to `0x0000` unless a code-RAM write-enable bit exists.
    - *Mask ROM is not visible* anywhere in CODE space after boot (`CODE 0xF000–0xFFFF` = random power-on SRAM), so it can't be re-entered with a jump either; it presumably needs a remap/CPU-reset bit we haven't found.
    - *BertoldVdb/ms-tools* documents no reset for MS2106/2107/2109/2130 (its MS2109 "reload" is an `LJMP` into ROM code, which the MS2130 doesn't keep mapped).
  - **Next steps if picked up again:** add a firmware op that writes arbitrary SFRs (the current `0xC6` whitelists only `A0 B0 C7 C8 CA`) and probe candidates with the user at the stick, expecting a replug per failed guess (avoid the SPI SFRs `C7–CA`/`P2.2` so flash can't be harmed): unexplained system registers `0xF001`, `0xF002`, `0xF009`, `0xF01D–0xF025`, `0xF029`, `0xF040–0xF04B`, `0xF0C0–0xF0C9`, unexplained SFRs `A1 A2 AA B1 B2 BA`, and `PCON` (`0x87`) bits. A fallback that needs no research: a warm restart (`DCTL.RS = 0`, reset SP, `LJMP 0000`) re-enumerates without a replug but re-runs the *old* code RAM image, so it helps recover a wedged stick but not the flash → test loop.
  - Tooling: `ms2130_reg codedump <addr> <len> <out.bin>` (llmon) saves live CODE memory; Ghidra headless works on the raw code image (`-loader BinaryLoader -processor 8051:BE:16:default`, strip the 0x30-byte header and seed functions at the `LCALL`/`LJMP` targets, since the `CCASE` jump tables hide most entry points).
- [x] **Firmware Build ID in Telemetry**
  - `tools/gen_version.py` embeds the git commit (8 hex digits), commit count and dirty flag (`build/fw_version.h`). Status page 11 and page 4 `d4` report them. `open-ms2130-ctl version` prints them, and `ms2130_reg vidstat <build>` warns when the build dir doesn't match the flashed image, so it no longer reads wrong symbol addresses without saying so.
- [ ] **UVC Extension Unit Mirror of Telemetry & Settings**
  - Expose the `0xA1` status pages (and later the latency-mode / EDID preset switches) as a UVC Extension Unit, so `v4l2-ctl`/`uvcdynctrl`, OBS plugins, and Windows apps can read them through the video driver without claiming the HID interface.
- [ ] **Viewer On-Screen Signal Info (llmon)**
  - Show the telemetry (input mode, refresh rate, colour space, audio rate, NO SIGNAL reason) as a toggleable overlay in the low-latency viewer.
- [ ] **GitHub Actions CI**
  - Automated SDCC build and `tools/pack_fw.py --verify` check on every push and pull request.
