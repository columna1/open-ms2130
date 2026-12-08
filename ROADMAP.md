# open-ms2130 Roadmap & TODO

Planned features, compatibility work, and improvements over stock MS2130 firmware. Contributions and hardware test reports are welcome!

## Compatibility & Core Parity
- [ ] **HDMI AVI InfoFrame & Auto Color-Space Conversion (CSC)**
  - Parse HDMI RX AVI InfoFrame packets to detect RGB vs YCbCr 4:4:4 / 4:2:2, BT.601 vs BT.709, and Limited vs Full range, and automatically configure the MS2130 CSC so consoles, cameras, and media players always render accurate colors.
- [ ] **Wider Input Resolutions & EDID Modes**
  - Expand EDID & `hdmirx_get_input_size()` beyond 1080p/720p to support PC/BIOS/retro modes (`640×480`, `480p`, `576p`, `800×600`, `1024×768`) as well as **1440p60** and **4K30 (`3840×2160@30`)** downscaled via the hardware pre-scaler.
- [ ] **UVC Processing Unit Controls**
  - Expose standard UVC Processing Unit controls (Brightness, Contrast, Hue, Saturation, Sharpness) backed by hardware BCSH (`0xF6C0`–`0xF6C3`) and sharpening (`0xF6B0`), keeping neutral/bypass defaults.
- [ ] **Windows & macOS Descriptor Verification**
  - Audit and test UVC 1.10 / UAC 1.0 descriptors against Windows (`usbvideo.sys` / `usbaudio.sys`) and macOS CoreMediaIO for plug-and-play cross-platform compatibility.
- [ ] **USB 2.0 High-Speed Usability**
  - Add lower-resolution YUY2 modes (`1280×720@30`, `640×480@60`) and investigate enabling the MS2130 hardware MJPEG encoder (`0xF04C` bit 1) for smooth 1080p streaming on USB 2.0 ports.
- [ ] **Multi-Rate Audio Verification & UAC Volume**
  - Hardware-verify 44.1 kHz, 96 kHz, and 192 kHz HDMI audio inputs through the `0xF84x` ASRC, zero audio SRAM cleanly on HDMI unlock, and optionally add UAC 1.0 Volume control.
- [ ] **MS2130S / MS2131 / MS2131S Support**
  - Map and support HDMI loop-through and GPIO differences across the wider MS213x stick family.

## Killer Improvements Over Stock Firmware
- [ ] **Exact Input-to-Output Frame Rate Matching (Zero Cadence Judder)**
  - Dynamically trim output timing (`htot` / VPLL) to lock output cadence to exact detected HDMI input frame rates (`59.94 Hz`, `60.00 Hz`, `50.00 Hz`, `24.00 Hz`, `120.00 Hz`), eliminating periodic frame drops/dupes on consoles and cameras.
- [ ] **Idle Power & Thermal Reduction**
  - MS2130 sticks run hot even when idle. Gate off unused video clocks, SDRAM, and HDMI analog PHY (`0xFC01`) when no UVC/UAC stream is active, waking cleanly on stream start.
- [ ] **Aspect-Ratio-Preserving 4:3 Pillarbox Mode**
  - Prevent 4:3 retro consoles and BIOS screens (`640×480`, `800×600`, `1024×768`) from stretching to 16:9 by adjusting the active window / scaler (or exposing native 4:3 UVC modes).
- [ ] **Smart Diagnostic Status Screens (`OUT OF RANGE` / `HDCP`)**
  - Extend the DWC3 SRAM status renderer beyond `NO SIGNAL` to detect and clearly display `OUT OF RANGE` or `HDCP BLOCKED` instead of a confusing black screen.
- [ ] **Live EDID Upload & Preset Switching over HID (No Reflashing)**
  - Add a vendor HID command to write a custom 256-byte EDID into `0xF900`–`0xF9FF` and toggle HPD on the fly.
- [ ] **Live Low-Latency vs Tear-Free Mode Toggle**
  - Keep single-buffer low-latency (~34 ms) as the default, with a runtime toggle (HID / UVC Extension Unit) to switch to double-buffer FRC for guaranteed tear-free recording.
- [ ] **Persistent Settings in Unused SPI Flash**
  - Store user preferences (default latency mode, custom EDID, BCSH defaults) in a dedicated high SPI flash sector so settings persist across unplugs without recompiling.
- [ ] **Live HDMI Signal Telemetry & Companion CLI (`open-ms2130-ctl`)**
  - Expose detected HDMI resolution, refresh rate, TMDS clock, color space, and audio sample rate over HID, paired with a small cross-platform CLI for telemetry, EDID switching, and configuration.
- [ ] **Unique USB Serial Numbers from SPI Flash UID (Multi-Card Support)**
  - Read the SPI NOR flash factory 64-bit Unique ID (`JEDEC 0x4B`) at boot to populate the USB serial string descriptor, so plugging in multiple MS2130 sticks gives each card a distinct persistent ID for OBS and Linux `udev` rules.
- [ ] **Built-In Hardware Test-Pattern Generator Mode**
  - Expose the MS2130's hardware test patterns (`0xF6EA`: color bars, grayscale ramp, solid black) via HID to turn any stick into an instant 1080p60/720p120 calibration source.
- [ ] **Integer Scaling & Center-Crop Presets**
  - Use the hardware pre/post scalers and active windows to offer crisp integer scaling or border-crop presets for letterboxed retro/handheld sources.
- [ ] **GitHub Actions CI**
  - Automated SDCC build and `tools/pack_fw.py --verify` check on every push and pull request.
