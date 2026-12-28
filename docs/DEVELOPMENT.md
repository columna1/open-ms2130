# Developing, Debugging & Testing `open-ms213x`

This guide documents the complete workflow, tools, live-register debugging techniques, and verification recipes used to develop and test `open-ms213x` on live MacroSilicon **MS2130**, **MS2131**, **MS2130S** and **MS2131S** silicon.

**Which board a section is about:** the MS2131 runs the MS2130 firmware plus its outputs (`src/hdmitx.c`, `src/codec.c`), and the MS2131S runs the MS2130S firmware plus the same outputs. So what is said about the MS2130S here also applies to the MS2131S, and the parts on SDRAM clocks, genlock and `2560×1440` are about the MS2130 and MS2131. In the code, `BOARD_MS2130S` is set for both S chips, and `src/board.h` says what a board has (`HAS_HDMI_OUT`, `HAS_CODEC`). What differs on the S chips is in [MS2130S.md](MS2130S.md).

---

## 1. Prerequisites & Tools

### Required Toolchain
- **SDCC 4.2.0 or newer** — 8051 C compiler (`--model-large`); the build also runs its `sdas8051` assembler directly (`SDAS=` to override). Code size of the MS2130 / MS2131 / MS2130S / MS2131S build: 55,842 / 59,825 / 50,691 / 54,877 B with 4.6.0 and 57,026 / 61,148 / 51,959 / 56,468 B with 4.2.0, of the 64,512-byte limit; releases are built with 4.6.0.
- **Python 3** — used by `tools/pack_fw.py` and test scripts
- **libusb-1.0** development files, for our flasher (`make flash-tool`) and `open-ms2130-ctl` (not for their Windows builds, `make flash-tool-win` and `make ctl-win`, which need mingw-w64)
- **[`ms213x_flash`](https://github.com/steve-m/ms213x_flash)** — USB HID SPI NOR flasher (`ms213x_flash -r` / `-w`), an alternative without a board check

### Recommended Linux Testing & Debug Tools
- **`v4l2-ctl`** (`v4l-utils`) — UVC format/control inspection, frame-rate & `bytesused` verification
- **`ffmpeg`** — MJPEG bitstream validation (`-v warning -f null -`) and PNG frame dumps
- **`arecord`** (`alsa-utils`) — UAC 1.0 audio capture & dropout/silence checking
- **`edid-decode`** — strict verification of the built-in EDID (`open_ms2130_edid` in `src/hdmirx.c`) and of the presets
- **USB HID Register Tool** (any 8-byte feature-report client talking to HID Interface 4 Report ID 1 using `0xB5`/`0xB6`/`0xC5`/`0xC6` — see [docs/registers.md](registers.md))

---

## 2. Build, Memory Budget & Safety Rules

### Building & Verifying the Image
```bash
make clean all
```
This compiles all `src/*.c` modules with SDCC to `build/raw/*.asm`, assembles them with `sdas8051` (for the listing), makes the assembly of all modules smaller together with `tools/outline.py` (result: `build/*.asm`), assembles that, links `build/open_ms2130.ihx`, packs `build/open_ms2130.bin` with the `3C C3` header and checksums, and runs `tools/pack_fw.py --verify`. The verify step also checks the two pieces of code at fixed addresses (`PACK_CHECK` in the Makefile, see [Restart through the ROM's flash loader](#restart-through-the-roms-flash-loader)).

### Continuous integration
GitHub Actions runs **Firmware and host tests** for pull requests and pushes to `main`. To reproduce the checks in a clean checkout with SDCC, Python 3, Clang, pkg-config and the libusb-1.0 development files installed, run

```bash
make CC=clang ctl flash-tool test flash-test ctl-test
make BOARD=ms2130 verify
python3 tools/stack_depth.py build --summary MS2130
make BOARD=ms2131 verify
python3 tools/stack_depth.py build-ms2131 --summary MS2131
make BOARD=ms2130s build-ms2130s/open_ms2130.ihx
python3 tools/stack_depth.py build-ms2130s --summary MS2130S
make BOARD=ms2130s test-boot
make BOARD=ms2131s build-ms2131s/open_ms2130.ihx
python3 tools/stack_depth.py build-ms2131s --summary MS2131S
make BOARD=ms2131s test-boot
make ctl-win flash-tool-win WIN_CC="x86_64-w64-mingw32-gcc -Werror"     # needs mingw-w64
```

CI builds all four boards in two parallel jobs, one per compiler. Ubuntu 24.04 supplies SDCC 4.2.0 for minimum-version compatibility. The release job uses the checksum-verified upstream SDCC 4.6.0 archive. Run the firmware commands above with each version on `PATH` to reproduce both reports. The **Firmware and host tests** check requires both jobs to pass.

The repository variable `BUILD_RUNNER` (Settings → Secrets and variables → Actions → Variables) sends these two jobs to a self-hosted runner with that label. Delete the variable to go back to GitHub's runners, for example when that machine is off: jobs for a runner that isn't there just wait.

Each passing run keeps its builds for 30 days as downloads on the run's summary page, including runs for pull requests. `open-ms2130-firmware` holds the SDCC 4.6.0 firmware for all four boards, `open_ms2130.bin`, `open_ms2131.bin`, `open_ms2130s.bin` and `open_ms2131s.bin`, with `SHA256SUMS`. `open-ms2130-ctl.exe` and `open-ms2130-flash.exe` are the Windows control and flash tools from the compatibility job. GitHub asks you to sign in before downloading.

All host simulations run once, in the compatibility job. Each board gets its own firmware build, checksum verification and stack check. The release job also boots the MS2130S and MS2131S in the simulator (`test-boot`). The stack check fails if the call graph is incomplete, the linker report is missing stack information or estimated use exceeds the available bytes. CI never flashes a device.

The Actions run summary groups reports by SDCC version and shows the packed image size and each board's memory budget. Code flash excludes the image header and checksums. Internal RAM includes the allocated bytes in the linker map plus the estimated peak stack, so the stack row is already counted. Free internal RAM can be fragmented or outside the direct address range. Compare results from the same SDCC version because compiler versions produce different layouts.

### Coding Guidelines
These rules are for everyone who changes this code, people and coding agents alike. Read them before the first edit, and go through the [checklist](#checklist-for-a-change) before you call a change done. "Must" and "never" have no exceptions other than the ones named here. If you need another one, say so in the pull request, with the reason and the measured numbers.

The order of priorities is: **it works on the stick, the main loop stays fast, the code is easy to maintain, the image is small.** Flash is scarce (the MS2131 build with SDCC 4.2.0 has the least left), but never trade one of the first three for a few bytes.

#### 1. Look for what is there before you write something new
- **Never write a second version of something.** Search first, for the register address, the constant and the task: `grep -rn "0xEF80\|InfoFrame" src/`. If a function does nearly what you need, extend it or give it a parameter.
- Use these helpers. Don't write your own version of them:

| Task | Use | In |
| :--- | :--- | :--- |
| Registers, little-endian values in buffers | `XREG()`, `XREG16()`, `XREG32()`, `LE16()`, `LE32()` | `ms2130_regs.h` |
| A fixed register sequence | a `regop_t` table and `run_table()` | `hw.h` |
| Wait for status bits, wait a time, start a PLL | `reg_wait()`, `delay_10us()`, `delay_ms()`, `pll_start()` | `hw.h` |
| Wait and keep USB served | `delay_ms_approx()` | `hdmirx.h` |
| Keep USB's event buffer from overflowing in a long calculation, or in flash work under a request handler | `usb_hid_drain()`, `usb_hid_drain_long()` | `usb_hid.h` |
| Difference of two 32-bit values | `u32_abs_diff()` | `hw.h` |
| Measure time | `dwc3_uframe()` | `dwc3.h` |
| 32-bit registers of the HDMI receiver | `dwc_hdmi_read32()`, `dwc_hdmi_write32()`, `dwc_hdmi_mod32()` | `hdmirx.h` |
| "Has an AVI InfoFrame arrived?" (not MS2130S) | `gl_avi_event()` | `video.h` |
| Test pattern, blank, JPEG tables on every board | `video_common.c` | `video_common.h` |
| Data stage of a control request | `ep0_begin()`, `ep0_put*()`, `ep0_end()` | `usb_hid.h` |
| Limits of a valid input (clock, frame period) | `HDMI_CLK_RAW_MIN`, `HDMI_FRAME_TICKS_MIN` / `_MAX` | `hdmirx.h` |
| Start or end of a firmware image in the flash | `FLASH_MAGIC0`, `FLASH_MAGIC1`, `FLASH_HEADER_LEN` | `flash_update.h` |
| CRC-16, "is this flash area erased?" | `settings_crc16()`, `spi_flash_is_filled()` | `settings.h`, `spi_flash.h` |
| What both host tools need: USB IDs, HID op codes, listing and counting cards, waits, Windows HID | `tools/host_common.h` | |
| `CHECK()`, SDCC's words and registers for a host test | `tests/test_common.h` | |

- **Three reasons allow a copy,** and a comment next to it must name the one that applies: the code runs on every main loop pass and a call was measured to be too slow (`OUTLINE_KEEP`), the hardware of two boards really differs, or the shared version was measured to be larger *and* the copy is only a few lines.

#### 2. Put it in the right place
- Each module owns its registers and its state. Another module calls a function of it and doesn't touch either. State is `static`; what others need is declared in the module's header, with a comment that says what it does.
- `video.h` is for the rest of the firmware, `video_int.h` only for the parts of the MS2130 / MS2131 video pipeline, `video_common.h` for what those share with the MS2130S driver `video_s.c`.
- A new file is right when it has a task of its own that one sentence can describe. Add it to `SRCS` in the Makefile and to the file list in the README.
- **Boards:** keep `#ifdef BOARD_*` blocks as small as possible, around the lines that differ and not around a second copy of the function. A function that only one board calls must only be compiled for that board: the linker doesn't remove unused functions.

#### 3. Write C that is safe with SDCC on the 8051
- C99, types from `stdint.h`, a `u` / `uL` suffix on unsigned constants, `(uint8_t)~x` when a complement goes into 8 bits. No new compiler warnings, from SDCC or from the host builds.
- **Never** use recursion, function pointers, `malloc`, floating point, `printf` or struct assignment in the firmware. (SDCC calls `___memcpy()` for a struct assignment, and `tools/stack_depth.py` can't follow function pointers.)
- Functions are not reentrant: parameters and locals are static. A function that runs inside `usb_hid_poll()` must not also be on the way of a caller that waits with `usb_hid_poll()`.
- While something streams, never let more than ~1 ms pass without serving USB: the controller's event buffer overflows after 4 to 8 ms, and then USB can be dead until a replug. This doesn't forbid a fix that needs longer. Wait with `delay_ms_approx()`, call `usb_hid_drain()` between the parts of a long calculation, and `usb_hid_drain_long()` in flash work under a request handler: a settings save waits for a sector erase like that. All three keep the event buffer from overflowing, but the genlock stands still meanwhile, so work that comes back regularly has to be short (see "The 10 Hz poll has a time budget" below). The one exception is `gl_setup()`: 2 to 4 ms in one go, every 64 frames and after a change, at a moment when no read is being timed.
- Every loop that waits for hardware must have a limit, and every loop that subtracts or divides must end for *any* value, also 0. (A step of 0 in the genlock once stopped the main loop, and USB with it, until a replug.)
- A constant with a meaning gets a name. A register that a second file uses gets its name in `ms2130_regs.h`. A register or value found on hardware gets a comment that says what was measured, on which chip.
- Names start with the module (`uvc_`, `gl_`, `hdmi_`). Variables that are read or written over HID have `_dbg_` in the name, are not `static`, and are described under [Watchdog Counters](#debug-tool-ms2130_reg-in-llmon--watchdog-counters).
- Comments say *why*, in plain and short sentences. Don't describe what the next line does.

#### 4. Keep it small, and measure
The next two sections explain what makes code small here. The rules:
- **Measure every change that is meant to save space, on its own, on the finished image** (`ROM/EPROM/FLASH` in `build/open_ms2130.mem`). Keep it only if it helps. Guesses are often wrong, because `tools/outline.py` already shares equal instructions between all files. Measured on this code:

| Change | MS2130 |
| :--- | ---: |
| Frequently used flags from XDATA to `__bit` | −270 B |
| Audio clock servo: one version for all boards, math in smaller steps | −240 B |
| One `switch` case per saved setting into a table | −65 B |
| EDID store: two checksum loops into one, and the header from a table | −71 B |
| A parameter that was 0 in every call removed | −24 B |
| Six `x ? a : b` on the same condition into one `if` | −53 B |
| `usb_hid.c` split in two: the smaller file no longer needs `#pragma nogcse` | −205 B |
| Five equal 12-byte copy loops into a function with two pointers | **+64 B** |
| Eight 32-bit accesses to USB core registers into a table | **+180 B** (MS2130S; the MS2130 no longer linked) |

- So remove duplicates to make the code easier to maintain, and look for space in code that is *wasteful*: 32-bit math that fits in 16 bits, a condition tested again and again, parameters that never change, variables and functions nobody uses.
- After larger changes to a file, try the `NOOPT_<file>` flags again, and whether a `#pragma nogcse` in it is still needed. `video_s.c` had none for a while, which cost 1.7 KB.

#### Checklist for a change
Run all of this in the root of the repository. Each command must succeed.
```bash
make CC=clang ctl flash-tool test flash-test ctl-test       # host tools and all simulations; CC=gcc works too
make BOARD=ms2130 verify  && python3 tools/stack_depth.py build --check
make BOARD=ms2131 verify  && python3 tools/stack_depth.py build-ms2131 --check
make BOARD=ms2130s build-ms2130s/open_ms2130.ihx && python3 tools/stack_depth.py build-ms2130s --check
make BOARD=ms2130s test-boot
make BOARD=ms2131s build-ms2131s/open_ms2130.ihx && python3 tools/stack_depth.py build-ms2131s --check
make BOARD=ms2131s test-boot
make ctl-win flash-tool-win WIN_CC="x86_64-w64-mingw32-gcc -Werror"     # after changes to the host tools, needs mingw-w64
```
CI runs the same commands, the Windows builds included, so without mingw-w64 at hand wait for its result. `make flash-test` runs the Windows flash tool's code against a simulated Windows. The control tool's Windows test, `make ctl-win-test`, needs Wine and is not part of CI: run it after changes to the Windows part of `open-ms2130-ctl` or `tools/host_common.h`, or say in the pull request that it did not run.

1. All four boards build with **both** SDCC 4.6.0 and 4.2.0. 4.2.0 needs more flash and more internal RAM, so a change can link with one and not with the other. Without 4.2.0 at hand, let CI check it and wait for the result.
2. New behaviour has a test in `tests/` (start it with `#include "test_common.h"`), and a fixed bug has one that failed before, where the simulations reach it.
3. A refactoring changes no behaviour. A bug found on the way gets a commit of its own.
4. The code size of each board before and after is in the pull request, from the same SDCC version.
5. Changes to video, audio, USB or timing ran on a stick, or the pull request says that they did not, and on which boards. Changes on the main loop's path were checked for late genlock events (see "The 10 Hz poll has a time budget" below).
6. Documentation matches: `docs/registers.md` for registers and the HID protocol (raise `HID_STATUS_PROTO_VER` when hosts need to know), this file for debug variables, the README for features and files.
7. Nothing is left over: no commented-out code, unused functions, unused macros or debug output.
8. No serial numbers or flash UIDs in issues, pull requests, commits or files. Pasted tool output is how they get out: `open-ms2130-ctl` prints the flash UID in its status and as the USB serial in `list`, and `lsusb -v` and `/dev/v4l/by-id` show it too. Cut them out first. Don't attach a flash backup either: an MS2131's holds the card's serial number.

### Code Size
- **Per-file optimization flags** (`NOOPT_<file>` in the Makefile): each file gets the combination of `--noinvariant --noinduction --nogcse` (`--nolospre` changes nothing) that makes it smallest, as far as the internal RAM allows (below). Re-check after big changes to a file.
- **`tools/outline.py`** works on the assembly of the whole firmware at once (64.2 -> 53.3 KB of code). It runs after SDCC's own optimizer and checks its result against SDCC's output before writing.
  - *Sharing:* runs of plain instructions (moves, arithmetic, XDATA loads/stores and calls of functions by name: no jumps, labels, stack or `@r0/@r1`) that occur often enough move into helpers ending in `ret`, with an `lcall` in each place, or an `ljmp` if the run ends with the function. The copies can be in different files, so splitting a file costs nothing. Three passes, so a helper can call an earlier one (up to 6 B of stack for such a chain; a helper can also call an ordinary function that uses helpers again; `tools/stack_depth.py` counts the whole path). An SDCC `--peep-file` rule doing the same was wrong, because the peephole liveness assumes a call reads no `r0`–`r7` and dropped the register moves feeding the shared code.
  - *Jumps:* a branch around an `ljmp` becomes one short branch, and `ljmp` becomes `sjmp`, where the target is near. Jump tables stay as they are.
  - *`OUTLINE_KEEP`* (Makefile) lists the functions that keep their inline code, because each call adds an `lcall`/`ret`: the main loop's steady-state path while streaming, the register accessors, and the loops that run for every byte of a firmware update (`spi_xfer()` to `ep0_flush()`: shared, they made writing the flash 1.6 times as slow). With that path shared too, the 2560×1440 genlock saw 2–4× as many late events (`gl_dbg_late_in`/`_out`, passes over 250 us) and tore 3 frames in a row about once per 2,000 frames. Add a function there when it joins that path.
- **Internal RAM for speed:** `match_tmp`, `gl_now` and `gl_e` are in direct RAM. Boolean flags that are read often are `__bit` variables: a test takes 3 B instead of 6, and is faster. Not for debug variables: HID can only read XDATA.
- **USB configuration descriptors** are generated at run time from the size and rate tables in `uvc.c` (`uvc_put_config()` through `ep0_put*()`), and frame lookups (`uvc_frame()`) read the same tables.

### Writing Small and Fast 8051 C
SDCC optimizes little across statements, so how the C is written decides much of the code size:
- **Registers and buffers:** use `XREG()`, `XREG16()`, `XREG32()` for registers and `LE16()`, `LE32()` for little-endian values in XDATA buffers (`src/ms2130_regs.h`). Don't build a 32-bit value from bytes with shifts: `b0 | b1 << 8 | b2 << 16 | b3 << 24` takes ~100 instructions. To take a value apart, cast to `uint16_t` before shifting.
- **Fixed register sequences:** a `regop_t` table and `run_table()` (`src/hw.h`), 3 B per step. `REG_WR` doesn't read the register first, the others do.
- **State and the functions on it:** where the same logic exists for several things of a kind, put the state in a `struct` and pass a pointer, as `ep_xfer_t` in `src/dwc3.c` does for the two streaming endpoints. This is as far as objects go here: function pointers would break the overlay of locals and `tools/stack_depth.py`.
- **No `static inline` in headers:** SDCC emits the function in every module that includes it, used or not. Use a macro or a normal function.
- **Direct access beats a pointer:** a static XDATA buffer is cheaper to index than one passed in, and needs no spill locations in internal RAM.
- **The smallest type that holds the value:** the genlock's times are 16 bits in 1/64 uframe (they wrap after 128 ms, a period is at most 50). Moving from 32 bits, and sharing the phase math of the two genlocks, saved 1.4 KB and shortened the passes.
- **One `if` for one condition:** SDCC tests the condition again for each `x = wide ? a : b;`. Put assignments that depend on the same thing into one `if` / `else`.
- **Tables for mappings:** a `switch` with one assignment per case takes ~10 B per case, a `__code` table 1 B, as `saved_field[]` in `src/hid_cmd.c`.
- **Division and modulo call the library**, and the first use of a routine links it (a 32-bit `%`: ~320 B). After `q = a / b`, use `a - q * b`.
- **No spills in long 32-bit math:** SDCC keeps temporaries in direct RAM, which is nearly full. Do one operation per statement on a `static __xdata` variable, as `aclk_filter()` in `src/audio.c` does.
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
3. **Flash & replug:** `make flash`, or `make flash BOARD=ms2131` (`FLASH_ARGS='-s SERIAL'` picks one of several sticks). For the MS2130S and MS2131S, see the [README](../README.md#ms2130s-and-ms2131s) first. Then unplug and replug the stick to boot the new SPI image. A card that already runs a build with the reload command needs no replug: the tool starts the new image itself (`FLASH_ARGS=-n` to keep the old one running), see [below](#restart-through-the-roms-flash-loader). The tool writes nothing when the image is for another board than the card; `ms213x_flash` has no such check.
4. **Keep HID alive first:** `main.c` initializes `spi_flash_init()` and `usb_hid_init()` *before* video/HDMI, so a video/HDMI bug that lets the main loop start leaves USB reflashing working. If a write is interrupted or the image is damaged, the mask ROM does not start it: after a replug the chip comes up as the ROM loader (`534d:2130` on the MS2130 and the MS2131, `345f:0001` on the MS2130S and the MS2131S), which `open-ms2130-flash -b BOARD` and `ms213x_flash` can write to. Tried and each repaired over USB: a write stopped part-way (no header page, since the tool writes it last) on one MS2130 and one MS2131, from Linux and, with the cable pulled, from Windows 11; on the MS2131 also a header with a wrong magic and a wrong code checksum. Not covered by that: an image that passes the ROM's checks (the magic and the checksums) and then hangs before the main loop serves USB. The ROM starts it at every power-on, so only a CH341A + SOIC8 clip brings such a card back. Keep one as the last resort.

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
build/open-ms2130-ctl latency [low|tearfree|extreme] [--save]   # show/set the FRC buffer mode; --save = boot default in flash
build/open-ms2130-ctl pillarbox [on|off|native] [--save]   # same for pillarbox/letterbox, stretch or native 1:1 top-left
build/open-ms2130-ctl usb2 [on|off]         # force USB 2.0 High-Speed at the next boot (test the HS path on a USB 3.0 port)
build/open-ms2130-ctl settings [reset]  # saved boot defaults (status page 12) / clear them (also the saved EDID)
build/open-ms2130-ctl restart           # restart the firmware without a replug (the image in code RAM, not a new flash)
build/open-ms2130-ctl restart --reload  # load the image from the flash again first, as a replug does
build/open-ms2130-ctl edid              # live EDID source + preferred mode (HID 0xA3)
build/open-ms2130-ctl edid get e.bin    # save the live EDID RAM; check it with edid-decode e.bin
build/open-ms2130-ctl edid set 1080p60  # load a preset (edid presets) or a .bin live, pulse HPD; --save = boot EDID
build/open-ms2130-ctl edid default [--save]  # back to the built-in EDID (--save also clears the saved one)
build/open-ms2130-ctl edid export 4x3 e.bin  # write a preset to a file, no stick needed
build/open-ms2130-ctl flashread 10000 1000   # hex-dump SPI flash via 0xF7 (here: the settings sector)
```
**Build ID:** `make` runs `tools/gen_version.py`, which writes `build/fw_version.h` (first 8 hex digits of the commit, commit count, and whether tracked files were modified). It only rewrites the file when those values change. `ms2130_reg vidstat <build>` compares this with the flashed firmware and prints `!! build ID MISMATCH` before reading symbol addresses from a build that isn't the one on the stick. Two dirty builds of the same commit share an ID, so use `codeverify` in that case.

**MS2130S trial boot** (flash_update.c): `trial_dbg_cleared` is 1 when this boot cleared its own flash header. `trial_dbg_state` follows writing it back: `0` not cleared by this boot or an update took over, `1` waiting for ~3 s of configured USB, `2` comparing flash with the running program, `3` erasing, `4` writing, `5` bootable again, `6` failed (the next power-up enters the ROM loader). See [MS2130S.md](MS2130S.md).

**MS2130S audio, USB events and watchdog:** `usb_dbg_retries` / `usb_dbg_retry_all` (new connections because a host had not configured the card for 8 s: since it was last configured, 3 at most, and since the start), `codec_dbg_inputs` (MS2131S: mixed into the USB audio now, bit 0 line-in, bit 1 mic), `aud_dbg_clk` (receiver audio clock mode, `0` = no audio packets yet), `aud_dbg_clk_sts` (`0xFC16` after setup, 7 or 3 = running), `usb_dbg_ep0_late` (control data stages that started without microframe 0 because it did not come in time; wraps at 256), `usb_dbg_evt_max` (most events found waiting; 64 = the controller's buffer was full), `usb_dbg_evq_lost` (events dropped because the queue was full, should stay 0), `usb_dbg_aud_early` (audio streams started from inside a video start, `usb_hid_drain_start_audio()`), `usb_dbg_aud_nrdy` / `usb_dbg_aud_rearm` (audio XFERNOTREADYs drained while audio was not running, and CLEARSTALLs issued there to get one). Blocking waits must call `usb_hid_drain()`. If `usb_hid_poll()` does not run for ~4 s, the Timer0 interrupt restarts the firmware, up to 5 times, and leaves a record at XDATA `0x1FC0`: `A5 5A`, restart count, SP, then the stack downwards, with the PC of the hang at `0x1FC8` (high) and `0x1FC9`. See `src/watchdog.h`. Look the address up in the flashed build's `.map`.

**MS2130S video** (video_s.c): `vid_dbg_opts` (writable, bit 2 = start the packetizer without the pipeline), `vid_dbg_flush_ms` (writable, packetizer flush at a start, nominal ms), `vid_dbg_clk2` / `vid_dbg_clk3` (status of the SDRAM and pixel clocks), `vid_dbg_mode` (path of the last start, `PIPE_*` in video_s.c: 2 = tear-free buffer, 1 = input slower than the output, `0x10` NV12, `0x20` unbuffered, `0x24`/`0x28` unscaled and `0x44`/`0x48` scaled MJPEG through the JPEG buffer), `vid_dbg_starts`, `vid_dbg_latch` (wait for the `0xF620` latch at the last start, `0xFFFF` = timed out, harmless), `vid_dbg_src_rate` (input rate × 100), `sdram_dbg_tap` / `sdram_dbg_win` / `sdram_dbg_pass[4]` (chosen read phase, `0xFF` = training failed and is retried at the next start; length of the passing run; pass bitmap).

**MS2130S HDMI input** (hdmirx.c): `hdmi_dbg_watch_hits` / `hdmi_dbg_watch_why` (times a running picture was blanked because the input changed between two polls, and the last reason: 1 no timing, 2 size, 3 colour format, 4 the source sent AVMUTE), `hdmi_dbg_poll_skip` (writable, bit n leaves out part n of the 10 Hz poll: 1 receiver, 2 colour space, 3 lock changes, 4 audio rate, 5 to 7 audio clock servo, 8 servo result and audio watchdog), `hdmi_dbg_rx_state` (`0` no clock, `1` waiting for timing, `2` locked), `hdmi_dbg_rx_clk` (`0xD1D6` after setup, low three bits 7 = locked), `hdmi_dbg_acquires` (link setups since boot; steady on a stable input), `hdmi_dbg_eq` (equalizer setting in use, `0` = default), `hdmi_dbg_link_err[3]` (character errors per lane in the last ~100 ms, `0xFFFF` = counter not running) and `hdmi_dbg_phy_err` (1 = a PHY transaction timed out in the last setup).

**Persistent settings:** `settings_init()` (after `video_init()`) loads the newest valid record from the flash sector at `0x10000` (format in [registers.md](registers.md)) and applies it over the built-in defaults. Saving goes through HID `0xA2` keys `0x81`/`0x82` and programs one 16-byte record (about 1 ms). Once every 256 saves it erases the 4 KB sector first, which blocks the main loop for tens of ms (up to ~300 ms worst case on these parts). That one save is not safe against a power cut: the sector is the only copy, so a card unplugged between the start of the erase and the end of the new record starts with the built-in defaults (every other save leaves the old or the new values). HID `0xFE` (`ms213x_flash -w`) now erases only the 64 KB image block, so settings survive reflashing. Only the mask ROM recovery path chip-erases. Debug variables: `settings_dbg_state` (0 disabled / 1 empty / 2 loaded), `settings_dbg_next_slot`, `settings_dbg_erases`, `settings_dbg_write_errs` (slots that failed read-back verify), and `settings_dbg_jedec[3]`.

**USB 2.0 testing:** `usb2 on` saves settings field 2; `dwc3_core_init()` then sets DCFG.DEVSPD = 0 (High-Speed) instead of 4, and `dwc3_forced_hs` reports it (`usb2` prints "this boot"). `usb2 off` or `settings reset`, then replug, goes back to SuperSpeed. With several sticks plugged in, upstream `ms213x_flash` opens whichever `345f:2130` it finds first; select the stick explicitly (unplug the others, or use a build that matches the USB serial).

**HPD policy:** `hpd on-stream` (settings field 3) makes `hdmirx_hpd_poll()` (called first in `hdmirx_poll()`) raise HPD while `uvc_is_streaming() || audio_is_streaming()` and drop it after `HPD_IDLE_DROP_POLLS` (30, ~3 s) without a stream; `hdmirx_init()` leaves it low at boot. The policy variable is always set by `settings_apply()` (unset = always). Debug variables: `hdmi_dbg_hpd_policy`, `hdmi_dbg_hpd_level` (driven level), `hdmi_dbg_hpd_idle` (polls without a stream), `hdmi_dbg_hpd_raises` (policy-driven rises since boot). Test with the Pi's labwc desktop, not `pi_kms_pattern.py`: a raw KMS client keeps the CRTC and TMDS running when HPD drops. The host audio server opens UAC briefly at enumeration, which raises HPD for ~3 s.

**Input fit / OUT OF RANGE:** `video_calc_geometry()` (video_timing.c) computes the scaler geometry and the SDRAM load `mem_w * (input line rate + output line rate)` (input = TMDS clock / `0xE14C` htot, output = 480 MHz / (`0xF006` + 1) / htot). Over budget the FRC loses write data: the stored image shows whole blocks shifted sideways, different every frame. Measured with `pi_kms_pattern.py modeline …` (1080p at 60–120 Hz, `720p160` into every output size): unmatched cases failed at ≥ 261.6 Mpx/s and passed at ≤ 258; 1:1 frame-locked `1080p66` at 282 passed. Over budget, with fit on, `mem_w` is cut to fit (≥ 320 px; above `vid_dbg_wide_mhz` TMDS also `0xF038` bit 5 and `mem_w <= in_w / 2`, as for 4K30). With fit off (settings field 4, HID key `0x05`), or if it can't fit, the state is OUT OF RANGE. A locked input whose size `hdmirx_get_input_size()` rejects for `HDMI_BAD_SIZE_POLLS` (5, ~0.5 s) is OUT OF RANGE too. `uvc.c` picks live vs the CPU screen with `uvc_input_live()`, and `uvc_on_input_changed()` (deferred to `uvc_poll()` in the main loop, because the screen render polls USB and must not run inside a HID handler) switches at a frame boundary. The screen's text is `nosig_set_message()` (`NOSIG_MSG_OUT_OF_RANGE`: "OUT OF RANGE", amber indicator; MJPEG byte-identical to `tools/nosig_jpeg.py W H phase out.jpg 1`). Debug variables: `vid_dbg_fit`, `vid_dbg_bw_budget` (250 Mpx/s), `vid_dbg_bw_1to1` (290, output frame-locked 1:1), `vid_dbg_wide_mhz` (250), `vid_dbg_in_state` / `vid_dbg_mem_w` / `vid_dbg_load` (last result), `hdmi_dbg_bad_size`. The budgets take effect at the next refit (input change or stream start). `hdmirx_poll()` runs once 104 ms of USB microframes (DSTS.SOFFN) have passed: on a loop count the 1.2 s unlock debounce took 13.5 s while the YUY2 screen streamed (7.4 s MJPEG).

**Genlock (all output sizes):** `genlock.c`, one for every mode and latency setting. The output runs at the input rate or a fraction of it, but would start in a random phase, so a frame waited in the SDRAM for up to one input period. `video_genlock_poll()` (every main-loop pass) timestamps input events (AVI InfoFrame, else a change of `0xE160`/`0xE161`) and output VSYNCs (`0xF620` bit 0 clears; it re-arms it) with DSTS.SOFFN, and `gl_on_output()` writes vtot right after each VSYNC: half of the error per frame, or all of it after a start.
  - *Target* (`gl_dbg_tgt`, `gl_setup()`): the input's blanking, less the output's blanking before the picture, plus the time the write takes longer than the read (letterbox, 1440p30 1:1), plus a margin. The margin is `gl_dbg_margin` (0.1 ms), over 1080p `gl_dbg_marg_big` (0.2 ms) on top, and 1 ms instead of that with `tearfree` at the input's rate.
  - *What differs by mode is only what a wrong phase does.* Two buffers (`tearfree` up to 1080p): nothing. One buffer: whole from the start of the write to about one input period later, or, with every n-th input frame at 2560×1440, to ~14 ms later, because `rd_hold()` keeps the frames in between out. So over 1080p an output that is early jumps by the whole error in one longer frame, and one that is late catches up.
  - *m of m + 1 input frames* (`match_cad`, `gl_cadence()`; 60 Hz → 50 fps: 5 of 6): for one buffer and inputs less than 1.5 times as fast as the request (only 60 → 50 is tested), at SuperSpeed. The phase moves by 1/m of an input period per frame, so there are m targets and the nearest counts. The input frame that isn't shown is kept out of the buffer. At 1440p60 → 50 the narrowest slot leaves 2–3 ms for a host that is late. With audio and a status read every second, about every read tore a frame; moving on to the next input frame earlier didn't help. `tearfree` up to 1080p free-runs with the FRC's dropping instead.
  - *Needs* an output period of whole input periods (or that pattern) and 6 spare blank lines (`match_gl`), which the timing search adds at SuperSpeed.
  - *Fast read:* with `low`, an output at a fraction of the input rate (1080p60 → 30) is read at full speed and waits in the blanking (`match_k` × vtot). Read slowly, the next input frame overtook it in the one buffer and every frame was torn. A read over two input periods (1080p60 → 10, 120 Hz → 1080p30) is clean too, with more blanking (`height / 16 + 10` lines): the next input frame reaches a locked read after 1 / (periods − 1) of the picture. Over three or more (only 120 Hz → 10 fps) it tears, as the slow read does with or without the FRC drop, but at 32 instead of 190 ms. SuperSpeed only: detailed MJPEG frames that just fit USB 2.0 at 30 fps took 104 ms instead of 32 that way.
  - *Debug variables:* `gl_dbg_small` (0 = off; from the next stream start, good for A/B tests), `gl_dbg_tgt` (target, 1/64 uframe), `gl_dbg_margin`, `gl_dbg_marg_big`, and `gl_dbg_state` / `gl_dbg_err` / `gl_dbg_corr` as below.
  - *Measured* with an Intel iGPU source on the same PC, from the scanout timestamp of a frame to its complete UVC frame, before → after: 1080p60 `low` 16.5–32.9 → 16.6 ms, `tearfree` 32.7–48.9 → 33.3 ms; 1080p60 → 30 `low` 51–62 ms (torn) → 16.6 ms; 720p120 8.4 ms. 1080p60 → 1080p50 `low` tore in 10–20 % of the frames before it was locked, none since. Not covered: other free-running rates (30 fps from 50 Hz) and 720p120 from a 60 Hz input.

**2560×1440 (> 1080p) modes:** `video_clock.c` (SDRAM clock), `video_timing.c`, `genlock.c`. Output wider than 1920 → `video_want_fast()`: PLL2 at 210 MHz instead of 180 (`video_pll2_rate()`, switched only with the SDRAM powered down, so `video_stream_start()` gates and un-gates the pipeline when the rate changes, then loads the read tap calibrated for that clock). Boot calibrates the tap at both clocks (`video_sdram_calibrate_fast()` after `video_init`, ~0.4 s), and at 282 MHz only with `fast-sdram on` saved. `video_calc_geometry()` drops the `mem_w <= in_w / 2` cap and uses budget `vid_dbg_bw_fast`; a horizontal shrink is stored at most 2048 wide. Every output over 1920 wide (and any stored image over 2^20 words) sets `vid_dbg_frc_big` and gets one buffer `0x000000..0x1FFFFF` (`video_frc_apply_buffers()`; both latency settings use it). 1080p and smaller inputs would fit two, but the genlock only runs with one here, and without it `low` tore in every frame (#52). `0xF58E` bit 1 stays clear there (`video_apply_frc_drop()`): the FRC would drop the newest input frame and write the next one, which overtakes the read if the output VSYNC is only ~0.7 ms late (#44). Instead `rd_hold()` in `genlock.c` keeps the input frames that aren't shown out of the buffer (`0xF582` bit 3); in `low` the two-speed read below does that. Timing: `0xF006 = vid_dbg_big_div` (3 = 120 MHz), `htot = vid_dbg_big_htot` (2636, picture from column 60), vtot for n whole input periods, n at least the read-out time (`video_compute_matched_timing()`). Measured with the Pi (`1440p60 → 1440p30`, 16-strip counter, `tools/check_counter.py`): with the FRC's dropping it was tear-free with the output VSYNC 252..20/256 of an input period after the input event. With `rd_hold()` 0..224/256 are (Intel iGPU, `tearfree`), also during the lock-in; 255 and less tear at the top. Budget: 2560 wide was pixel-exact at 344 and 355 Mpx/s and broken at 390 (`1440p72`). Debug variables: `vid_dbg_pll2_fast` (clock now: 0 = 180, 1 = 210, 2 = 282 MHz, 3 = 306 or not locked, 4 = 273), `vid_dbg_pll2_mode` (0 auto, 1 never, 2 always; next stream start), `vid_dbg_frc_big`, `vid_dbg_big_div`, `vid_dbg_big_htot`, `vid_dbg_bw_fast` (360), `sdram_dbg_cal[1]` (the 210 MHz tap map), `gl_dbg_on`, `gl_dbg_max` (16 lines: most a frame gets longer per step), `gl_dbg_settle` (up to 1080p: frames without corrections after a jump), `gl_dbg_state` (0 off, 1 waiting for an input event, 2 locked), `gl_dbg_err` (1/64 uframe = 1.95 us, + = output late), `gl_dbg_corr`, `gl_dbg_jumps`, `gl_dbg_in_ev` / `gl_dbg_out_ev`, `gl_dbg_late` (2 uframes: an event seen after a longer main-loop gap only re-arms, without a correction, because its time is unknown), `gl_dbg_late_in` / `gl_dbg_late_out` (such events), `gl_dbg_gap_max` (longest main-loop gap in uframes while the genlock ran; write 0 to reset; up to ~28 = 3.5 ms while a host polls HID), `gl_dbg_log[32]` (errors in 15.6 us units, `vidstat` prints them in us). **HID load at 1440p30** (a host doing ~600 single-register reads/s, 600 frames, Pi 5 1440p60 input): MJPEG frame interval sd 0.14 ms → 0.045 ms with `gl_dbg_late` = 2 (255 = the old behaviour, no filtering); YUY2 mean 37.0 → 35.3 ms, frames over 36 ms ~245 → ~150. Still open: YUY2 with the genlock off (`gl_dbg_on` = 0) stays at 33.8 ms under the same load, so the genlock still reacts to a real phase disturbance there (errors pinned at ±2 ms in `gl_dbg_log`), probably main-loop EP0 time starving the 221 MB/s stream. `gl_dbg_late` = 0 discards over half of all output events even without load; 1 discards ~1 %. The watchdog counters stay at 0, and it doesn't matter which register is polled. Occasional `vidstat`/`ms2130_reg` reads don't cause this. The genlock arms `0xF620` every frame, so it sets `gl_latched` and the watchdog skips one VSYNC-stall check after such an arm (without that it reset the bridge: a short frame and a phase jump every few seconds). Whatever else arms it has to set the flag too (`video_update_framerate()`, `video_latch()`): a live switch to `low` at 50 fps armed it in the watchdog's own tick, right before the check, and cut a frame off almost every time.

**2560×1440 at 60 and 50 fps (YUY2, SuperSpeed):** `video_is_60()` and `video_want_fast()` in `video_want.c`, `MATCH_60` in `video_timing.c`. In every latency setting. Written and read at the same speed, one buffer gives whole frames in any phase from −0.2 to +16 ms, so this uses the timing search of the modes up to 1080p. `GL_BIG` marks the 2560×1440 modes with a changing read clock (30 fps and less).
  - *Clocks:* the lowest that gave clean frames, plus one step. SDRAM: 270 MHz clean, 267 every frame wrong (write 241.5 + read 240 Mpx/s) → 273. USB bus, with UAC audio running: 304 MHz clean, 299 falls behind → 309 (`usb_level` 2). Inputs up to 52 Hz keep the normal 250 MHz. These are the lowest for the mode; with low latency `fast-sdram`, `fast-usb` and `extreme` raise them as at 30 fps. Inputs over 248 MHz pixel clock would need a faster SDRAM and get the 30 fps mode.
  - *Tap test:* 273 MHz is swept at the first stream that needs it (`video_sdram_tap_for_clock()`), right after the power-up, where the result is the same as at boot. Fewer than 7 taps: `sdram_dbg_cal[4].win` stays below 7 and the stream starts again at 210 MHz and 30 fps.
  - *Timing:* `0xF006` = 1, htot 2696 × vtot 1485 at 59.95 Hz. The picture starts at line 6 instead of 20 (`vid_top`), because every blank line is time USB can't use. What is left, ~0.2 ms per frame, makes up for a host that was late.
  - *Host that takes less:* a status read costs ~4 ms, together with UAC audio ~5 ms from each of three frames. After a frame that lost over 2 ms with the output a quarter period late, the genlock gives up one input frame and jumps to the next in one long frame (`gl_dbg_slips`, −1 per 16 frames). In small steps, or one frame later, it tore. At 12 slips the stream goes on with 30 fps, until the host opens the next one (`big_60_off`): `gl_on_output()` makes that frame 4095 lines long, and when its USB frame has ended, `video_leave_60()` sets the new timing in the blanking and ends it. The buffer is held meanwhile, so the first frame is whole in any phase. No damaged or torn frame in 25 switches from 60 and 6 from 50, longest gap 36–49 ms. The clocks stay up, only a start can change them. To simulate a slow host, write `0x36` (whole frames, ~2 % lost) or `0x2E` (30 fps) to `usb_dbg_pll1_n + 2`.
  - *Output events* count up to 6 uframes late here (`GL_LATE_60`): with nonstop control requests most are seen after 0.4–0.6 ms.

**First copy of 30 fps games (YUY2 at half the rate of a ~60 Hz input, `latency low`, SuperSpeed):** `par_*` in `genlock.c`; the method is described above `PAR_N`. The same code serves every output size: `par_place()` finds the line to compare, `par_setup()` the times. No register in `0xD000`–`0xFFFF` depends on the picture, so it samples one line of the output from USB SRAM (the last line that is whole in the last full payload, e.g. 1438 of 1440 or 1078 of 1080) after the end of the read (`par_wait()`), and now and then reads the last part of one output frame at half the pixel clock, so that this line shows the next input frame. That works at any read clock. *Which half:* payloads go into the two 30 KB halves in turn, and after each frame one is left out. With an odd number of payloads (2560×1440: 241, 1280×720: 61) every frame therefore starts in the same half, with an even one (1920×1080: 136) in the other one each time. `par_grab()` tells them apart by the fill level of half 1 (`0xF136`): the short tail of the frame is there, or the line is. *Measured* up to 1080p (Intel iGPU source, every picture twice): 1080p60 → 1080p30, 1080p60 → 720p30 and 720p60 → 720p30, 8 starts each, landed on the second copy in 12 of 24 starts before (33.3 instead of 16.6 ms) and in none after ~1.5 s with the search; no slides with 60 fps content. Debug variables: `par_dbg_on` (the `first-copy` setting), `par_dbg_ok` (input timing, format and setting allow it), `par_dbg_adj` / `par_dbg_mot` (last SADs), `par_dbg_second` / `par_dbg_other` / `par_dbg_still` (results), `par_dbg_wrong` (second copies in a row, slide at `par_dbg_need`), `par_dbg_slides`, `par_dbg_missed`, `par_dbg_fast` (frames between probes while deciding), `par_dbg_max` (most frames between them), `par_dbg_ival` (the interval now; never a multiple of 5, see the source), `par_dbg_hints` (repeated output frames that started a probe). Probes are rare unless something suggests that the copy has changed (see *When to probe* in the source): 0.8 % of the frames with a steady 30 fps game or 60 fps content, 2 % with film (a fixed 16 frames: 6 %). *Film or game:* only film needs the many results (`par_dbg_need`). It repeats every 5th or 6th output frame, so after `PAR_QUIET` compared frames in motion without a repeat it is a game: one result is enough after a picture that was held for 3 refreshes, two without that hint, for the next `PAR_TRUST` repeats. Back on the first copy after ~4 output frames, before that 16–24. *Noise:* a source may change a repeated picture by single levels. A fixed 1/16 of the motion took that for another picture, and with ±1 on half of the pixels and little contrast the search stayed on the second copy for seconds; `PAR_NOISE` allows for it, and with too little motion to tell (`PAR_CLEAR`) there is no result. Measured with an Intel iGPU source (1440p59.95, every picture twice): 12 of 12 stream starts on the first copy after ~1 s, no tears in the slide or after it; no slides with 60 fps or 3:2 film content. A test picture must not mark the copies in the bottom lines, or they aren't equal any more. With the FRC not dropping frames the tear-free window is 0..16/256 of an input period after the input VSYNC. Not tested: a real console, and sources with other blanking than CVT-RB.

**Fast SDRAM clock (2560×1440, `latency low`, SuperSpeed, `fast-sdram on`):** `sd_level` in `video_clock.c`. Off by default. `video_init()` reads the saved setting, because without it the SDRAM must not run above 210 MHz even for the test. At 282 MHz the whole frame can be read at 240 MHz while the input writes (MJPEG: 160 MHz), so neither the two speeds nor the switch back below are needed, only the freeze: 26.7 → 21.0 ms from scanout to the complete frame (1440p60), 23.8 → 21.1 ms (1440p50), MJPEG readout 27.1 → 23.3 ms.
  - *Which chips:* at every boot with the setting saved, PLL2 has to lock at both clocks, at least 7 taps in a row have to pass at 282 MHz, and the middle one ± 2 three times at 306 MHz (`video_sdram_calibrate_fast()`), else `sdram_dbg_cal[2].tap` = `0xFF` and it stays at 210 MHz. The test can't be made up for later (`fast-sdram on` without `--save`): with an HDMI input it is noise. If PLL2 doesn't lock at 282 MHz at a stream start, that stream and all others until the next boot use 210 MHz. If it doesn't lock at 210 (or 180) MHz either, the SDRAM stays off, no DMA starts and the host gets the NO SIGNAL screen; `status` shows `? MHz`, and the next input change or stream start tries again. If it doesn't lock at 210 MHz at boot, the tap sweep there is skipped (`sdram_dbg_cal[1].tap` = `0xFF`: the 180 MHz tap is used). (`0xD12B` bit 0 does show it: 0 at N = 2, far below the VCO range.) On the UltraSemi stick 10 pass, and the last ones fail at ~335 MHz.
  - *The clock is fixed while a stream runs.* `latency tearfree` during it only slows the read down; a stream started with `tearfree` runs at 210 MHz, also after a live switch to `low`.
  - *Read-out:* `rd_dbg_htot` 3350 = 367 MB/s instead of 3400 (361 MB/s): 21.0 → 20.7 ms. 3300 (372 MB/s, 20.3 ms) worked with an MS2130 on an Intel port, but an MS2131 behind a USB hub on an AMD one got only 369 MB/s through and fell back to 3400 after ~24 frames of every stream. 3250 tore a few frames in 500. An earlier start doesn't work: a target 0.2 ms earlier was clean in a calm stream, but tore ~3 % of the frames near the top while the host read the status. On the MS2130 more than 382 MB/s doesn't get through, whatever `htot` asks for: that is the USB core's bus clock, see *Fast USB bus clock*.
  - *Slow host:* after a run of late VSYNCs `rd_htot` goes to 3400 first (21.0 ms). After another one the whole frame is read at 160 MHz (`big_slow`), 24.3 ms, without a faster second part as at 210 MHz: that would ask for the same rate again. To simulate the first step, write 2636 to `rd_dbg_htot` and 600 to `vid_dbg_bw_fast`; for the second one, read variables over HID all the time (every few ms) as well.
  - *Time:* this read raises ~12 events per ms (see `usb_dbg_evt_max`), so the genlock's slow divisions run when no read is being timed, every 64 frames (`gl_setup()`), and a live latency switch computes its values before the VSYNC (`video_big_calc()`).
  - *Debug variables:* `sdram_turbo` (the `fast-sdram` setting), `sdram_dbg_cal[2]` (tap and window at 282 MHz, `0xFF` = not tested), `vid_dbg_big_turbo_raw` (fastest input for it, 252 MHz).
  - *Checked:* 0 wrong pixels in 1,350 frames in a row and 12 of 12 stream starts at 21.0 ms.

**Fast USB bus clock (2560×1440 YUY2, `latency low`, SuperSpeed, `fast-usb on`):** `usb_level` in `video_clock.c`, `dwc3_bus_clock()` in `dwc3.c`. Off by default. The video packetizer moves 1.527 bytes per clock of PLL1, 383 MB/s at the stock 250.7 MHz; the link itself takes ~458 (a bulk transfer straight from the SRAM). TX FIFO sizes, `GSBUSCFG0`/`1`, the payload size, the SDRAM clock and a faster VPLL (it only matters below 240 MHz) don't change that, PLL1 does (table in [registers.md](registers.md)). At 320 MHz the frame is read with `rd_dbg_htot_usb` 2750 = 447 MB/s, in 16.5 ms; a 1440p60 source writes it in 16.2.
  - *When:* set in `video_stream_start()`, back to 250 MHz with the idle power-down and before a reload. Never at boot, so a chip that can't take it always enumerates after a replug, and the setting can be turned off. The PLL is moved in 5.3 MHz steps, so it doesn't overshoot.
  - *`latency extreme`* (`lat_extreme`) counts as `fast-usb`, `fast-sdram` and `first-copy` on, whatever these say. The boot test for 282 MHz also runs with it saved.
  - *Smaller inputs:* with the SDRAM at 282 MHz they are read at 240 MHz too when they are enlarged to 2560×1440 (`video_big_fast_base()`), with the first-copy search. 1080p60 → 1440p30: 32.2 → 16.8 ms, byte for byte the same picture.
  - *Independent of `fast-sdram`:* with the SDRAM at 210 MHz it speeds up the second part of the two-speed read, 26.5 → 24.8 ms. With `fast-sdram on` 20.7 → 17.0 ms.
  - *Slow host:* `rd_htot` goes to 3100 (396 MB/s) first, then to 3400, then as described above. To simulate it, write a slower clock to `usb_dbg_pll1_n + 1` before the stream: `0x31` = 267 MHz = 407 MB/s, `0x2E` = the normal one.
  - *Genlock:* lines this short (5.87 units of 1/64 uframe) need `gl_line4`. With the line length cut to 5 every correction was 17 % too large, the output came early after a disturbance, and the frame tore at the top: 106 frames in 4 × 240 with status reads, 3 in 11 × 240 since. The first-copy probe reads its last part at a third of the clock, half isn't slow enough here.
  - *Not faster:* htot 2720 and 2700 (452 and 455 MB/s) gave 16.8 and 16.7 ms, too close to what the link takes. A target 0.2 ms earlier still tears near the top with status reads (9 frames in 3 × 240).
  - *Debug variables:* `usb_turbo` (the setting), `usb_dbg_pll1_n[3]` (`0xD113` of the normal, the fast and the 1440p60 clock, MHz = 16 × (n + 1) / 3; next stream start), `rd_dbg_htot_usb`.

**Two-speed read (2560×1440, `latency low`, SuperSpeed, SDRAM at 210 MHz):** `rd_*` in `genlock.c`, described above `rd_dbg_mode`. The host gets the last line right when it is read, so the read-out time is latency. While the input writes frame N, it is read at 120 MHz (1440p60) or 160 MHz (inputs up to 202 MHz, e.g. 1440p50: `vid_dbg_big_fast_raw`); then frame N + 1, which is never shown, is kept out of the buffer (`0xF582` bit 3) and the rest is read at 240 MHz with `htot` 3350 (YUY2) or 160 MHz (MJPEG). YUY2 31.6 → 26.0 ms (1440p60, also at 20/15 fps) and 23.0 ms (1440p50); MJPEG depends on the picture, e.g. 23.5 ms and 20.5 ms. Probe and slide frames stay at 31.6 ms (0.8 % of the frames with a steady 30 fps game).
  - *USB:* 367 MB/s during the fast part. If the host takes less, the hardware stalls the output without losing data (see *Read-out* above for the most that got through), and each VSYNC comes late. After a run of late ones `rd_htot` goes to 3400, after another one `rd_dbg_now` goes one step slower, for the rest of the stream. To simulate the first step, write 2636 to `rd_dbg_htot`.
  - *Switching `htot` inside the picture:* high byte first (`rd_go_fast()`). A 16-bit write stores the low byte first, and if that makes a value below the current `htot` for a moment, the pixel counter can run past it: 3340–3380 gave incomplete and wrong frames, 3328 (`0x0D00`) 9 in 230, 3326 (`0x0CFE`) almost none.
  - *Going back* waits for the end of the USB frame (`0xF1AC`), since a host stall can delay it by several ms, and needs a long line because of how `htot` works (`rd_long_line`, *`0xF622`* in [registers.md](registers.md)).
  - *Debug variables:* `rd_dbg_mode` (bit 0 freeze, bit 1 fast read; 0 = off, 3 = default), `rd_dbg_div`, `rd_dbg_htot`, `rd_dbg_long`, `rd_dbg_now` (divider in use), `rd_dbg_ok`, `rd_dbg_frames`, `rd_dbg_slow`, and `rd_dbg_late` / `rd_dbg_forced` (should stay 0 on a fast host).
  - *Checked* with an Intel iGPU source: 0 wrong pixels in 1,200 (1440p60) and 1,500 (1440p50) frames, 0 bad frames in 6,000 with 9 late ones from host stalls. A constant 160 MHz read of a 1440p60 input ([#10](https://github.com/columna1/open-ms213x/issues/10)) doesn't work at 210 MHz, see *Read and write at the same time* in [registers.md](registers.md).
  - *The 8051 code* itself is not in the pixel path: how fast it runs only decides how promptly the clock is switched (~0.1 ms at most on average). `hdmirx_poll()` took ~1.5 ms in one go, so it now lets the genlock run in between.

**Why there is no `3840×2160` output at 30 fps:** the MS2130 can't do it, whatever the firmware does. The output pixel clock rules it out alone, for every format, and for YUY2 so does USB. The memory comes on top. The limits were measured with the 2560×1440 modes on one MS2130; no 4K stream was tried. (4K30 as an *input* works, scaled down.)

| | 4K30 needs | the chip has |
|---|--:|--:|
| USB 3.0, YUY2 | 498 MB/s | ~458 MB/s, with the USB bus clock at 320 MHz or more |
| Output pixel clock | 249 MHz for the visible pixels alone, ~255 with the shortest blanking | 240 MHz (`0xF006` = 1) |
| SDRAM, one whole frame at 16 bits per pixel | 8.3 M pixels | 4.2 M pixels |

  - *Output pixel clock:* it is 480 MHz / (`0xF006` + 1), so the next step would be `0xF006` = 0. Written into a running 1440p30 stream it didn't give 480 MHz: only ~9 frames per second came, and none was read faster than at 120 MHz. Back at 1, the stream went on. This limit is for every format, so MJPEG or a format with fewer bytes per pixel doesn't get around it.
  - *SDRAM:* a whole frame only fits at half the width, with no more horizontal detail than 1080p.
  - Lower rates (24 or 15 fps) stay below the USB and pixel clock limits, but not the SDRAM one. They haven't been looked into.

**Live EDID:** presets are generated by `open-ms2130-ctl` (`build_preset()`), so the firmware only holds the built-in table. `edid set` stages 256 bytes over HID `0xA3`, reads the staging buffer back, applies, then compares the live EDID RAM with what it sent. The HPD low pulse is counted down in `hdmirx_poll()` (`EDID_HPD_LOW_POLLS`, ~600 ms), so it never blocks EP0. Expect the source to drop TMDS briefly, and with a mode change, a short NO SIGNAL. Debug variables: `edid_dbg_src` (0 built-in / 1 uploaded / 2 saved), `edid_dbg_saved`, `edid_dbg_last_result`, `edid_dbg_applies`, `hdmi_dbg_hpd_hold` (polls left with HPD low), `hdmi_dbg_edid_loads`. Run `edid-decode --check` on any new preset (`edid export`) and on the built-in EDID (`edid get`): all of them pass. Their VCDB sets QS = 1, so sources state the RGB range in the AVI Q bits; without it a Pi 5 forced to the non-default range sent Q = 0 and the range could not be detected.

**FRC mode** (≤ 1080p; for 2560×1440 see above)**:** the firmware boots in tear-free double-buffer mode (unless a different default was saved with `latency low --save`), which is right for OBS and recording. llmon switches to single-buffer low-latency while it runs, toggles with `L`, and restores the previous mode on exit. To measure the difference, compare `capture age` in llmon's title bar (about one frame, ~17 ms at 60 Hz). Look for a tear line in fast horizontal motion in low-latency mode, and check that tear-free mode has none. A live switch can also change the output timing (30 and 50 fps from 60 Hz). `video_update_framerate()` then waits for the output VSYNC, serving USB meanwhile, because inside the picture a shorter `htot` damages the frame (*`0xF622`* in [registers.md](registers.md)) and a shorter `vtot` can stop the output for 0.2 s.
Bandwidth: output fps comes from the live timing generator (`480 MHz / (0xF006+1) / (htot × vtot)`, so it shows the real cadence even when a 30 fps mode was committed), YUY2 frames are `w × h × 2`, and MJPEG frame sizes come from the encoder's `0xF829` counter, sampled at 10 Hz (average/peak over ~1 s). Bytes include the 12-byte UVC header per 30 KB payload.
Check it first when "llmon shows the wrong thing": it tells you whether the firmware thinks HDMI is locked, what it measured, and what the host committed.

### Restart through the ROM's flash loader
The MS2130S does this in another way, with a reset into its ROM: see [MS2130S.md](MS2130S.md#start-a-new-image-without-a-replug). This section is about the MS2130 and the MS2131.

`restart` resets the 8051 (`0xFFFF` = 1), which starts the firmware that is already in code RAM. Only the mask ROM's flash loader copies the flash to code RAM, and it only runs after power-on. HID op `0xA4` (`restart --reload`, and the flash tool after a verified write) makes it run again, on the MS2130 and the MS2131. All of this was measured on one MS2131, and the MS2130 takes the same code at the same two addresses (see **MS2130** below); the files are `src/reload.c`, `src/reload_catch.c` and `hid_handle_reload()` in `src/usb_hid.c`.

- **The switch, CODE `0xF20B`.** `0xFF11` bit 0 chooses what the 8051 executes: 1 = code RAM, 0 = the ROM, at once and for the whole CODE space, so the ROM goes on at the address after the write. From `0xF20B` that is `0xF20C`, the start of the loader. `reload_go()` sets what the loader was started with on the card (interrupts and timers 0/1 off, `P3.5` = 1, `PSW` = 0, `r0` = `0x7F`, `A` = 0) and jumps to the one `MOVX` there. Setting up the SPI controller first made no difference, so it does not.
- **The catch, CODE `0xF6E3`.** After a good load the ROM writes `0xFF11` = 1 and then `0xFFFF` = 1. Started this way, the first write switches at once, the ROM's reset write never runs, and the 8051 goes on in code RAM at `0xF6E3`. An image that ends below has old code RAM content there and the card hangs until a replug. So the image holds 8 bytes at that address that do the reset (`90 FF FF 74 01 F0 80 FE`). With them the new firmware started normally, with the same register values at `main()` as after power-on.
- **Image size.** The code of an image is therefore always `0xF6EB` bytes on both boards (63,263 with header and checksums: 3,645 more than before for the MS2131, 7,512 more for the MS2130, whose image was 55,751). Its last byte is at flash `0xF71E`, below the MS2131 card's serial number at `0xFC40` and below the settings and the saved EDID at `0x10000` and `0x11000`. The bytes between the firmware and the two pieces are `0xFF`, which the flash tool does not write, so a flash takes 2 pages more. The firmware itself must now end below `0xF20B`: `make verify` prints what is left (3,392 B for the MS2131 and 7,288 B for the MS2130 with SDCC 4.6.0 at the time of writing; `hw.c`, `main.c` and `video_want.c` sit between the two pieces, segment `RLDGAP` in the Makefile, up to 1,165 of 1,203 B) and fails when a piece is not where it must be, and `tools/pack_fw.py` fails when the code has grown into one (the linker does not notice).
- **Checks.** A reload into an image without the catch would hang the card. So the firmware reads the flash before it agrees: the header magic, a code length that covers the catch, and the same 8 bytes as its own at the catch's place (answer codes in [registers.md](registers.md)). The flash tool makes the same check on the file before it asks. Neither checks the checksums: the loader does.
- **The answer first.** The op only arms the reload. `usb_hid_poll()` leaves once the host has read the answer and that transfer's status stage is through; any other request in between calls it off.
- **What the host sees.** The card stays listed but silent while the loader reads the flash, leaves USB at the reset, and is back about a second later (MS2131). Saved settings are read again, live ones are gone, as after a replug.
- **Recovery.** With an image the loader does not accept (wrong magic or checksum) the card comes back as the ROM's own device (`534d:2130`) after 0.3 to 0.5 s, and `open-ms2130-flash -b ms2131` can write to it. Both tools report that and name the board for `-b`. This was seen on the MS2131 only. A card that does not come back needs a replug, which starts the flash image as always.
- **Which firmware does it.** The firmware that is running, so the old one during an update. A card needs one replug to get from a build without the op to one with it.
- **MS2130.** Built in, with the same code: the switch at `0xF20B`, the catch at `0xF6E3`, the same bytes and the same `reload_go()`. Tried on one MS2130: the card starts the long image after power-on, `restart --reload` had it back after 2.4 s, and a second image written without a replug was the one that ran afterwards. The cost is the image size above: an MS2130 image is 7,512 bytes longer than it was. Answer code 1 ("not in this build") stays reserved for a build without the reload code; these builds never send it, and hosts go by status page 4 `d4` b2.
- **The flash tool's part** is `start_image()` in `tools/open_ms2130_flash.c`, the same for Linux, macOS and Windows: after `Verified`, and only when the card says it is the board the image is for, runs open-ms213x with the op (status protocol 19 or newer, page 4 `d4` b2) and the image file has the catch. It sends the op, reads the answer, asks for status every 100 ms until the request fails because the card has left, lets go of the card, and lists the USB devices every 100 ms for up to 10 s. The card is back when as many cards with its product ID and serial number are listed as before the op (so a second card with the same serial number, or two cards without one, are not mixed up); one ROM loader more than before means it came back as that. The differences on Windows are in [The flash tool on Windows](#the-flash-tool-on-windows).
- **Tested on one MS2131:** 20 reloads in a row, a reload with HDMI connected and during a running capture (the capture ends as after a replug), from Linux and from Windows 11 with both tools. **Tested on one MS2130:** only what the **MS2130** point above says. **Not tested:** the tools' message for a card that comes back as the ROM loader, more than one card connected; on the MS2130 also many reloads in a row, a reload during a capture, an image its loader does not accept, and Windows.

### Sharing the Windows HID interface

Windows allows multiple clients to open the same HID interface. A second SET_REPORT can replace a pending reply before GET_REPORT reads it. To coordinate with the CLI, clients such as llmon can use the same named mutex within a Windows session.

1. Start with the SetupAPI HID interface path (`DevicePath`). Convert ASCII A–Z to lowercase and omit the terminating NUL.
2. Start the hash at `14695981039346656037`. For each UTF-16 code unit, XOR it into the hash, then multiply by `1099511628211` modulo 2^64.
3. Append the hash as 16 lowercase hexadecimal digits, including leading zeros, to `Local\open-ms2130-hid-`.
4. Acquire the mutex before the first SET_REPORT and hold it through the last GET_REPORT of a command, including any verification. Release it before sleeping between polls. The CLI waits up to three seconds and accepts ownership after an abandoned wait.

Run `make ctl-win-test` with MinGW and Wine, or `make ctl-win-test WINE=` in MSYS2, to test locking and simulated reply collisions.

### The flash tool on Windows

`tools/open_ms2130_flash.c` has two transports behind the same few functions (`open_card`, `close_card`, `hid_set`, `hid_get`, `vendor`, `usb_strerror`, and for the start of a new image `card_gone`, `release_card`, `scan_cards`): libusb, and the Windows HID driver (`make flash-tool-win`).

- **Slow protocol only.** `hidclass.sys` passes feature reports on and nothing else, so `vendor()` returns an error there, the `REQ_STATUS` probe fails and the tool takes the HID protocol (`0xF7`/`0xF8`/`0xFE`) for every card. open-ms213x serves it next to the fast one (`hid_handle_set_report()` in `src/hid_cmd.c`). Measured on Windows 11 with an MS2131 and a 62 KiB image: write 10 s and read 15 s with open-ms213x on the card, 16 s and 22 s through the ROM loader (the same as on Linux), and 37 s and 55 s with the stock firmware on the card.
- **Report framing comes from the card's report descriptor.** The driver wants the report ID in front of the 8 data bytes and refuses anything else. A descriptor without report IDs (stock MS2130 and MS2131 firmware) takes ID 0, which the driver leaves off the wire, so those cards get the same 8 bytes as from libusb. open-ms213x declares ID 1 and gets 9 bytes; both framings are accepted there. The tool reads the ID and length with `HidP_GetCaps` / `HidP_GetValueCaps` and finds the interface by its USB ID and feature report, not by `&MI_04`.
- **The card is held for the whole run.** It is opened without sharing (an open handle of another program makes that fail, and the tool stops before it sends anything), and the named mutex of the section above is taken once and kept until the end, or until the card leaves for a restart (next point).
- **Starting the new image (MS2130, MS2131).** As on Linux ([above](#restart-through-the-roms-flash-loader)), through `hid_set` / `hid_get`, with these differences. (1) There is no fast protocol to ask, so the tool takes the card for open-ms213x by its manufacturer string, which is `open-ms2130` on both boards. The product string is ignored. (2) Windows has no single error for a device that has left, so any error but a timeout on the handle ends the wait. Because such an error is no proof, and Windows may still list the old device for a moment, the card only counts as back after one listing without it; if it never leaves the listing the tool says so and asks for a replug. (3) The handle and the mutex are closed at that first error, before the first new listing: an open handle on a device that has left can keep Windows from finishing its removal. The card is not opened again: the listing reads its USB ID and serial number string through a handle without access rights, as `open_card()` does. (4) An interface that is listed but does not answer yet, or does not give its serial number yet, is simply not counted in that listing and asked again 100 ms later, for up to 10 s; the rule of `open_card()` that stops at such a card is not used here, since nothing is opened for writing. A listing that fails is asked again as well.
- **A check before anything else.** Firmware that doesn't know the framing answers with zeros. The tool reads the first 8 bytes of the flash first and refuses a card that returns only zeros, so that it neither saves a backup of zeros nor erases a card it can't read.

`make flash-test` runs the simulated cards twice: with libusb replaced, and with `-DFLASH_SIM_HIDCLASS`, where the tool is built as for Windows and the test plays the HID class driver (reports must match the descriptor, no vendor requests). It runs on Linux and needs no Wine. The Win32 calls themselves (SetupAPI listing, `CreateFileW`, the feature report ioctls, the mutex) are only compiled, not run. `tests/flash_select_test.c` does the same for the libusb build's choice of a card (two cards, a card that cannot be opened, a serial number that cannot be read). It also runs `tests/flash_win_select_test.c`: the Windows build's listing and choice of a card (`open_card()`, `feature_shape()`) and its start of a new image (`start_image()` with the Windows `scan_cards()`, `card_gone()` and `release_card()`), compiled on Linux against a simulated Windows API (`tests/fakewin/`), for cases no test machine has, such as a card Windows returns no report details for, a card that comes back as the ROM loader, or one that is listed again before it answers.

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
ms2130_reg vidstat ~/projects/open-ms213x/build   # decoded 0xF120 packetizer + firmware/watchdog variables
ms2130_reg usbstate                          # DSTS, EP5/EP7 DEPCMD, decoded EP7/EP5 TRB rings (needs 0xD5/0xD9 ops)
ms2130_reg dwc3reg C800 80                   # raw DWC3 registers;  dwc3mem FA00 100 = event buffer
```
`vidstat` resolves variables from the build directory (`.map` for globals, `.rst` for statics), so it must point at the build that is **actually flashed**.

Watchdog debug variables in `src/video.c` (find addresses with `grep wd_dbg build/open_ms2130.map`):
- `wd_dbg_pulse_cnt` / `wd_dbg_rearm_cnt` / `wd_dbg_vsync_cnt`: wrap-around counts of phase-0 `0xF12A` pulses, phase-1 full EP7/`0xF120` re-arms, and `0xF620` VSYNC-stall bridge resets. Read them before and after a stress run. `wd_dbg_snap[34]` holds the state at the first VSYNC-stall since boot (ticks since start, `0xF006`, `0xD156`, `0xF58E`, `0xF04C`, `0xF050`, `0xF007`, `0xF04D`, `0xF00B`, `0xF00C`, `0xF120`–`0xF137`) once `wd_dbg_snap_n` = 1; write `wd_dbg_snap_n` = 0 to capture the next one. Find the addresses in `build/open_ms2130.map`, and only write variables at addresses from the map of the build that is actually flashed.
- `wd_dbg_force`: write `1` (force a phase-0 pulse) or `2` (force a phase-1 full re-arm) with `ms2130_reg write <addr> 02` to exercise recovery paths on demand during a live stream.
- `vid_dbg_pwr_save` (default 1) / `vid_dbg_pwr_gated` / `vid_dbg_pwr_downs`: idle power gating of the video pipeline (see `video_power_down()` and registers.md "Idle power gating"). Write `vid_dbg_pwr_save = 0` to keep the pipeline running for A/B power measurements. It takes effect on the next stream start, and writing 1 re-gates on the next idle watchdog tick. Don't write `vid_dbg_pwr_gated` directly: the flag would no longer match the hardware.
- `vid_dbg_flushes`: post-stop packetizer flushes started (see `0xF12A` in registers.md). `vid_dbg_flush_ms` (default 20): minimum hold when a stream start ends a flush early; writable for experiments.
- `hdmi_dbg_avi_q` / `hdmi_dbg_avi_vic`: AVI RGB quantization bits (`0xFF` = DVI) and VIC that select the CSC input range (`hdmirx_rgb_full_range()`: explicit Q wins, else VIC > 1 = limited CE timing, VIC 0/1 and DVI = full). Also in status page 13 / `open-ms2130-ctl`.
- `hdmi_dbg_stalls`: relocks because the AVI InfoFrames stopped for ~1 s with the TMDS clock still there (`hdmirx_link_stalled()`; at most 3 in a row). Counts up when a source restarts its signal at the same clock and the receiver loses the data.
- `hdmi_dbg_no_frames`: `1` = the TMDS clock is there but no frames come in, shown as OUT OF RANGE (`hdmirx_watch_frames()`). Typical cause: a source sending more than 340 MHz (4K60 at 594 MHz), whose clock line runs at a quarter of the bit rate and looks like 1080p60. Back to `0` with the first InfoFrame, or after a few changes of the input timing registers.
- `hdmi_dc` / `hdmi_lock_clk` / `hdmi_settle_polls` (static in `src/hdmirx.c`, addresses in `build/hdmirx.rst`): deep-colour mode programmed into PHY reg `0x03` (`0` = 8 .. `3` = 16-bit, `0xFF` = unlocked), the CKM rate of the last PHY lock, and the polls left until the follow-up relock. Writing `0xFF` to `hdmi_last_band` forces a PHY relock on the next poll. Re-read the address after every build: adding a variable moves the others.
- `dwc3_dbg_cmd_timeouts` / `dwc3_dbg_to_ep` / `dwc3_dbg_to_cmd`: DEPCMDs whose CmdAct never cleared within 50000 polls (each one blocks the main loop, EP0 and HID for ~1 s). `dwc3_dbg_max_*`: slowest completed command.
- `sdram_dbg_cal[5]`: results of the SDRAM read-delay sweep (`video_sdram_calibrate()`) at 180, 210, 282, 306 (unused) and 273 MHz, 6 bytes each: the tap it chose at boot (`0xFF` = not tested or no tap passed; at 180 MHz stock's defaults then), the length of the passing run it is centred in (`0xFF` = not tested), and 4 bytes with the per-tap result (tap n = bit n & 7 of byte n >> 3). `vidstat` prints them as a `+`/`.` map next to the live `0xF5C1`. Noisy video that looks the same at every input rate, with errors in 2-pixel words, means a bad tap: try others live with `write F5C1 <tap>; write F5CF 82; write F5CF 02` (`0xF5CF` reads `0x02` while running). The boot map only applies while every un-gate does the full SDRAM power-up in `video_power_up()`; see `0xF5C1` in registers.md.
- `aud_dbg_stalls` (MS2130S): times the audio stream stood still without an event and was restarted (`audio_stall_poll()`).
- `usb_dbg_stalls`, `usb_dbg_stall_len`, `usb_dbg_stall_restarts` (MS2130S, `uvc_stall_poll()`): times a live stream sent nothing for 0.4 s (the audio is then restarted), how long the last one took (0.1 s units), and how often video and audio were both restarted because it still stood still after 0.7 s. `usb_dbg_stall_regs` (DSTS 0.1 s earlier, DSTS, DCTL, GSTS, GDBGLTSSM, GDBGLNMCC, GDBGBMU, GDBGEPINFO0/1, GEVNTCOUNT), `usb_dbg_stall_trbs` (24 words from `0xF830`) and `usb_dbg_stall_pkt` (`0xF720..0xF737`) are the state during the last one. `usb_dbg_pipectl`: `GUSB3PIPECTL` as the core reset left it.
- `restart_dbg_why` (MS2130S): how this run began: 0 = power-up or `restart --reload`, 1 = `restart`, `0x80` = watchdog. `usb_dbg_halted`: after a restart, 1 = the USB controller reported that it had stopped.
- `usb_dbg_evt_max`: most events found waiting in the DWC3 event buffer (write 0 to restart). It holds 64, but no more than 49 were ever read, so a reading in the forties can already be a full one, and with events lost USB can be dead until a replug. Live video raises next to no events: XferNotReady is switched off on EP 7 while the packetizer feeds it (`bulk_events()`), ~110 events per second instead of ~6,000 at 2560×1440 and at most 6 waiting instead of 46. It must be switched while the endpoint is idle: done during a transfer, no more video came. It is on again before the `CLEARSTALL` that follows a stop, because the next stream starts with it. Code that takes milliseconds still calls `usb_hid_drain()` in between, which only takes such events out and handles nothing. The MS2130S also has EP 5 events during its longer video starts: there `usb_hid_drain()` moves all other events to a queue of 32 (`usb_dbg_evq_lost` counts any that did not fit).
- `aud_dbg_end_timeouts`: EP 5 async End Transfers whose EPCMDCMPLT never arrived (cleared by `audio_watchdog_poll()` after ~500 ms).
- Audio clock lock at 48 kHz (`src_*`, `pkt_*`, `edge_*` in `src/audio.c`): `src_dbg_lock` (1 = the device clock follows the source and the ASRC is bypassed; else the servo below runs), `src_dbg_q` (source against the crystal, 16.8 = 1 ppm), `src_dbg_phase` (device minus source, 744661 = 1 sample; adding to it moves the phase), `src_dbg_n` (readings, 255 = settled), `src_dbg_k4` (quarter TMDS clocks per pixel), `src_dbg_resets` (measurements started), `pkt_dbg_long` / `pkt_dbg_short` (USB packets of 49 / 47 samples), `pkt_dbg_miss`, `pkt_dbg_wild` (errors of more than a packet, dropped instead of corrected), `edge_dbg_moves` (times the phase was moved away from where the clocks meet), `edge_dbg_row` (moves without 2 s of calm in between; 3 = the audio itself repeats samples, e.g. 24 kHz sent as 48, and there is only one move a minute). `aclk_dbg_on` = 3 switches the lock off for comparisons. Check with a tone whose period fits 48 samples (8 kHz left, 3 kHz right): every sample must equal the one 48 before.
- Audio clock servo (`aclk_*` in `src/audio.c`, run from `audio_watchdog_poll()` at ~10 Hz): `aclk_dbg_on` (1 = source lock or servo, default; 3 = servo only; 0 = nominal 64/625 divider; 2 = manual: `aclk_dbg_idx` picks the `aclk_n`/`aclk_m` pair, to check a pair's ppm with a tone capture), `aclk_dbg_idx` (pair in use, 5 = nominal, 2 on the MS2131S), `aclk_dbg_err` / `aclk_dbg_errf` (device minus host samples since the stream start, and its low-pass, in crystal clocks × 16: **8000 = one sample**; + = the FIFO after the ASRC is filling; settles at ~+35 samples with a +40 ppm crystal, the FIFO has ~±180), `aclk_dbg_d` (last interval's crystal − host time in clocks; within ±2 ticks of 0), `aclk_dbg_shift` (gain, 12 ≈ 2 ppm per sample) / `aclk_dbg_fshift` (low-pass, 4), `aclk_dbg_per` (tick period in clocks, `11265`; 0 stops the error integration), `aclk_dbg_skips` (intervals rejected: no SOF edge within 200 DSTS reads, or a reading > 2 ticks + 0.4 % off, e.g. SOFFN frozen while the SuperSpeed link idles in U1/U2 without a stream, or wrapped after a > 2 s main-loop gap), `aclk_dbg_uf` / `aclk_dbg_tk` (calibration sums: µframes and ticks of intervals ≤ 0.5 s; read differences, don't zero them byte by byte while it runs). Crystal vs host = `tk × per / (uf × 3000) − 1`; measure with a UAC stream open (the link must stay in U0).

All of these are shown by `ms2130_reg vidstat <build_dir>`. A healthy stress run leaves every counter at 0.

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
Find the capture card with `arecord -l`, then record while streaming video and switching modes:
```bash
arecord -D plughw:<CARD>,0 -f S16_LE -r 48000 -c 2 -d 5 /tmp/test_audio.wav
```
Check 10 ms chunks (`1920 B` each) for unexpected all-zero silent dropouts or clipping.

### 6. Validate Scaling & Placement
Pixel-exact 1:1 paths (e.g. `1080p` → `1080p`, `1440p` → `2560×1440`): the Pi draws `pat hash` (gray, a function of x and y) and `tools/check_hash.py capture.yuyv W H [X0 Y0]` counts every pixel more than 3 codes off (0 expected; a half-width store or bad SDRAM reads show up at once). Tearing: `pat counter` draws the frame counter in 16 strips from the first to the last line; `v4l2-ctl … --stream-to=- | tools/check_counter.py - W H --quiet` reports torn frames, where they tore and the counter steps (it reads frames from a pipe, so long 1440p runs need no disk).
With the Pi drawing `pat geom` (1-px border + fiducial squares) at each input mode, capture raw YUYV and run `tools/geom_check.py capture.yuv OUT_W OUT_H IN_W IN_H`: `dy`/`dx` are each fiducial edge's error from ideal in output pixels (0 or ±1 rounding for non-integer ratios). Cover 1:1, pre-scaler downscales (`1080p` → `720p` / `640×480`, `4K30` → `1080p`) and post-scaler upscales (`720p` / `1024×768` → `1080p`), and compare patch chroma (`pat patches`) between a 1:1 and a scaled capture.

### 7. Validate EDID Changes
After a change of `open_ms2130_edid` in `src/hdmirx.c`, flash the build, save the EDID the source sees (`open-ms2130-ctl edid get edid.bin`; the array itself has no padding and no checksums) and run:
```bash
edid-decode /tmp/edid.bin
```
Require **0 errors and 0 warnings** (including both block 0 and block 1 checksums and CEA-861 DTD offsets).

---

## 5. Common Failure Signatures & Triage

| Symptom | Likely Root Cause | Where to Look |
| :--- | :--- | :--- |
| **USB gone until a replug** (host: `device not accepting address`, `error -71`), e.g. when the input changes its mode during a YUY2 stream | The main loop was busy too long, or the DWC3 event buffer was full. Live video no longer fills it (`usb_dbg_evt_max`, see above). Blocking the main loop on purpose for 10–50 ms every 53 ms during a 2560×1440 stream still did it within 10–20 s on an MS2130, at the normal bus clock too, with next to no events waiting; the cause isn't known. The longest gap in normal use was ~2 ms, ~4 ms during live latency switches | `usb_dbg_evt_max`, `gl_dbg_gap_max`. Keep the main loop short |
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
| **2560×1440: a tear line, or one moving through the picture** | Genlock not locked (`gl_dbg_state` ≠ 2, no `0xE160` changes, or n = 0), or at the top: the read starts before the write (target too early for this source) | `vidstat` genlock lines; `gl_dbg_log` should stay within ±200 us. Sweep `gl_dbg_marg_big` with `check_counter.py` for a new source timing. |
