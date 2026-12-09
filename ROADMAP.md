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
- [ ] **Live EDID Upload & Preset Switching over HID (No Reflashing)**
  - Add a vendor HID command to write a custom 256-byte EDID into `0xF900`–`0xF9FF` and toggle HPD on the fly.
- [ ] **Live Low-Latency vs Tear-Free Mode Toggle**
  - Keep single-buffer low-latency (~34 ms) as the default, with a runtime toggle (HID / UVC Extension Unit) to switch to double-buffer FRC for guaranteed tear-free recording.
- [ ] **Persistent Settings in Unused SPI Flash**
  - Store user preferences (default latency mode, custom EDID, BCSH defaults) in a dedicated high SPI flash sector so settings persist across unplugs without recompiling.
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
- [ ] **UVC Extension Unit Mirror of Telemetry & Settings**
  - Expose the `0xA1` status pages (and later the latency-mode / EDID preset switches) as a UVC Extension Unit, so `v4l2-ctl`/`uvcdynctrl`, OBS plugins, and Windows apps can read them through the video driver without claiming the HID interface.
- [ ] **Viewer On-Screen Signal Info (llmon)**
  - Show the telemetry (input mode, refresh rate, colour space, audio rate, NO SIGNAL reason) as a toggleable overlay in the low-latency viewer.
- [ ] **GitHub Actions CI**
  - Automated SDCC build and `tools/pack_fw.py --verify` check on every push and pull request.
