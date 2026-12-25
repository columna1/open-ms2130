# Developing, Debugging & Testing `open-ms2130`

This guide documents the complete workflow, tools, live-register debugging techniques, and verification recipes used to develop and test `open-ms2130` on live MacroSilicon **MS2130** silicon.

---

## 1. Prerequisites & Tools

### Required Toolchain
- **SDCC 4.2.0 or newer** — 8051 C compiler (`--model-large`); the build also runs its `sdas8051` assembler directly (`SDAS=` to override). Code size of the MS2130 / MS2131 build: 48,919 / 52,530 B with 4.6.0 and 49,976 / 53,712 B with 4.2.0, of the 64,512-byte limit; releases are built with 4.6.0.
- **Python 3** — used by `tools/pack_fw.py` and test scripts
- **libusb-1.0** development files, for our flasher (`make flash-tool`) and `open-ms2130-ctl`
- **[`ms213x_flash`](https://github.com/steve-m/ms213x_flash)** — USB HID SPI NOR flasher (`ms213x_flash -r` / `-w`), an alternative without a board check

### Recommended Linux Testing & Debug Tools
- **`v4l2-ctl`** (`v4l-utils`) — UVC format/control inspection, frame-rate & `bytesused` verification
- **`ffmpeg`** — MJPEG bitstream validation (`-v warning -f null -`) and PNG frame dumps
- **`arecord`** (`alsa-utils`) — UAC 1.0 audio capture & dropout/silence checking
- **`edid-decode`** — strict verification of the 256-byte HDMI EDID block in `src/hdmirx.c`
- **USB HID Register Tool** (any 8-byte feature-report client talking to HID Interface 4 Report ID 1 using `0xB5`/`0xB6`/`0xC5`/`0xC6` — see [docs/registers.md](registers.md))

---

## 2. Build, Memory Budget & Safety Rules

### Building & Verifying the Image
```bash
make clean all
```
This compiles all `src/*.c` modules with SDCC to `build/raw/*.asm`, assembles them with `sdas8051` (for the listing), makes the assembly of all modules smaller together with `tools/outline.py` (result: `build/*.asm`), assembles that, links `build/open_ms2130.ihx`, packs `build/open_ms2130.bin` with the `3C C3` header and checksums, and runs `tools/pack_fw.py --verify`.

### Continuous integration
GitHub Actions runs **Firmware and host tests** for pull requests and pushes to `main`. To reproduce the checks in a clean checkout with SDCC, Python 3, Clang, pkg-config and the libusb-1.0 development files installed, run

```bash
make CC=clang ctl test
make BOARD=ms2130 verify
python3 tools/stack_depth.py build --summary MS2130
make BOARD=ms2131 verify
python3 tools/stack_depth.py build-ms2131 --summary MS2131
```

CI runs both boards in parallel compiler jobs. Ubuntu 24.04 supplies SDCC 4.2.0 for minimum-version compatibility. The release job uses the checksum-verified upstream SDCC 4.6.0 archive. Run the firmware commands above with each version on `PATH` to reproduce both reports. The **Firmware and host tests** check requires both jobs to pass.

Each passing run keeps its builds for 30 days as downloads on the run's summary page, including runs for pull requests. `open-ms2130-firmware` holds the SDCC 4.6.0 firmware for both boards, `open_ms2130.bin` and `open_ms2131.bin`, with `SHA256SUMS`. `open-ms2130-ctl.exe` is the Windows control tool from the compatibility job. GitHub asks you to sign in before downloading.

The HDMI transmitter and codec simulations run once in the compatibility job. Each board gets its own firmware build, checksum verification and stack check. The stack check fails if the call graph is incomplete, the linker report is missing stack information or estimated use exceeds the available bytes. CI never flashes a device.

The Actions run summary groups reports by SDCC version and shows the packed image size and each board's memory budget. Code flash excludes the image header and checksums. Internal RAM includes the allocated bytes in the linker map plus the estimated peak stack, so the stack row is already counted. Free internal RAM can be fragmented or outside the direct address range. Compare results from the same SDCC version because compiler versions produce different layouts.

### Code Size
- **Per-file optimization flags** (`NOOPT_<file>` in the Makefile): each file gets the combination of `--nolospre --noinvariant --noinduction --nogcse` that makes it smallest, as far as the internal RAM allows (below). Re-check after big changes to a file.
- **`tools/outline.py`** works on the assembly of the whole firmware at once (55.1 -> 45.8 KB of code). It runs after SDCC's own optimizer and checks its result against SDCC's output before writing.
  - *Sharing:* runs of plain instructions (moves, arithmetic, XDATA loads/stores and calls of functions by name: no jumps, labels, stack or `@r0/@r1`) that occur often enough move into helpers ending in `ret`, with an `lcall` in each place, or an `ljmp` if the run ends with the function. The copies can be in different files, so splitting a file costs nothing. Three passes, so a helper can call an earlier one (up to 6 B of stack for such a chain; a helper can also call an ordinary function that uses helpers again; `tools/stack_depth.py` counts the whole path). An SDCC `--peep-file` rule doing the same was wrong, because the peephole liveness assumes a call reads no `r0`–`r7` and dropped the register moves feeding the shared code.
  - *Jumps:* a branch around an `ljmp` becomes one short branch, and `ljmp` becomes `sjmp`, where the target is near. Jump tables stay as they are.
  - *`OUTLINE_KEEP`* (Makefile) lists the functions that keep their inline code, because each call adds an `lcall`/`ret`: the main loop's steady-state path while streaming, the register accessors, and the loops that run for every byte of a firmware update (`spi_xfer()` to `ep0_flush()`: shared, they made writing the flash 1.6 times as slow). With that path shared too, the 2560×1440 genlock saw 2–4× as many late events (`gl_dbg_late_in`/`_out`, passes over 250 us) and tore 3 frames in a row about once per 2,000 frames. Add a function there when it joins that path.
- **Internal RAM for speed:** `match_tmp`, `gl_now` and `gl_e` are in direct RAM. Boolean flags use bit-addressable RAM.
- **USB configuration descriptors** are generated at run time from the size and rate tables in `uvc.c` (`uvc_put_config()` through `ep0_put*()`), and frame lookups (`uvc_frame()`) read the same tables.

### Writing Small and Fast 8051 C
SDCC optimizes little across statements, so how the C is written decides much of the code size:
- **Registers and buffers:** use `XREG()`, `XREG16()`, `XREG32()` for registers and `LE16()`, `LE32()` for little-endian values in XDATA buffers (`src/ms2130_regs.h`). Don't build a 32-bit value from bytes with shifts: `b0 | b1 << 8 | b2 << 16 | b3 << 24` takes ~100 instructions. To take a value apart, cast to `uint16_t` before shifting.
- **Fixed register sequences:** a `regop_t` table and `run_table()` (`src/hw.h`), 3 B per step. `REG_WR` doesn't read the register first, the others do.
- **State and the functions on it:** where the same logic exists for several things of a kind, put the state in a `struct` and pass a pointer, as `ep_xfer_t` in `src/dwc3.c` does for the two streaming endpoints. This is as far as objects go here: function pointers would break the overlay of locals and `tools/stack_depth.py`.
- **No `static inline` in headers:** SDCC emits the function in every module that includes it, used or not. Use a macro or a normal function.
- **Direct access beats a pointer:** a static XDATA buffer is cheaper to index than one passed in, and needs no spill locations in internal RAM.
- **The smallest type that holds the value:** the genlock's times are 16 bits in 1/64 uframe (they wrap after 128 ms, a period is at most 50). Moving from 32 bits, and sharing the phase math of the two genlocks, saved 1.4 KB and shortened the passes.
- **No `= 0` on XDATA variables:** SDCC's start-up clears XDATA, an initializer costs a byte of flash for each byte.
- **`__xdata` pointers** in parameters. A plain pointer is 3 bytes, and each access through it calls a library function.
- **Waits:** `delay_10us()` and `delay_ms()` (`src/hw.c`) wait at least that long. Poll a status bit where there is one, and use `dwc3_uframe()` to measure time. Don't write new `while (n--)` loops, also not for a timeout around a status bit that is polled for every byte (`spi_xfer()`): with `n` in XDATA, SDCC writes it back on every pass, so the length depends on the compiler, its flags and what `tools/outline.py` shares. The counters in `delay_10us()` are 8-bit locals in `__data`, which gives the same three instructions (`nop`, `djnz`, `djnz`) with SDCC 4.2.0 and 4.6.0 and any of the flags used here. `LOOPS_10US` was measured on an MS2130.
- **`__naked` functions:** SDCC looks up which registers a function further up in the same file uses, and finds none for a `__naked` one: a caller below it keeps values in `r0`–`r7` across the call. Put it below its callers or in another file, or let it save what it uses.
- **Don't count loop passes to measure time:** the length of a main loop pass changes with the code and with what is streaming. Use `dwc3_uframe()` (125 us units), and a pass count only as a fallback for USB suspend, where it stands still.
- **The 10 Hz poll has a time budget:** the genlock can't use an output VSYNC it sees after a gap of more than 250 us (`gl_dbg_late_out`), so `hdmirx_poll()` and the audio clock control let it run in between. Keep the stretches between two `video_genlock_poll()` calls short, and check on a stick after changes there: the increase of `gl_dbg_late_out` over ~18 streams at 2560×1440 with `latency low` (single streams vary from 1 to 6). A 32-bit division costs ~5,000 cycles: one more in the audio rate detection tripled the late events (23 instead of 8 per 270 frames, measured on an MS2130; 1.5 without it).
- **Locals are static:** `usb_hid_poll()` runs inside long waits (`delay_ms_approx()`, the NO SIGNAL renderer) and calls the USB event handlers from there. A helper that both sides use must not hold parameters or locals across such a wait.

### Checking the 8051 Memory Map (`build/open_ms2130.mem`)
Always inspect `build/open_ms2130.mem` after significant changes:
- **Internal RAM / Stack:** Two limits. (1) *Direct RAM* (`0x08`–`0x7F`): bits, the overlay segment and SDCC's spill locations (`*_sloc*`, DSEG) for gcse / loop-invariant temporaries must fit there, and the link fails ("Could not get N consecutive bytes in internal RAM for area DSEG") when they don't. It is nearly full by design (per-file flags above); a new function that needs spill locations may need a `#pragma nogcse` or a flag in `NOOPT_<file>`. (2) *Stack*: from `Stack starts at:` to `0xFF` (~130 B). Run `tools/stack_depth.py` (`--path` prints the deepest call chain); it includes the 6 bytes of the timer 0 audio interrupt (return address plus four pushes). Because `--model-large` places variables in XDATA, keep large temporaries and 32-bit intermediates in `static __xdata` rather than function-local stack variables.
- **External RAM (XDATA):** `0x1000..0x1FFF` (`4096 B` max).
- **ROM / Flash:** `0x0000..0xFBFF` (`64512 B` max; leave headroom below `0xFC00`).
- **SDCC 8051 Non-Reentrancy:** Functions in SDCC are **not reentrant** by default. Never call `usb_hid_poll()` recursively from inside a DWC3 event callback (guarded by `in_usb_poll`), and mask interrupts (`EA = 0`) around 4-byte DWC3 SFR bridge accesses and `0xF800`–`0xF827` JPEG encoder programming.

### Safe Flashing Rules
1. **Always keep a clean stock backup:** `build/open-ms2130-flash -r stock_backup.bin` before your first flash.
2. **Close all video/audio capture apps** (`llmon`, OBS, `ffplay`, `v4l2-ctl`, etc.) before flashing. Active bulk/isoch traffic can cause SPI erase/write timeouts.
3. **Flash & replug:** `make flash`, or `make flash BOARD=ms2131` (`FLASH_ARGS='-s SERIAL'` picks one of several sticks). Then unplug and replug the stick to boot the new SPI image. The tool writes nothing when the image is for another board than the card; `ms213x_flash` has no such check.
4. **Keep HID alive first:** `main.c` initializes `spi_flash_init()` and `usb_hid_init()` *before* video/HDMI so USB reflashing always survives video/HDMI bugs. If a flash is interrupted mid-erase, replugging drops the chip into the MS2130 mask ROM bootloader, which `ms213x_flash` can still reflash. Keep a CH341A + SOIC8 clip only as a last-resort backup.

---

## 3. Live Debugging Over USB HID (No Reflash Needed)

Because Interface 4 stays active even while video/audio are streaming (or stalled!), you can read and write any XDATA register (`0xB5`/`0xB6`) or 8051 SFR (`0xC5`/`0xC6`) in real time to isolate faults before touching firmware code.

### Signal Telemetry (`open-ms2130-ctl`)
`make ctl` builds `build/open-ms2130-ctl` (needs libusb-1.0). It uses the read-only `0xA1` status op (see [registers.md](registers.md)), so it is safe while streaming and needs no `.map` file:
```bash
build/open-ms2130-ctl            # HDMI input mode/fps/colorspace/TMDS clock, audio rate, UVC output, USB speed, flash UID
build/open-ms2130-ctl watch 500  # refresh every 500 ms (clamped to >= 100 ms; don't hammer EP0)
build/open-ms2130-ctl json       # one JSON object, for scripts / viewers
build/open-ms2130-ctl list       # all sticks with their serials;  -s <serial> selects one
build/open-ms2130-ctl flash      # live JEDEC ID + 0x4B Unique ID over the read-only 0xDA SPI op
build/open-ms2130-ctl version    # git build ID of the flashed firmware (status page 11)
build/open-ms2130-ctl latency [low|tearfree] [--save]   # show/set the FRC buffer mode; --save = boot default in flash
build/open-ms2130-ctl pillarbox [on|off] [--save]       # same for pillarbox/letterbox vs stretch
build/open-ms2130-ctl usb2 [on|off]         # force USB 2.0 High-Speed at the next boot (test the HS path on a USB 3.0 port)
build/open-ms2130-ctl settings [reset]  # saved boot defaults (status page 12) / clear them (also the saved EDID)
build/open-ms2130-ctl restart           # restart the firmware without a replug (the image in code RAM, not a new flash)
build/open-ms2130-ctl edid              # live EDID source + preferred mode (HID 0xA3)
build/open-ms2130-ctl edid get e.bin    # save the live EDID RAM; check it with edid-decode e.bin
build/open-ms2130-ctl edid set 1080p60  # load a preset (edid presets) or a .bin live, pulse HPD; --save = boot EDID
build/open-ms2130-ctl edid default [--save]  # back to the built-in EDID (--save also clears the saved one)
build/open-ms2130-ctl edid export 4x3 e.bin  # write a preset to a file, no stick needed
build/open-ms2130-ctl flashread 10000 1000   # hex-dump SPI flash via 0xF7 (here: the settings sector)
```
**Build ID:** `make` runs `tools/gen_version.py`, which writes `build/fw_version.h` (first 8 hex digits of the commit, commit count, and whether tracked files were modified). It only rewrites the file when those values change. `ms2130_reg vidstat <build>` compares this with the flashed firmware and prints `!! build ID MISMATCH` before reading symbol addresses from a build that isn't the one on the stick. Two dirty builds of the same commit share an ID, so use `codeverify` in that case.

**MS2130S trial boot** (flash_update.c): `trial_dbg_cleared` is 1 when this boot cleared its own flash header. `trial_dbg_state` follows writing it back: `0` not cleared by this boot or an update took over, `1` waiting for ~3 s of configured USB, `2` comparing flash with the running program, `3` erasing, `4` writing, `5` bootable again, `6` failed (the next power-up enters the ROM loader). See [MS2130S.md](MS2130S.md).

**MS2130S audio, USB events and watchdog:** `aud_dbg_clk` (receiver audio clock mode, `0` = no audio packets yet), `aud_dbg_clk_sts` (`0xFC16` after setup, 7 or 3 = running), `usb_dbg_evt_max` (most events found waiting; 64 = the controller's buffer was full), `usb_dbg_evq_lost` (events dropped because the queue was full, should stay 0), `usb_dbg_aud_early` (audio streams started from inside a video start, `usb_hid_drain_start_audio()`), `usb_dbg_aud_nrdy` / `usb_dbg_aud_rearm` (audio XFERNOTREADYs drained while audio was not running, and CLEARSTALLs issued there to get one). Blocking waits must call `usb_hid_drain()`. If `usb_hid_poll()` does not run for ~4 s, the Timer0 interrupt restarts the firmware, up to 5 times, and leaves a record at XDATA `0x1FC0`: `A5 5A`, restart count, SP, then the stack downwards, with the PC of the hang at `0x1FC8` (high) and `0x1FC9`. See `src/watchdog.h`. Look the address up in the flashed build's `.map`.

**MS2130S video** (video_s.c): `vid_dbg_opts` (writable, bit 2 = start the packetizer without the pipeline), `vid_dbg_flush_ms` (writable, packetizer flush at a start, nominal ms), `vid_dbg_clk2` / `vid_dbg_clk3` (status of the SDRAM and pixel clocks), `vid_dbg_mode` (path of the last start, `PIPE_*` in video_s.c: 2 = tear-free buffer, 1 = input slower than the output, `0x10` NV12, `0x20` unbuffered, `0x24`/`0x28` unscaled and `0x44`/`0x48` scaled MJPEG through the JPEG buffer), `vid_dbg_starts`, `vid_dbg_latch` (wait for the `0xF620` latch at the last start, `0xFFFF` = timed out, harmless), `vid_dbg_src_rate` (input rate × 100), `sdram_dbg_tap` / `sdram_dbg_win` / `sdram_dbg_pass[4]` (chosen read phase, `0xFF` = training failed and is retried at the next start; length of the passing run; pass bitmap).

**MS2130S HDMI input** (hdmirx.c): `hdmi_dbg_watch_hits` / `hdmi_dbg_watch_why` (times a running picture was blanked because the input changed between two polls, and the last reason: 1 no timing, 2 size, 3 colour format, 4 the source sent AVMUTE), `hdmi_dbg_poll_skip` (writable, bit n leaves out part n of the 10 Hz poll: 1 receiver, 2 colour space, 3 lock changes, 4 audio rate, 5 to 7 audio clock servo, 8 servo result and audio watchdog), `hdmi_dbg_rx_state` (`0` no clock, `1` waiting for timing, `2` locked), `hdmi_dbg_rx_clk` (`0xD1D6` after setup, low three bits 7 = locked), `hdmi_dbg_acquires` (link setups since boot; steady on a stable input), `hdmi_dbg_eq` (equalizer setting in use, `0` = default), `hdmi_dbg_link_err[3]` (character errors per lane in the last ~100 ms, `0xFFFF` = counter not running) and `hdmi_dbg_phy_err` (1 = a PHY transaction timed out in the last setup).

**Persistent settings:** `settings_init()` (after `video_init()`) loads the newest valid record from the flash sector at `0x10000` (format in [registers.md](registers.md)) and applies it over the built-in defaults. Saving goes through HID `0xA2` keys `0x81`/`0x82` and programs one 16-byte record (about 1 ms). Once every 256 saves it erases the 4 KB sector first, which blocks the main loop for tens of ms (up to ~300 ms worst case on these parts). HID `0xFE` (`ms213x_flash -w`) now erases only the 64 KB image block, so settings survive reflashing. Only the mask ROM recovery path chip-erases. Debug variables: `settings_dbg_state` (0 disabled / 1 empty / 2 loaded), `settings_dbg_next_slot`, `settings_dbg_erases`, `settings_dbg_write_errs` (slots that failed read-back verify), and `settings_dbg_jedec[3]`.

**USB 2.0 testing:** `usb2 on` saves settings field 2; `dwc3_init()` then sets DCFG.DEVSPD = 0 (High-Speed) instead of 4, and `dwc3_forced_hs` reports it (`usb2` prints "this boot"). `usb2 off` or `settings reset`, then replug, goes back to SuperSpeed. With several sticks plugged in, upstream `ms213x_flash` opens whichever `345f:2130` it finds first; select the stick explicitly (unplug the others, or use a build that matches the USB serial).

**HPD policy:** `hpd on-stream` (settings field 3) makes `hdmirx_hpd_poll()` (called first in `hdmirx_poll()`) raise HPD while `uvc_is_streaming() || audio_is_streaming()` and drop it after `HPD_IDLE_DROP_POLLS` (30, ~3 s) without a stream; `hdmirx_init()` leaves it low at boot. The policy variable is always set by `settings_apply()` (unset = always). Debug variables: `hdmi_dbg_hpd_policy`, `hdmi_dbg_hpd_level` (driven level), `hdmi_dbg_hpd_idle` (polls without a stream), `hdmi_dbg_hpd_raises` (policy-driven rises since boot). Test with the Pi's labwc desktop, not `pi_kms_pattern.py`: a raw KMS client keeps the CRTC and TMDS running when HPD drops. The host audio server opens UAC briefly at enumeration, which raises HPD for ~3 s.

**Input fit / OUT OF RANGE:** `video_calc_geometry()` (video_timing.c) computes the scaler geometry and the SDRAM load `mem_w * (input line rate + output line rate)` (input = TMDS clock / `0xE14C` htot, output = 480 MHz / (`0xF006` + 1) / htot). Over budget the FRC loses write data: the stored image shows whole blocks shifted sideways, different every frame. Measured with `pi_kms_pattern.py modeline …` (1080p at 60–120 Hz, `720p160` into every output size): unmatched cases failed at ≥ 261.6 Mpx/s and passed at ≤ 258; 1:1 frame-locked `1080p66` at 282 passed. Over budget, with fit on, `mem_w` is cut to fit (≥ 320 px; above `vid_dbg_wide_mhz` TMDS also `0xF038` bit 5 and `mem_w <= in_w / 2`, as for 4K30). With fit off (settings field 4, HID key `0x05`), or if it can't fit, the state is OUT OF RANGE. A locked input whose size `hdmirx_get_input_size()` rejects for `HDMI_BAD_SIZE_POLLS` (5, ~0.5 s) is OUT OF RANGE too. `uvc.c` picks live vs the CPU screen with `uvc_input_live()`, and `uvc_on_input_changed()` (deferred to `uvc_poll()` in the main loop, because the screen render polls USB and must not run inside a HID handler) switches at a frame boundary. The screen's text is `nosig_set_message()` (`NOSIG_MSG_OUT_OF_RANGE`: "OUT OF RANGE", amber indicator; MJPEG byte-identical to `tools/nosig_jpeg.py W H phase out.jpg 1`). Debug variables: `vid_dbg_fit`, `vid_dbg_bw_budget` (250 Mpx/s), `vid_dbg_bw_1to1` (290, output frame-locked 1:1), `vid_dbg_wide_mhz` (250), `vid_dbg_in_state` / `vid_dbg_mem_w` / `vid_dbg_load` (last result), `hdmi_dbg_bad_size`. The budgets take effect at the next refit (input change or stream start). `hdmirx_poll()` runs once 104 ms of USB microframes (DSTS.SOFFN) have passed: on a loop count the 1.2 s unlock debounce took 13.5 s while the YUY2 screen streamed (7.4 s MJPEG).

**Genlock up to 1080p:** `gl_on_output_small()` in `genlock.c`, both latency settings. The output already ran at exactly the input rate, but in a random phase, so a frame waited in the SDRAM for up to one input period. The events and the vtot writes are those of the 2560×1440 genlock (below); target and correction are simpler, because every phase from just behind the input to one period later is free of tears: the first correction after a start lengthens one frame, later ones take a few lines per frame (a 3 ms host stall is gone after ~20 frames). The target is computed from the input's blanking (`gl_small_setup()`). It needs an output period of n whole input periods and 6 spare blank lines (`match_gl`), which the timing search adds at SuperSpeed.
  - *Fast read:* with `low`, an output at a fraction of the input rate (1080p60 → 30) is read at full speed and waits in the blanking (`match_k` × vtot). Read slowly, the next input frame overtook it in the one buffer and every frame was torn. A read over two input periods (1080p60 → 10, 120 Hz → 1080p30) is clean too, with more blanking (`height / 16 + 10` lines): the next input frame reaches a locked read after 1 / (periods − 1) of the picture. Over three or more (only 120 Hz → 10 fps) it tears, as the slow read does with or without the FRC drop, but at 32 instead of 190 ms. SuperSpeed only: detailed MJPEG frames that just fit USB 2.0 at 30 fps took 104 ms instead of 32 that way.
  - *Debug variables:* `gl_dbg_small` (0 = off; from the next stream start, good for A/B tests), `gl_dbg_tgt` (target, 1/64 uframe), `gl_dbg_margin`, and `gl_dbg_state` / `gl_dbg_err` / `gl_dbg_corr` as below.
  - *Measured* with an Intel iGPU source on the same PC, from the scanout timestamp of a frame to its complete UVC frame, before → after: 1080p60 `low` 16.5–32.9 → 16.6 ms, `tearfree` 32.7–48.9 → 33.3 ms; 1080p60 → 30 `low` 51–62 ms (torn) → 16.6 ms; 720p120 8.4 ms. Not covered: free-running rates (50 fps from 60 Hz) and 720p120 from a 60 Hz input.

**2560×1440 (> 1080p) modes:** `video_clock.c` (SDRAM clock), `video_timing.c`, `genlock.c`. Output wider than 1920 → `video_want_fast()`: PLL2 at 210 MHz instead of 180 (`video_pll2_rate()`, switched only with the SDRAM powered down, so `video_stream_start()` gates and un-gates the pipeline when the rate changes, then loads the read tap calibrated for that clock). Boot calibrates the tap at both clocks (`video_sdram_calibrate_fast()` after `video_init`, ~0.4 s), and at 282 MHz only with `fast-sdram on` saved. `video_calc_geometry()` drops the `mem_w <= in_w / 2` cap and uses budget `vid_dbg_bw_fast`; a horizontal shrink is stored at most 2048 wide. Every output over 1920 wide (and any stored image over 2^20 words) sets `vid_dbg_frc_big` and gets one buffer `0x000000..0x1FFFFF` (`video_frc_apply_buffers()`; both latency settings use it). 1080p and smaller inputs would fit two, but the genlock only runs with one here, and without it `low` tore in every frame (#52). `0xF58E` bit 1 stays clear there (`video_apply_frc_drop()`): the FRC would drop the newest input frame and write the next one, which overtakes the read if the output VSYNC is only ~0.7 ms late (#44). Instead `rd_hold()` in `genlock.c` keeps the input frames that aren't shown out of the buffer (`0xF582` bit 3); in `low` the two-speed read below does that. Timing: `0xF006 = vid_dbg_big_div` (3 = 120 MHz), `htot = vid_dbg_big_htot` (2636, picture from column 60), vtot for n whole input periods, n at least the read-out time (`video_compute_matched_timing()`). The genlock (`video_genlock_poll()`, every main-loop pass) timestamps input events (`0xE160`/`0xE161` change) and output VSYNCs (`0xF620` bit 0 clears; it re-arms it) with DSTS.SOFFN, and writes vtot right after each VSYNC. Measured with the Pi (`1440p60 → 1440p30`, 16-strip counter, `tools/check_counter.py`): with the FRC's dropping it was tear-free with the output VSYNC 252..20/256 of an input period after the input event, default target 8. With `rd_hold()` 0..224/256 are (Intel iGPU, `tearfree`), also during the lock-in; 255 and less tear at the top. An input that writes the frame slower than the output reads it (`1440p30` 1:1: 32.6 vs 31.6 ms; also `4K30`, `1080p30`) adds `gl_dbg_slow` = 2 × the difference (from the input height, htot and pixel clock) to the target, or the read overtakes the write: `1440p30` CVT-RB tore between targets 240 and 0 without it (the edge ~0.5 ms below target 8 with 1×), and 0 torn frames in 9000 with 2× (step 1, every input frame). Budget: 2560 wide was pixel-exact at 344 and 355 Mpx/s and broken at 390 (`1440p72`). Debug variables: `vid_dbg_pll2_fast` (clock now: 0 = 180, 1 = 210, 2 = 282 MHz), `vid_dbg_pll2_mode` (0 auto, 1 never, 2 always; next stream start), `vid_dbg_frc_big`, `vid_dbg_big_div`, `vid_dbg_big_htot`, `vid_dbg_bw_fast` (360), `sdram_dbg_tap2` / `sdram_dbg_win2` / `sdram_dbg_pass2[4]` (the 210 MHz tap map), `gl_dbg_on`, `gl_dbg_target` (/256 input period), `gl_dbg_slow` (1/64 uframe, `vidstat` prints it in us), `gl_dbg_max` (16 lines, proportional step), `gl_dbg_big` (8 lines: larger errors are corrected in one frame, after a second reading agrees), `gl_dbg_settle` (2 frames without corrections after that), `gl_dbg_state` (0 off, 1 waiting for an input event, 2 locked), `gl_dbg_err` (1/64 uframe = 1.95 us, + = output late), `gl_dbg_corr`, `gl_dbg_jumps`, `gl_dbg_outliers` (single big readings ignored), `gl_dbg_in_ev` / `gl_dbg_out_ev`, `gl_dbg_late` (2 uframes: an event seen after a longer main-loop gap only re-arms, without a correction, because its time is unknown), `gl_dbg_late_in` / `gl_dbg_late_out` (such events), `gl_dbg_gap_max` (longest main-loop gap in uframes while the genlock ran; write 0 to reset; up to ~28 = 3.5 ms while a host polls HID), `gl_dbg_log[32]` (errors in 15.6 us units, `vidstat` prints them in us). **HID load at 1440p30** (a host doing ~600 single-register reads/s, 600 frames, Pi 5 1440p60 input): MJPEG frame interval sd 0.14 ms → 0.045 ms with `gl_dbg_late` = 2 (255 = the old behaviour, no filtering); YUY2 mean 37.0 → 35.3 ms, frames over 36 ms ~245 → ~150. Still open: YUY2 with the genlock off (`gl_dbg_on` = 0) stays at 33.8 ms under the same load, so the genlock still reacts to a real phase disturbance there (errors pinned at ±2 ms in `gl_dbg_log`), probably main-loop EP0 time starving the 221 MB/s stream. `gl_dbg_late` = 0 discards over half of all output events even without load; 1 discards ~1 %. The watchdog counters stay at 0, and it doesn't matter which register is polled. Occasional `vidstat`/`ms2130_reg` reads don't cause this. The genlock arms `0xF620` every frame, so it sets `gl_latched` and the watchdog skips one VSYNC-stall check after such an arm (without that it reset the bridge: a short frame and a phase jump every few seconds).

**First copy of 30 fps games (2560×1440 YUY2, `latency low`):** `par_*` in `genlock.c`; the method is described above `PAR_N`. No register in `0xD000`–`0xFFFF` depends on the picture, so it samples one line of the output from USB SRAM (`0x7800 + PAR_OFFS`, line 1437) after the end of the read (`par_wait()`), and now and then reads the last part of one output frame at half the pixel clock, so that this line shows the next input frame. That works at any read clock. Debug variables: `par_dbg_on` (the `first-copy` setting), `par_dbg_ok` (input timing, format and setting allow it), `par_dbg_adj` / `par_dbg_mot` (last SADs), `par_dbg_second` / `par_dbg_other` / `par_dbg_still` (results), `par_dbg_wrong` (second copies in a row, slide at `par_dbg_need`), `par_dbg_slides`, `par_dbg_missed`, `par_dbg_fast` (frames between probes while deciding), `par_dbg_max` (most frames between them), `par_dbg_ival` (the interval now; never a multiple of 5, see the source), `par_dbg_hints` (repeated output frames that started a probe), `par_dbg_hneed` (like `par_dbg_need`, after a hint). Probes are rare unless something suggests that the copy has changed (see *When to probe* in the source): 0.8 % of the frames with a steady 30 fps game or 60 fps content, 2 % with film (a fixed 16 frames: 6 %). With one picture held for 3 refreshes every 5 s, it is back on the first copy after ~19 output frames. Measured with an Intel iGPU source (1440p59.95, every picture twice): 12 of 12 stream starts on the first copy after ~1 s, no tears in the slide or after it; no slides with 60 fps or 3:2 film content. A test picture must not mark the copies in the bottom lines, or they aren't equal any more. With the FRC not dropping frames the tear-free window of `gl_dbg_target` is 0..16. Not tested: a real console, and sources with other blanking than CVT-RB.

**Fast SDRAM clock (2560×1440, `latency low`, SuperSpeed, `fast-sdram on`):** `sd_level` in `video_clock.c`. Off by default. `video_init()` reads the saved setting, because without it the SDRAM must not run above 210 MHz even for the test. At 282 MHz the whole frame can be read at 240 MHz while the input writes (MJPEG: 160 MHz), so neither the two speeds nor the switch back below are needed, only the freeze: 26.7 → 21.0 ms from scanout to the complete frame (1440p60), 23.8 → 21.1 ms (1440p50), MJPEG readout 27.1 → 23.3 ms.
  - *Which chips:* at every boot with the setting saved, PLL2 has to lock at both clocks, at least 7 taps in a row have to pass at 282 MHz, and the middle one ± 2 three times at 306 MHz (`video_sdram_calibrate_fast()`), else `sdram_dbg_cal[2].tap` = `0xFF` and it stays at 210 MHz. The test can't be made up for later (`fast-sdram on` without `--save`): with an HDMI input it is noise. If PLL2 doesn't lock at 282 MHz at a stream start, that stream and all others until the next boot use 210 MHz. If it doesn't lock at 210 (or 180) MHz either, the SDRAM stays off, no DMA starts and the host gets the NO SIGNAL screen; `status` shows `? MHz`, and the next input change or stream start tries again. If it doesn't lock at 210 MHz at boot, the tap sweep there is skipped (`sdram_dbg_cal[1].tap` = `0xFF`: the 180 MHz tap is used). (`0xD12B` bit 0 does show it: 0 at N = 2, far below the VCO range.) On the UltraSemi stick 10 pass, and the last ones fail at ~335 MHz.
  - *The clock is fixed while a stream runs.* `latency tearfree` during it only slows the read down; a stream started with `tearfree` runs at 210 MHz, also after a live switch to `low`.
  - *Read-out:* `rd_dbg_htot` 3350 = 367 MB/s instead of 3400 (361 MB/s): 21.0 → 20.7 ms. 3300 (372 MB/s, 20.3 ms) worked with an MS2130 on an Intel port, but an MS2131 behind a USB hub on an AMD one got only 369 MB/s through and fell back to 3400 after ~24 frames of every stream. 3250 tore a few frames in 500. An earlier start doesn't work: `gl_dbg_target` 5 instead of 8 (0.2 ms) was clean in a calm stream, but tore ~3 % of the frames near the top while the host read the status. On the MS2130 more than 382 MB/s doesn't get through, whatever `htot` asks for, and that is the stick, not USB: a bulk transfer straight from the SRAM ran at 457 MB/s on the same port. TX FIFO sizes, `GSBUSCFG0`/`1`, the payload size, the SDRAM clock and a faster VPLL (it only matters below 240 MHz) don't change it.
  - *Slow host:* after a run of late VSYNCs `rd_htot` goes to 3400 first (21.0 ms). After another one the whole frame is read at 160 MHz (`big_slow`), 24.3 ms, without a faster second part as at 210 MHz: that would ask for the same rate again. To simulate the first step, write 2636 to `rd_dbg_htot` and 600 to `vid_dbg_bw_fast`; for the second one, read variables over HID all the time (every few ms) as well.
  - *Time:* this read raises ~12 events per ms (see `usb_dbg_evt_max`), so the genlock's slow divisions run late in the frame, every 64 frames (`gl_big_setup()`), and a live latency switch computes its values before the VSYNC (`video_big_calc()`).
  - *Debug variables:* `sdram_turbo` (the `fast-sdram` setting), `sdram_dbg_cal[2]` (tap and window at 282 MHz, `0xFF` = not tested), `vid_dbg_big_turbo_raw` (fastest input for it, 252 MHz).
  - *Checked:* 0 wrong pixels in 1,350 frames in a row and 12 of 12 stream starts at 21.0 ms.

**Two-speed read (2560×1440, `latency low`, SuperSpeed, SDRAM at 210 MHz):** `rd_*` in `genlock.c`, described above `rd_dbg_mode`. The host gets the last line right when it is read, so the read-out time is latency. While the input writes frame N, it is read at 120 MHz (1440p60) or 160 MHz (inputs up to 202 MHz, e.g. 1440p50: `vid_dbg_big_fast_raw`); then frame N + 1, which is never shown, is kept out of the buffer (`0xF582` bit 3) and the rest is read at 240 MHz with `htot` 3350 (YUY2) or 160 MHz (MJPEG). YUY2 31.6 → 26.0 ms (1440p60, also at 20/15 fps) and 23.0 ms (1440p50); MJPEG depends on the picture, e.g. 23.5 ms and 20.5 ms. Probe and slide frames stay at 31.6 ms (0.8 % of the frames with a steady 30 fps game).
  - *USB:* 367 MB/s during the fast part. If the host takes less, the hardware stalls the output without losing data (see *Read-out* above for the most that got through), and each VSYNC comes late. After a run of late ones `rd_htot` goes to 3400, after another one `rd_dbg_now` goes one step slower, for the rest of the stream. To simulate the first step, write 2636 to `rd_dbg_htot`.
  - *Switching `htot` inside the picture:* high byte first (`rd_go_fast()`). A 16-bit write stores the low byte first, and if that makes a value below the current `htot` for a moment, the pixel counter can run past it: 3340–3380 gave incomplete and wrong frames, 3328 (`0x0D00`) 9 in 230, 3326 (`0x0CFE`) almost none.
  - *Going back* waits for the end of the USB frame (`0xF1AC`), since a host stall can delay it by several ms, and needs a long line because of how `htot` works (`rd_long_line`, *`0xF622`* in [registers.md](registers.md)).
  - *Debug variables:* `rd_dbg_mode` (bit 0 freeze, bit 1 fast read; 0 = off, 3 = default), `rd_dbg_div`, `rd_dbg_htot`, `rd_dbg_long`, `rd_dbg_now` (divider in use), `rd_dbg_ok`, `rd_dbg_frames`, `rd_dbg_slow`, and `rd_dbg_late` / `rd_dbg_forced` (should stay 0 on a fast host).
  - *Checked* with an Intel iGPU source: 0 wrong pixels in 1,200 (1440p60) and 1,500 (1440p50) frames, 0 bad frames in 6,000 with 9 late ones from host stalls. A constant 160 MHz read of a 1440p60 input ([#10](https://github.com/columna1/open-ms2130/issues/10)) doesn't work at 210 MHz, see *Read and write at the same time* in [registers.md](registers.md).
  - *The 8051 code* itself is not in the pixel path: how fast it runs only decides how promptly the clock is switched (~0.1 ms at most on average). `hdmirx_poll()` took ~1.5 ms in one go, so it now lets the genlock run in between.

**Live EDID:** presets are generated by `open-ms2130-ctl` (`build_preset()`), so the firmware only holds the built-in table. `edid set` stages 256 bytes over HID `0xA3`, reads the staging buffer back, applies, then compares the live EDID RAM with what it sent. The HPD low pulse is counted down in `hdmirx_poll()` (`EDID_HPD_LOW_POLLS`, ~600 ms), so it never blocks EP0. Expect the source to drop TMDS briefly, and with a mode change, a short NO SIGNAL. Debug variables: `edid_dbg_src` (0 built-in / 1 uploaded / 2 saved), `edid_dbg_saved`, `edid_dbg_last_result`, `edid_dbg_applies`, `hdmi_dbg_hpd_hold` (polls left with HPD low), `hdmi_dbg_edid_loads`. Run `edid-decode --check` on any new preset (`edid export`) and on the built-in EDID (`edid get`): all of them pass. Their VCDB sets QS = 1, so sources state the RGB range in the AVI Q bits; without it a Pi 5 forced to the non-default range sent Q = 0 and the range could not be detected.

**FRC mode** (≤ 1080p; for 2560×1440 see above)**:** the firmware boots in tear-free double-buffer mode (unless a different default was saved with `latency low --save`), which is right for OBS and recording. llmon switches to single-buffer low-latency while it runs, toggles with `L`, and restores the previous mode on exit. To measure the difference, compare `capture age` in llmon's title bar (about one frame, ~17 ms at 60 Hz). Look for a tear line in fast horizontal motion in low-latency mode, and check that tear-free mode has none.
Bandwidth: output fps comes from the live timing generator (`480 MHz / (0xF006+1) / (htot × vtot)`, so it shows the real cadence even when a 30 fps mode was committed), YUY2 frames are `w × h × 2`, and MJPEG frame sizes come from the encoder's `0xF829` counter, sampled at 10 Hz (average/peak over ~1 s). Bytes include the 12-byte UVC header per 30 KB payload.
Check it first when "llmon shows the wrong thing": it tells you whether the firmware thinks HDMI is locked, what it measured, and what the host committed.

### Sharing the Windows HID interface

Windows allows multiple clients to open the same HID interface. A second SET_REPORT can replace a pending reply before GET_REPORT reads it. To coordinate with the CLI, clients such as llmon can use the same named mutex within a Windows session.

1. Start with the SetupAPI HID interface path (`DevicePath`). Convert ASCII A–Z to lowercase and omit the terminating NUL.
2. Start the hash at `14695981039346656037`. For each UTF-16 code unit, XOR it into the hash, then multiply by `1099511628211` modulo 2^64.
3. Append the hash as 16 lowercase hexadecimal digits, including leading zeros, to `Local\open-ms2130-hid-`.
4. Acquire the mutex before the first SET_REPORT and hold it through the last GET_REPORT of a command, including any verification. Release it before sleeping between polls. The CLI waits up to three seconds and accepts ownership after an abandoned wait.

Run `make ctl-win-test` with MinGW and Wine, or `make ctl-win-test WINE=` in MSYS2, to test locking and simulated reply collisions.

### Key Live-Debug Registers

| Subsystem | Registers | Healthy Live State | What to Check When Broken |
| :--- | :--- | :--- | :--- |
| **Output Pixel Clock & VPLL** | `0xF006`, `0xD145`, `0xD148..0xD14B`, `0xD156` | `0xD156 == 0x07` (locked); `VPLL == 2 × (480 MHz / (0xF006 + 1))` (`D145=2/3/4` for `F006=0x02/0x05/0x0B`) | If `0xD156 != 0x07`, VPLL failed to lock. If `VPLL != 2 × pclk`, MJPEG will squish vertically or slip MCUs. |
| **Output VSYNC / Timing Gen** | `0xF620`, `0xF622..0xF625` | Writing `0xF620 = 0x01` self-clears to `0x00` within `16.7 ms` (60 Hz) | If `0xF620` stays `0x01` after `50 ms`, the output timing generator or bridge clock is stopped. |
| **Video Bridge & Format Mux** | `0xF04C`, `0xF04D`, `0xF007`, `0xF050`, `0xF00B`, `0xF00C` | Streaming YUY2: `F04C=0x01`, `F04D=0x60`, `F007=0x03`, `F050=0x00`, `F00B=0xFF`, `F00C=0x01`. Streaming MJPEG: `F04C=0x03`. | `F04C` bit 1 (`0x02`) selects MJPEG vs YUY2 and **must** be set before `0xF120 = 0x89`. |
| **Video Packetizer (`0xF12x`)** | `0xF120..0xF12F` | Streaming: `F120=0x89`, `F121=0x07`, `F124..F127=00 F0 00 78`, `F128..F129=30 F8`, `F12A=0x00`, `F12C=0x0C` | Idle/stopped: `F120=0x80`. If streaming has `F120=0x89` and `F620` clears, but host sees `0 fps`, EP 7 / `0xF120` is deadlocked. |
| **Built-In Test Patterns** | `0xF6E9`, `0xF6EA` | `F6E9=0x00` (live HDMI) | Write `F6EA=0x01; F6E9=0x01` (color bars) or `F6EA=0x05; F6E9=0x01` (grid) live to separate HDMI RX issues from output/MJPEG/USB issues. |
| **HDMI RX Lock & Timing** | `0xE088`, `0xE09C`, `0xE14E..0xE171`, `0xE160..0xE163` | `E088 & 0x07 == 0x07` (H/V/DE locked), `E160` = 24 MHz ticks per frame (`400000` @ 60 Hz) | Check `E14E`/`E150` (`Htotal`/`Hactive`) and `E168`/`E170` (`Vactive`/`Vtotal`) when debugging new input resolutions. |
| **HDMI Audio & Packetizer** | `0xE25C..0xE25D`, `0xE260`, `0xF100`, `0xE390`, `0xE394` | Active audio: `F100=0x05`, `E25C ≈ 0x0100` (half-full FIFO), `E260` bits 10:1 = `0` (unmuted) | `E25C >= 0x01F0` indicates latched HDMI audio FIFO overflow (requires muted FIFO reset pulse on `0xE240`/`0xFC3B`). |

### Debug Tool (`ms2130_reg` in llmon) & Watchdog Counters
`ms2130_reg` (built from `llmon/tools/ms2130_reg.c`: `cc -O2 tools/ms2130_reg.c -o build/ms2130_reg $(pkg-config --cflags --libs libusb-1.0)`) talks to the HID interface and works while llmon/OBS are streaming:
```bash
ms2130_reg dump F120 20                      # XDATA hex dump (address and length are hex)
ms2130_reg vidstat ~/projects/open-ms2130/build   # decoded 0xF120 packetizer + firmware/watchdog variables
ms2130_reg usbstate                          # DSTS, EP5/EP7 DEPCMD, decoded EP7/EP5 TRB rings (needs 0xD5/0xD9 ops)
ms2130_reg dwc3reg C800 80                   # raw DWC3 registers;  dwc3mem FA00 100 = event buffer
```
`vidstat` resolves variables from the build directory (`.map` for globals, `.rst` for statics), so it must point at the build that is **actually flashed**.

Watchdog debug variables in `src/video.c` (find addresses with `grep wd_dbg build/open_ms2130.map`):
- `wd_dbg_pulse_cnt` / `wd_dbg_rearm_cnt` / `wd_dbg_vsync_cnt`: wrap-around counts of phase-0 `0xF12A` pulses, phase-1 full EP7/`0xF120` re-arms, and `0xF620` VSYNC-stall bridge resets. Read them before and after a stress run. `wd_dbg_snap[34]` holds the state at the first VSYNC-stall since boot (ticks since start, `0xF006`, `0xD156`, `0xF58E`, `0xF04C`, `0xF050`, `0xF007`, `0xF04D`, `0xF00B`, `0xF00C`, `0xF120`–`0xF137`) once `wd_dbg_snap_n` = 1; write `wd_dbg_snap_n` = 0 to capture the next one. Find the addresses in `build/open_ms2130.map`, and only write variables at addresses from the map of the build that is actually flashed.
- `wd_dbg_force`: write `1` (force a phase-0 pulse) or `2` (force a phase-1 full re-arm) with `ms2130_reg write <addr> 02` to exercise recovery paths on demand during a live stream.
- `vid_dbg_start_trb` / `vid_dbg_start_cnt[2]`: DWC3 TRB chosen by the last `video_stream_start()` and how many starts used TRB0/TRB1 (packetizer phase alignment).
- `vid_dbg_pwr_save` (default 1) / `vid_dbg_pwr_gated` / `vid_dbg_pwr_downs`: idle power gating of the video pipeline (see `video_power_down()` and registers.md "Idle power gating"). Write `vid_dbg_pwr_save = 0` to keep the pipeline running for A/B power measurements. It takes effect on the next stream start, and writing 1 re-gates on the next idle watchdog tick. Don't write `vid_dbg_pwr_gated` directly: the flag would no longer match the hardware.
- `vid_dbg_flushes`: post-stop packetizer flushes started (see `0xF12A` in registers.md). `vid_dbg_flush_ms` (default 20): minimum hold when a stream start ends a flush early; writable for experiments.
- `hdmi_dbg_avi_q` / `hdmi_dbg_avi_vic`: AVI RGB quantization bits (`0xFF` = DVI) and VIC that select the CSC input range (`hdmirx_rgb_full_range()`: explicit Q wins, else VIC > 1 = limited CE timing, VIC 0/1 and DVI = full). Also in status page 13 / `open-ms2130-ctl`.
- `hdmi_dbg_stalls`: relocks because the AVI InfoFrames stopped for ~1 s with the TMDS clock still there (`hdmirx_link_stalled()`; at most 3 in a row). Counts up when a source restarts its signal at the same clock and the receiver loses the data.
- `hdmi_dbg_no_frames`: `1` = the TMDS clock is there but no frames come in, shown as OUT OF RANGE (`hdmirx_watch_frames()`). Typical cause: a source sending more than 340 MHz (4K60 at 594 MHz), whose clock line runs at a quarter of the bit rate and looks like 1080p60. Back to `0` with the first InfoFrame, or after a few changes of the input timing registers.
- `hdmi_dc` / `hdmi_lock_clk` / `hdmi_settle_polls` (static in `src/hdmirx.c`, addresses in `build/hdmirx.rst`): deep-colour mode programmed into PHY reg `0x03` (`0` = 8 .. `3` = 16-bit, `0xFF` = unlocked), the CKM rate of the last PHY lock, and the polls left until the follow-up relock. Writing `0xFF` to `hdmi_last_band` forces a PHY relock on the next poll. Re-read the address after every build: adding a variable moves the others.
- `dwc3_dbg_cmd_timeouts` / `dwc3_dbg_to_ep` / `dwc3_dbg_to_cmd`: DEPCMDs whose CmdAct never cleared within 50000 polls (each one blocks the main loop, EP0 and HID for ~1 s). `dwc3_dbg_max_*`: slowest completed command.
- `sdram_dbg_cal[3]`: results of the SDRAM read-delay sweep (`video_sdram_calibrate()`) at 180, 210 and 282 MHz, 6 bytes each: the tap it chose at boot (`0xFF` = not tested or no tap passed; at 180 MHz stock's defaults then), the length of the passing run it is centred in (`0xFF` = not tested), and 4 bytes with the per-tap result (tap n = bit n & 7 of byte n >> 3). `vidstat` prints them as a `+`/`.` map next to the live `0xF5C1`. Noisy video that looks the same at every input rate, with errors in 2-pixel words, means a bad tap: try others live with `write F5C1 <tap>; write F5CF 82; write F5CF 02` (`0xF5CF` reads `0x02` while running). The boot map only applies while every un-gate does the full SDRAM power-up in `video_power_up()`; see `0xF5C1` in registers.md.
- `aud_dbg_stalls` (MS2130S): times the audio stream stood still without an event and was restarted (`audio_stall_poll()`).
- `usb_dbg_stalls`, `usb_dbg_stall_len`, `usb_dbg_stall_restarts` (MS2130S, `uvc_stall_poll()`): times a live stream sent nothing for 0.4 s (the audio is then restarted), how long the last one took (0.1 s units), and how often video and audio were both restarted because it still stood still after 0.7 s. `usb_dbg_stall_regs` (DSTS 0.1 s earlier, DSTS, DCTL, GSTS, GDBGLTSSM, GDBGLNMCC, GDBGBMU, GDBGEPINFO0/1, GEVNTCOUNT), `usb_dbg_stall_trbs` (24 words from `0xF830`) and `usb_dbg_stall_pkt` (`0xF720..0xF737`) are the state during the last one. `usb_dbg_pipectl`: `GUSB3PIPECTL` as the core reset left it.
- `usb_dbg_evt_max`: most events found waiting in the DWC3 event buffer (write 0 to restart). It holds 64, and when it overflows USB is dead until a replug. While video streams, EP 7 raises a (meaningless) XFERNOTREADY for about every 30 KB payload: 8 per ms at 1080p60 YUY2, up to 12 at 2560×1440. So the main loop must not go without `usb_hid_poll()` for more than ~5 ms. Code that takes milliseconds calls `usb_hid_drain()` in between: it only takes those events out and handles nothing, so it is safe anywhere. The MS2130S also has EP 5 events during its longer video starts: there `usb_hid_drain()` moves all other events to a queue of 32 (`usb_dbg_evq_lost` counts any that did not fit). Seen: ~22 while the HDMI input changes its mode during a 1080p60 YUY2 stream.
- `aud_dbg_end_timeouts`: EP 5 async End Transfers whose EPCMDCMPLT never arrived (cleared by `audio_watchdog_poll()` after ~500 ms).
- Audio clock lock at 48 kHz (`src_*`, `pkt_*`, `edge_*` in `src/audio.c`): `src_dbg_lock` (1 = the device clock follows the source and the ASRC is bypassed; else the servo below runs), `src_dbg_q` (source against the crystal, 16.8 = 1 ppm), `src_dbg_phase` (device minus source, 744661 = 1 sample; adding to it moves the phase), `src_dbg_n` (readings, 255 = settled), `src_dbg_k4` (quarter TMDS clocks per pixel), `src_dbg_resets` (measurements started), `pkt_dbg_long` / `pkt_dbg_short` (USB packets of 49 / 47 samples), `pkt_dbg_miss`, `pkt_dbg_wild` (errors of more than a packet, dropped instead of corrected), `edge_dbg_moves` (times the phase was moved away from where the clocks meet), `edge_dbg_row` (moves without 2 s of calm in between; 3 = the audio itself repeats samples, e.g. 24 kHz sent as 48, and there is only one move a minute). `aclk_dbg_on` = 3 switches the lock off for comparisons. Check with a tone whose period fits 48 samples (8 kHz left, 3 kHz right): every sample must equal the one 48 before.
- Audio clock servo (`aclk_*` in `src/audio.c`, run from `audio_watchdog_poll()` at ~10 Hz): `aclk_dbg_on` (1 = source lock or servo, default; 3 = servo only; 0 = nominal 64/625 divider; 2 = manual: `aclk_dbg_idx` picks the `aclk_n`/`aclk_m` pair, to check a pair's ppm with a tone capture), `aclk_dbg_idx` (pair in use, 5 = nominal), `aclk_dbg_err` / `aclk_dbg_errf` (device minus host samples since the stream start, and its low-pass, in crystal clocks × 16: **8000 = one sample**; + = the FIFO after the ASRC is filling; settles at ~+35 samples with a +40 ppm crystal, the FIFO has ~±180), `aclk_dbg_d` (last interval's crystal − host time in clocks; within ±2 ticks of 0), `aclk_dbg_shift` (gain, 12 ≈ 2 ppm per sample) / `aclk_dbg_fshift` (low-pass, 4), `aclk_dbg_per` (tick period in clocks, `11265`; 0 stops the error integration), `aclk_dbg_skips` (intervals rejected: no SOF edge within 200 DSTS reads, or a reading > 2 ticks + 0.4 % off, e.g. SOFFN frozen while the SuperSpeed link idles in U1/U2 without a stream, or wrapped after a > 2 s main-loop gap), `aclk_dbg_uf` / `aclk_dbg_tk` (calibration sums: µframes and ticks of intervals ≤ 0.5 s; read differences, don't zero them byte by byte while it runs). Crystal vs host = `tk × per / (uf × 3000) − 1`; measure with a UAC stream open (the link must stay in U0).

All of these are shown by `ms2130_reg vidstat <build_dir>`. A healthy stress run leaves every counter except `vid_dbg_start_cnt` at 0.

### Measuring Power (ChargerLab KM003C)
With the stick plugged in through a KM003C whose data port is connected to the host, the kernel `powerz` hwmon driver exposes VBUS: `in0_input` (mV) and `curr1_input` (mA) in the `/sys/class/hwmon/hwmon*` whose `name` is `powerz`. Average for a few seconds (the value updates roughly once per second). Every HID access (including `ms2130_reg`/`open-ms2130-ctl`) resumes the USB link from autosuspend for ~2 s, which adds ~29 mA, so wait ~4 s after the last access before sampling (`/sys/bus/usb/devices/<port>/power/runtime_status` should be `suspended`). Reference, locked 1080p60 source: 100 mA idle (gated), 129 mA UAC only, 180 mA 1080p60 YUY2, 65 mA NO SIGNAL streaming, 34 mA idle with no HDMI signal, 35 mA idle with `hpd on-stream`.

### Firmware Gotchas Found on Silicon
- **XINIT:** SDCC's stock startup copies initialized `__xdata` variables with `movx @r0` paged by P2; the MS2130 core does not page `@Ri` through P2, so the copy lands in XDATA `0x00xx`. `main()` calls `xinit_fixup()` first to redo it with `movx @dptr`. Check with `ms2130_reg codeverify build/open_ms2130.ihx` (code RAM) and by comparing `dump 140C 80` with the XINIT bytes right after boot.
- **Async End Transfer:** never busy-wait on `ENDTRANSFER | CmdIOC` (EP 5 Isoch never clears CmdAct); wait for EPCMDCMPLT via the `*_ep_ending` flags.
- **Packetizer phase:** see `0xF134`/`0xF136` in [registers.md](registers.md).
- **HID polling during a long main-loop block** (e.g. a 1 s DEPCMD timeout) makes host control transfers time out and can leave EP0 dead until replug; keep the main loop non-blocking.

### Live-Poking Tip
You can test register hypotheses (e.g. VPLL dividers, `0xF039` CSC bits, `0xF6E9`/`0xF6EA` patterns, `0xF62E..0xF651` active windows) directly via HID writes *without* reflashing, then bake verified values into C once confirmed on silicon.

---

## 4. Verification & Stress-Test Suite

### 1. Inspect Enumerated Formats & Controls
```bash
v4l2-ctl -d /dev/video0 --list-formats-ext
v4l2-ctl -d /dev/video0 --list-ctrls
```
Verify both `YUYV` and `MJPG` enumerate the 11 sizes (`1920×1080` … `640×480`; 111 intervals at SuperSpeed, 84 at High-Speed), and Processing Unit controls (`brightness`, `contrast`, `saturation`, `hue`, `backlight_compensation`) are present.

### 2. Verify Steady-State FPS, Payload Size & Zero Errors
```bash
v4l2-ctl -d /dev/video0 --set-fmt-video=width=1920,height=1080,pixelformat=YUYV --set-parm=60
v4l2-ctl -d /dev/video0 --stream-mmap=4 --stream-count=60 --verbose
```
Check that:
- `bytesused` is exact (`4147200` for 1080p YUYV, `1843200` for 720p, `1572864` for 1024×768, `614400` for 640×480).
- `delta` is stable (`~16.67 ms` @ 60 Hz, `~8.33 ms` @ 120 Hz) with zero `(error` flags.

The whole list in one go (~8 min at SuperSpeed): `tools/uvc_mode_matrix.py /dev/video0 [filter]` streams every listed format × size × rate and checks frame count, measured fps (±3 %), error flags, exact YUY2 sizes and that every JPEG decodes. Run it at both link speeds (`open-ms2130-ctl usb2 on`, replug) after any timing, descriptor or packetizer change. Frame-rate cadence: `tools/pi_kms_pattern.py` `pat counter` (the Pi page-flips a 16-bit counter every vblank) and check the counter steps per captured frame (30 fps from 60 Hz → always +2, no top/bottom mismatch = no tearing).

### 3. Validate MJPEG Bitstream Integrity (SOI/EOI & Zero Decode Errors)
Capture 30 MJPEG frames and verify every JPEG frame decodes with zero `ffmpeg` warnings/errors:
```bash
v4l2-ctl -d /dev/video0 --set-fmt-video=width=1920,height=1080,pixelformat=MJPG --set-parm=60
v4l2-ctl -d /dev/video0 --stream-mmap=4 --stream-count=30 --stream-to=/tmp/test.mjpg
python3 -c '
import subprocess
buf = open("/tmp/test.mjpg", "rb").read()
parts = buf.split(b"\xff\xd8\xff\xdb")[1:]
clean = 0
for i, p in enumerate(parts):
    jpg = b"\xff\xd8\xff\xdb" + p
    e = jpg.find(b"\xff\xd9")
    if e != -1: jpg = jpg[:e+2]
    open("/tmp/f.jpg", "wb").write(jpg)
    r = subprocess.run(["ffmpeg", "-y", "-v", "warning", "-i", "/tmp/f.jpg", "-f", "null", "-"],
                       capture_output=True, text=True)
    if not r.stderr.strip(): clean += 1
    else: print(f"frame {i} ({len(jpg)} B): {r.stderr.strip()}")
print(f"SOIs={len(parts)}/30, CLEAN={clean}/{len(parts)}")
'
```
Decode a frame to PNG (`ffmpeg -y -i /tmp/f.jpg /tmp/check.png`) and visually inspect for pillarboxing/letterboxing, aspect ratio, color accuracy, and sharpness.

### 4. Stress-Test `MJPG ↔ YUYV` & Multi-Resolution Mode Switching
Always test rapid back-to-back switching across formats and resolutions (`1080p60 MJPG ↔ 1080p60 YUYV`, `720p60 MJPG ↔ 720p120 YUYV`, `1024×768`, `640×480`), plus live `backlight_compensation=0/1` toggling:
```bash
v4l2-ctl -d /dev/video0 -c backlight_compensation=0
v4l2-ctl -d /dev/video0 -c backlight_compensation=1
```

### 5. Verify UAC Audio Continuity (Simultaneous with Video)
Find the `open-ms2130` ALSA capture card with `arecord -l`, then record while streaming video and switching modes:
```bash
arecord -D plughw:<CARD>,0 -f S16_LE -r 48000 -c 2 -d 5 /tmp/test_audio.wav
```
Check 10 ms chunks (`1920 B` each) for unexpected all-zero silent dropouts or clipping.

### 6. Validate Scaling & Placement
Pixel-exact 1:1 paths (e.g. `1080p` → `1080p`, `1440p` → `2560×1440`): the Pi draws `pat hash` (gray, a function of x and y) and `tools/check_hash.py capture.yuyv W H [X0 Y0]` counts every pixel more than 3 codes off (0 expected; a half-width store or bad SDRAM reads show up at once). Tearing: `pat counter` draws the frame counter in 16 strips from the first to the last line; `v4l2-ctl … --stream-to=- | tools/check_counter.py - W H --quiet` reports torn frames, where they tore and the counter steps (it reads frames from a pipe, so long 1440p runs need no disk).
With the Pi drawing `pat geom` (1-px border + fiducial squares) at each input mode, capture raw YUYV and run `tools/geom_check.py capture.yuv OUT_W OUT_H IN_W IN_H`: `dy`/`dx` are each fiducial edge's error from ideal in output pixels (0 or ±1 rounding for non-integer ratios). Cover 1:1, pre-scaler downscales (`1080p` → `720p` / `640×480`, `4K30` → `1080p`) and post-scaler upscales (`720p` / `1024×768` → `1080p`), and compare patch chroma (`pat patches`) between a 1:1 and a scaled capture.

### 7. Validate EDID Changes
Whenever editing `edid_256` in `src/hdmirx.c`, dump the 256-byte array and run:
```bash
edid-decode /tmp/edid.bin
```
Require **0 errors and 0 warnings** (including both block 0 and block 1 checksums and CEA-861 DTD offsets).

---

## 5. Common Failure Signatures & Triage

| Symptom | Likely Root Cause | Where to Look |
| :--- | :--- | :--- |
| **USB gone until a replug** (host: `device not accepting address`, `error -71`), e.g. when the input changes its mode during a YUY2 stream | DWC3 event buffer overflow: the main loop was busy for more than ~5 ms | `usb_dbg_evt_max` in a mode with a lower data rate, where USB survives. Call `usb_hid_drain()` in the slow code (see above) |
| **0 fps / black screen after mode switch** | `0xF120` / DWC3 EP 7 deadlock or `0xF620` VSYNC stall | Run `ms2130_reg vidstat <build>` and `usbstate`. `F130 != 0` with `F134` frozen mid-buffer = USB-side wedge (phase-0 `0xF12A` pulse fixes it). `F130 = 0` with `F134 = 0x000C` = packetizer never saw a frame start (needs phase-1 re-arm; a host STREAMOFF/STREAMON also clears it). Check the `wd_dbg_*` counters to see whether the watchdog is escalating. |
| **MJPEG 2× vertical squish or 5 JPEGs/frame** | `VPLL` not running at `2 × output_pixel_clock` (e.g. `172 MHz` for `160 MHz` 1080p60) | Read `0xF006`, `0xD145`, `0xD148..0xD14B`, `0xD156`. Ensure `video_apply_pixel_clock()` sets VPLL = `960 MHz / (F006 + 1)`. |
| **MJPEG crisp top half, green/slipped bottom half** | `VPLL` slightly off `2.000×` or `0xF80A..0xF80B` MCU count wrong | Verify fractional VPLL (`2560 MHz` VCO) and `mcu_m1 = (w * h) / 128 - 1`. |
| **MJPEG colors look washed out** | MS2130 outputs BT.601 limited-range YCbCr (`16..235`); viewer decoded as full-range `0..255` or double-compressed `YUVJ422P → YUV420P` | Measure raw Y percentiles with `ffmpeg -pix_fmt yuv422p`; ensure viewer does not double-compress range. |
| **`v4l2-ctl` control returns `Broken pipe` (EPIPE)** | EP0 STALL — control selector missing from `UVC_SET_CUR` / `UVC_GET_*` whitelist | Check `src/usb_hid.c` `USB_IF_UVC_VC` handler and `src/uvc.c` `uvc_pu_get()`/`uvc_pu_set()`. |
| **Audio silent or clicking after HDMI mode switch** | Latched HDMI audio FIFO overflow (`0xE25C >= 0x01F0`) or DWC3 Isoch EP 5 Bus Expiry | Check `0xE25C`, `0xF100`, `audio_poll_rate()`, and `dwc3_ep_isoch_in_kick_hw_ring()`. |
| **Loud noise from the capture audio or the 3.5 mm jack** | The source sends compressed audio (Dolby Digital, DTS). The built-in EDID and the one passed on from HDMI OUT only offer 2-channel LPCM, so it takes a custom EDID that lists those formats (or a source forcing bitstream), and the firmware doesn't detect it | Set the source's audio output to PCM / stereo, or load an EDID without those formats |
| **Speckle noise along gradients, same at every input rate; errors in 2-pixel words carrying data from other lines** | SDRAM read-delay tap (`0xF5C1`) inside a bad window for this chip, or the SDRAM brought up differently from boot (clock-only restart) | `vidstat` `sdram tap` / pass map; sweep taps live (see `sdram_dbg_cal` above). `video_sdram_calibrate()` should pick the centre of a passing run. |
| **Wide input (`1440p60` / `4K30`) garbled/rolling** | Exceeds MS2130 pre-scaler/SDRAM write rate (`~160 Mpx/s`) | Ensure `0xF038` bit 5 is set and `mem_w <= in_w / 2` (`pre_h >= 2.0x`) in `video_configure_scaler()` (≤ 1080p outputs; the 2560×1440 modes need the SDRAM at 210 MHz instead: `vid_dbg_pll2_fast`). |
| **2560×1440: everything right of x = 2048 grey or wrong** | Pre-scaler shrinking horizontally into a store wider than 2048 px | `vid_dbg_mem_w` must be ≤ 2048 whenever `mem_w < in_w` (`video_calc_geometry()`). |
| **2560×1440: a tear line, or one moving through the picture** | Genlock not locked (`gl_dbg_state` ≠ 2, no `0xE160` changes, or n = 0), or at the top: the read starts before the write (target too early for this source) | `vidstat` genlock lines; `gl_dbg_log` should stay within ±200 us. Sweep `gl_dbg_target` with `check_counter.py` for a new source timing. |
