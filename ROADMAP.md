# open-ms2130 roadmap

Checked items are available on `main`. Open items include hardware tests, reported
bugs and proposed features. See the [README](README.md) for supported modes and
the [development guide](docs/DEVELOPMENT.md) for test procedures.

## Open work

### Capture and audio

- [ ] Investigate the USB controller lockup reported with 720p60 input and 1080p50 YUY2 capture ([#26](https://github.com/columna1/open-ms2130/issues/26)).
- [ ] Check 1440p frame timing under heavy HID polling and prevent control requests from delaying genlock events ([#13](https://github.com/columna1/open-ms2130/issues/13)).
- [ ] Investigate brief audio corruption at the start of the first recording after power-up or restart ([#61](https://github.com/columna1/open-ms2130/issues/61)).
- [ ] Investigate 88.2–192 kHz HDMI audio input. These rates produce silence and stall the [receiver audio FIFO](docs/registers.md). The firmware recovers when the source returns to 32, 44.1 or 48 kHz.
- [ ] Recheck stream starts after sustained 720p120 YUY2 capture. Earlier tests saw short frames until the watchdog reset the bridge. If it recurs, collect `wd_dbg_snap`.
- [ ] Verify that the first frame after a format or resolution switch contains no rows from the previous stream.
- [ ] Reduce the freeze during live video ↔ `NO SIGNAL` transitions and raise the YUY2 status screen frame rate.

### HDMI input and scaling

- [ ] **PHY equaliser set-up** — compare the default and stock settings on long cables at 4K30 and with deep colour before changing the default. See the [PHY register notes](docs/registers.md).
- [ ] Validate 4K50/60 YCbCr 4:2:0 input at 297 MHz TMDS before advertising it in the EDID. Test the remaining stock timings, including 4096×2160p30, 1080p25 and 720p24/25/30.
- [ ] Handle YCbCr range and colour matrix flags. The capture currently labels unconverted YCbCr as limited-range BT.601. Check 10/12-bit YCbCr 4:4:4 sources too.
- [ ] Detect interlaced input and display both fields or line-double each field. 1080i currently appears as a half-height picture.
- [ ] Fix the black bottom line on upscales and recheck horizontal alignment from 4K to 720p.
- [ ] Evaluate 3840×2160p15 **USB output**. A full 16-bit frame needs twice the available frame storage.

### Boards and host compatibility

- [ ] Validate MS2130S capture and board wiring ([draft PR #45](https://github.com/columna1/open-ms2130/pull/45)).
- [ ] Map MS2131S GPIO and HDMI loop-through and test on hardware.
- [ ] Test MS2131 microphone input with a real microphone, HDR loop-through from a console and HDMI OUT above 300 MHz TMDS.
- [ ] Verify Windows UVC video at both USB speeds and UAC audio over USB 2.0.
- [ ] Verify macOS UVC video and UAC audio over USB 2.0 and USB 3.0.
- [ ] Test 1440p with more source timings and run longer stability tests on cards that pass the optional `fast-sdram` boot test.
- [ ] Investigate the remaining idle power gap with HPD low and USB suspended (35 mA measured versus 13 mA on stock firmware).

### Proposed features

- [ ] Show an `HDCP` status screen when the source requests content protection.
- [ ] Expose hardware test patterns over HID. An [MS2131 implementation](https://github.com/columna1/open-ms2130/pull/62#issuecomment-8057504188) is in progress on a separate branch.
- [ ] Support saved USB device names on MS2131 cards.
- [ ] Add integer scaling and centre-crop presets.
- [ ] Expose telemetry and settings through a UVC Extension Unit.
- [ ] Add a toggleable signal information overlay to the [LLMon](https://github.com/columna1/llmon) video window.
- [ ] Load newly flashed firmware without a physical USB replug. The current restart runs the image in code RAM. Entering the mask ROM during testing started the USB loader instead of reloading flash.

## Completed on main

### Capture and HDMI

- [x] USB 3.0 and USB 2.0 UVC capture with YUY2, hardware MJPEG, stock frame sizes, speed-specific rates and small HyperHDR modes.
- [x] Native 2560×1440 capture at 15–30 fps, with genlock fixes for tear-free and low-latency modes ([#44](https://github.com/columna1/open-ms2130/issues/44), [#52](https://github.com/columna1/open-ms2130/issues/52)) and faster reads with [fast SDRAM](https://github.com/columna1/open-ms2130/pull/60).
- [x] Input timing support from BIOS and retro modes through 1440p60 and 4K30, including 720×400 at 70 Hz.
- [x] Frame-rate matching, live latency selection, aspect-ratio correction, SDRAM bandwidth fitting and UVC picture controls.
- [x] Automatic HDMI colour-space detection, RGB range handling and 10/12-bit RGB input reduced to 8-bit capture. See [colour handling](docs/COLOUR.md).
- [x] Recover after hot-plug, [480p mode changes](https://github.com/columna1/open-ms2130/issues/48) and [loss of AVI InfoFrames with a stable clock](https://github.com/columna1/open-ms2130/pull/55).
- [x] Show `NO SIGNAL` on disconnect and `OUT OF RANGE` for unsupported modes, including [a stable clock without frames](https://github.com/columna1/open-ms2130/pull/56).

### Audio and boards

- [x] 48 kHz stereo UAC capture with mute, volume and resampling from 32 or 44.1 kHz.
- [x] Verified MS2131 audio capture on [Windows 11 over USB 3.0](https://github.com/columna1/open-ms2130/pull/59#issuecomment-8053619822) at 48 kHz, 16-bit stereo.
- [x] **UAC clock drift** — at 48 kHz, the device [locks to the HDMI source and bypasses resampling](https://github.com/columna1/open-ms2130/pull/59). At 32 and 44.1 kHz, the audio clock follows USB timing.
- [x] Experimental MS2131 capture, HDMI OUT, monitor EDID forwarding, status LEDs, analogue output level control and line-level input through the microphone jack.
- [x] MS2131 HDR pass-through to an HDR monitor, verified with a laptop source. See [HDR behaviour](docs/COLOUR.md#hdr).
- [x] Idle video clock gating and optional on-stream hot-plug detection (HPD).

### Tools and builds

- [x] HID control of live and saved settings, EDID presets and custom EDIDs, plus signal telemetry, link errors, build IDs and per-card serial numbers.
- [x] Board-aware flash backup, write and verification with `open-ms2130-flash`.
- [x] Restart the running firmware and re-enumerate USB with `open-ms2130-ctl restart`.
- [x] Reduce firmware size and [build and verify both boards in CI](.github/workflows/ci.yml) with SDCC 4.2.0 and 4.6.0. CI also runs host tests and cross-compiles the Windows control tool.
