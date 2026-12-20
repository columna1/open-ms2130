# Building open-ms2130 with LUCC

With the lucc and open-ms2130 repositories side by side, run these commands
from open-ms2130. Both targets leave the USB device untouched.

```sh
make lucc
make lucc-sim
```

The first target produces `build/lucc/open_ms2130.bin`. The second builds
it if necessary, verifies the packed checksums, reports the static stack
estimate and runs the image in a host process. The normal SDCC build stays
in its original location. Use `LUCC=/path/to/lucc` to override the sibling
path. Only BOARD=ms2130 is supported by this port.

## Requirements

- Lua 5.4 or newer, SDCC including sdas8051 and the large-model libraries,
  Python 3, GNU Make and Git. Tested with Lua 5.5.1 and SDCC 4.6.0.
  Set SDCC_INCLUDE if the compiler's search paths use a custom layout.
- For simulation, a host C compiler and the local openms213x peripheral
  sources under `build/openms213x/emulator`. These sources are outside
  version control in this checkout. Set MODEL_DIR to use another copy.
  **Avoid make clean here** because it deletes the whole build directory,
  including the local peripheral sources.
- The first simulation fetches a pinned emu8051 revision into build/lucc.
  The Make rule generates a corrected copy of opcodes.c so stack accesses
  use indirect internal RAM above 0x7f. The upstream direct accesses would
  overwrite SFRs when the stack grows past 127.

## Recovery and one-boot trials

**This is application recovery only.** The recovery code and the trial share
one boot image. The first installation replaces the working image. A power
loss during programming, a bad startup or a failure in the common USB path
can still require external recovery. A backup alone cannot restore a device
that no longer accepts USB commands. Establish an independent way to recover
the specific board before installing this image.

Every cold boot starts in the SDCC recovery loop. It initializes SPI,
settings and USB and waits indefinitely for an explicit HID command. Video
and audio operation require a trial launch. A cold boot clears the launch
request. There is no persistent opt-in, timeout or automatic rollback.
If the application hangs, remove all power and reconnect to return to the
recovery loop. A USB bus reset alone does not restart the CPU.

Build the host tool with libusb development headers. The backup command reads
the entire SPI chip twice and saves a new file only if both reads match.
Keep backups outside build/. A full-chip dump includes settings and EDID and
is larger than the firmware container accepted by the USB updater.

```sh
make B=build/lucc ctl
build/lucc/open-ms2130-ctl list
build/lucc/open-ms2130-ctl -s SERIAL backup ../full.bin
python3 tools/pack_fw.py --verify ../full.bin
```

On a stick that already runs the guarded image, query the trial state with
`build/lucc/open-ms2130-ctl -s SERIAL trial`. Use `trial start` to request one
launch and then query again to confirm. The tool checks the recovery signature
before sending the command, waits for a running reply, and asks Linux to
attach the UVC driver if its initial probe failed. Repeating `trial start`
on a running trial retries driver attachment without restarting the CPU. The feature report is A4 followed by seven ASCII
bytes LUCCRUN. This prevents accidental launch and provides no authentication.
The recovery loop waits for the control status stage before handing off.
Starting a firmware write or erase in recovery disables trial launch for the
rest of the boot. The firmware updater is restricted to the first 64 KiB
on devices with recognized settings storage and is disabled during trials.
Use a cold boot to return to recovery before attempting an update.

## Compiler coverage

LUCC generates the application entry point, video/audio initialization
sequence, polling loop, EDID, settings (including CRC-16), SPI, HDMI colour
decoding, the HDMI receiver driver (hdmirx.c: PHY and CDR bring-up,
EDID RAM, hot-plug policy, lock and frame-rate tracking), the NO SIGNAL
and OUT OF RANGE screens (nosig.c), audio (audio.c: rate detection,
ASRC, FIFO recovery and the clock servo), UVC probe/commit, processing
unit controls and stream switching (uvc.c), and video setup: PLLs, scaler
and geometry, mode matching and fit, MJPEG and bridge setup, SDRAM
calibration and stream start (video.c). SDCC supplies
startup, interrupt vectors, the XINIT fixup, libraries (including the
multiply and divide helpers that LUCC calls), linking and a separate SPI
driver for early boot and the HID reflasher. SDCC also compiles audio.c's
Timer0 interrupt handler and tick counter alone (-DLUCC_AUDIO_ISR), since
LUCC has no inline assembly or interrupt handlers, and the part of uvc.c
the recovery loop runs (-DLUCC_UVC_BOOT: configuration descriptor,
uvc_init, uvc_stream_stop and two status getters), and video.c's
main-loop timing code (-DLUCC_VIDEO_TIMED: genlock, first-copy search,
read pacing, watchdog, statistics and everything they call), its naked
assembly, video_stream_stop and the status getters. That part never calls
the LUCC part. State shared by split files is global in the LUCC build, and
video.c's three shared __bit flags are bytes there. LUCC preprocesses the
remaining two drivers with SDCC headers and passes their pragmas to SDCC for code
generation. tools/outline.py shares repeated code in both kinds of module,
keeping OUTLINE_KEEP functions inline; LUCC's helpers stay in the LUCC area. The recovery loop runs without
executing LUCC-generated instructions. Both paths share USB code and RAM.
In recovery, HID status pages 0, 1, 2, 13, 14, 15 and 16 report no HDMI
input, no NO SIGNAL screen and no audio instead of calling LUCC code, USB
reset, alt 0 and CLEAR_FEATURE on the audio endpoint skip
audio_stream_stop(), and uvc.c skips
nosig_init() and nosig_stream_stop() (the launch calls nosig_init()). LUCC uses 16 bytes of SDCC's
overlay segment as scratch registers, which moves the stack start up.
See `lucc/targets/mcs51/README.md` for the ABI and supported operations.

The LUCC code area also holds const tables, such as the built-in EDID and
the NO SIGNAL font and JPEG headers, because LUCC places const objects in CODE next to the
functions that read them.

The controller needs the saved USB speed before launching the application.
SDCC builds a read-only settings reader with private state for that purpose.
The LUCC application scans the log again on launch. Both scans read up to
256 records. The second scan adds startup time and does not write to flash.

## Simulation scope

The harness loads the packed CODE payload at zero. It tests the update lock,
rejects a malformed launch, injects an infinite loop at the application entry,
resets the CPU and verifies a USB flash read while the fault is still present.
It then restores the two modified bytes in simulated CODE, runs three polling
passes, checks the USB device descriptor and tests a simulated page write
across 0xffff. It uses instantaneous SPI transfers, modeled register readiness
and a synthetic 5E 32 13 flash chip. It also uploads an EDID over HID,
checks both repaired checksums and the contents of DDC RAM and flash,
and clears the saved EDID. All simulated NOR writes are in memory.

The map gives the start and length of the LUCC code area. The simulator
rejects execution anywhere in this range before launch, including during
recovery status queries. It compares the settings status returned by SDCC
and LUCC, injects a bad CRC, fills the last slot, repeats an unchanged save,
and tests rollover, reboot and reset.

After launch the harness calls the linked HDMI decoders with synthetic
receiver register values. It checks all 2,048 combinations of colour space,
quantization and 7-bit VIC, the transition to DVI with no AVI header, and
all 16 deep-colour codes. This checks the register decoding and calling
convention. It does not simulate a physical HDMI signal or PHY training.

To replay a 512 KiB backup with blank or valid saved EDID, run the command
below. The harness replaces the first 64 KiB of its in-memory copy with the
new image before boot. The later test writes also stay in memory.

```sh
make lucc-sim FLASH_SNAPSHOT=../full.bin
```

The simulator skips the boot ROM. It does not establish physical USB
enumeration, flash recovery, streaming or timing. The stack report is a
static call-path estimate.

## Hardware test on 2026-12-20

This test used the earlier SPI and main-loop port. The subsequent register
allocator, code-size optimizations and native EDID, settings, HDMI
decoder and HDMI receiver ports have only been tested in simulation.
The simulator models receiver registers but not a physical HDMI link, so
the receiver port in particular needs a hardware trial.

One MS2130 with JEDEC 5E 32 13, initially running 7ef109f3, was tested on
Linux. The packed image had 62,635 bytes of CODE and SHA-256
`a3d334f04849b197b9a7704d80a9f67d5e905e4db0fd887494813a5b105ab06d`.
The running application identifies as c4db4eab with local changes.
Flash readback matched all 65,536 bytes of the firmware block. Settings and
EDID sectors matched the pre-install backup.

After physical reconnection the device appeared at 345f:2130 at 5 Gbps.
The trial query returned waiting, and HID read back the flash header and
JEDEC ID. Launch returned running. Linux initially left interface 0 unbound
during recovery. Attaching uvcvideo with libusb after launch restored the
video node. The host tool now includes this retry. The integrated host
command was retested in the already-running state.

The saved EDID was active, with 1024x768 HDMI input at 60 Hz. The host
received 180 YUYV frames at 1920x1080, 60 fps (746,496,000 bytes), then
decoded 150 MJPEG frames at 1920x1080, 50 fps without libjpeg warnings.
Simultaneous 48 kHz stereo S16_LE capture delivered 576,000 bytes in three
seconds. These short tests check transfer and decoding, not image quality,
audio content, long-term stability or crash recovery on physical hardware.

## Hardware test of the native receiver driver

Same stick, same day. The image had 61,690 bytes of CODE (11,083 from LUCC)
and SHA-256
`8e1310ca8d8f6ec32cb4ea9083d572a596c3ff95ece2eb19c4bf4c28f646431d`.
A full-chip backup taken before installation was saved outside build/.
After flashing, a full read matched the image, the rest of the 64 KiB block
was erased, and every byte past 0x10000 matched the backup.

After a cold boot, recovery reported no HDMI input as intended. The trial
launch locked the saved-EDID 1024x768 input at 60.002 Hz (TMDS 65 MHz) and
decoded AVI RGB full range. 0xF039 read 0x14, which selects full-to-limited
RGB scaling. The host received 180 YUYV frames at 1920x1080, 60 fps
(746,496,000 bytes), with pillarbox bars at Y 16 and 0.024% of pixels
outside 16..235 near scaled edges. It then decoded 150 MJPEG frames at
1920x1080, 50 fps without libjpeg warnings. Simultaneous 48 kHz stereo
capture delivered 576,000 bytes, all zero because the source was idle.

A Raspberry Pi 5 then drove the input. A 1 kHz, 48 kHz tone played on its
HDMI audio arrived at 1000 Hz with no dropouts in 10 ms blocks (the
occasional 36..39 dB block matches the ASRC phase steps noted in the
roadmap). Live EDID presets moved the Pi to 1080p60, 720p120 and 1440p30.
Each locked with the expected rate, TMDS clock and AVI range (limited for
CE timings, full for 1024x768 and 1440p30), and 60 MJPEG frames and 60
YUYV frames at 1920x1080 came through complete with Y in 16..237. After an
idle modeset the status reported 88.2 or 96 kHz audio. Raw ACR registers
read over HID showed the Pi keeps the previous mode's CTS until an audio
stream opens, so the calculation in audio.c is correct for the values it
receives. Three HDMI output off/on cycles each dropped to NO SIGNAL and
relocked at 1080p60. A 900-frame MJPEG stream across an off/on cycle
switched to the NO SIGNAL screen and back and delivered all 900 frames,
each decoding cleanly. Deep colour, 4K30 and long-term stability remain
untested.

## Hardware test of the native NO SIGNAL driver

Same stick and Pi source, image SHA-256 prefix 921800e0 (64,378 bytes of
CODE, 20,416 from LUCC, 134 bytes free). The first image of this port read
its JPEG SOF components as 0xFF: a static function's __code parameter was
looked up under its unprefixed name and read with MOVX. With that fixed,
MJPEG NO SIGNAL frames matched tools/nosig_jpeg.py byte for byte at
1920x1080, 1280x720, 640x480 and 2560x1440 (90 frames each, all four
animation phases), as did OUT OF RANGE at 1920x1080 (fit off and the
vid_dbg_bw_* budgets lowered over HID, then restored). YUY2 NO SIGNAL
showed the YUYV_BG background, text rows 468..551 and both indicator
colours. Streams of 900 YUY2 frames and 600 to 900 MJPEG frames switched
live -> NO SIGNAL -> live on HDMI off/on; YUY2 delivered every frame. In two
of five MJPEG runs the last live frame was truncated when the input
dropped, once appended to the first NO SIGNAL frame in the same buffer.
nosig_stream_start() restarts the UVC FID at 0 instead of continuing the
hardware path's FID, so this follows from the source, not the compiler.
NO SIGNAL -> live was clean in every run.

## Hardware test of the smaller LUCC code

Image SHA-256 prefix 5b482561: 60,985 bytes of CODE, 17,023 from LUCC,
3,527 bytes free. It adds the register/push allocation across calls, byte
narrowing, the new peephole rules and tools/outline.py on LUCC modules.
With the Pi as source: 1080p60, 720p120, 1440p30 and 1024x768 locked
(EDID presets) and 60 MJPEG plus 60 YUYV frames at 1920x1080 came through
complete in each. A 1 kHz tone at 48 kHz played after two HDMI relocks was
clean apart from isolated 10 ms blocks at 36-39 dB, as before. The first
tone after the trial launch was distorted (about 17 dB) for 0.58 s and
then clean; relocks did not reproduce it. MJPEG NO SIGNAL matched the
reference at four sizes, OUT OF RANGE at 1080p, and YUY2 NO SIGNAL showed
the same levels and text rows. Handovers behaved as with the previous
image, including the truncated last live frame in 2 of 3 MJPEG runs.

## Hardware test of the native audio driver

Image SHA-256 prefix 61eff2c2: 61,248 bytes of CODE, 20,904 from LUCC,
3,264 bytes free. With the Pi as source: a 1 kHz tone at 48 kHz over 62 s
drifted 9.9 samples (the Pi's clock against the host's, about 3 ppm) with
no step above 0.49 samples, and 99% of 10 ms blocks above 40 dB (the rest
at 36-39 dB, as before). While streaming, the servo's filtered error stayed
within about 4 samples, its table index moved between nominal and -36 ppm,
and it rejected no intervals. 44.1 and 32 kHz inputs came through at the
right frequency with no slips; at 44.1 kHz the hardware ASRC adds spurs at
3.9 kHz +- 1 kHz (-37 dBc), with its registers read back as expected
(0xF841 = 01, input 44100, output 192000). Ten one-second captures each
delivered exactly 48,000 frames. The first audio after the launch fades in
over about 0.3 s and steps twice in phase at 0.57 s, also with the
previous image's SDCC audio. Video capture at 1080p60 and MJPEG NO SIGNAL
(byte-exact) were unchanged.

## Hardware test of the native UVC driver

The first image (5aea78ec) stored committed frame intervals two bytes off:
LUCC aligned uint32_t struct members to four bytes while SDCC packs them,
and uvc_state is shared with SDCC code. LUCC now caps alignment at the data
model's max_align (1 here). The fixed image (0966ea30, 61,154 bytes of
CODE, 23,673 from LUCC, 3,358 free) enumerates in recovery with the same
1,675-byte configuration descriptor. After the launch the committed format,
size and rate matched the host's request for 1080p30 MJPEG, 720p120 YUY2,
1440p25 MJPEG, 480p20 MJPEG and 1080p60 YUY2, and streams of those modes
delivered every frame. In 32 runs of 1080p60 MJPEG (9,300 frames) one
frame, in the first stream after the launch, did not decode. Brightness
+40 raised mean luma by 40, saturation 0 removed chroma, ranges and
defaults read back as listed, and backlight compensation switched
pillarbox and stretch. NO SIGNAL (two sizes) and OUT OF RANGE matched the
reference byte for byte; turning fit on during an OUT OF RANGE stream went
live. Three MJPEG HDMI off/on handovers had no damaged frames and a
900-frame YUY2 stream delivered every frame.

## Hardware test of the native video setup code

Image SHA-256 prefix 77b9f87f: 61,918 bytes of CODE, 33,595 from LUCC,
2,594 free. video.c is 9,922 bytes from LUCC plus 11,032 from SDCC against
20,163 for SDCC alone (tables used by both parts are duplicated). The
1080p60, 720p120, 1440p30 and 1024x768 inputs locked and captured as
before, including the stored widths. 2560x1440 at 30 fps, 1:1 from a
1440p30 input, delivered 300 of 300 MJPEG and YUY2 frames in both latency
modes. Picture controls, NO SIGNAL and OUT OF RANGE (byte-exact), fit
switching and HDMI off/on handovers matched the previous image. The first
frame of a new YUY2 stream is sometimes the previous stream's buffer, in
part read with another stride (2 of 6 streams at 1080p, 3 of 6 at 1440p
here). Image 0966ea30, with SDCC video code, does the same (4 of 6 and 6 of
12), so this is not from the port.

## Hardware test of the native USB streaming and HID command code

Image SHA-256 prefix a5bfd13b: 62,056 bytes of CODE, 35,177 from LUCC,
2,456 free. LUCC now compiles dwc3.c's video bulk and audio isochronous
transfer routines (DWC3_PART_STREAM, 860 bytes) and usb_hid.c's settings and
EDID commands (HID_PART_LIVE, 722 bytes). SDCC keeps the USB stack the
recovery loop runs: core and EP0 setup, endpoint configuration and stop,
events and the HID dispatcher. Recovery enumerated as before and refused the
settings command; after the launch, the latency and fit setters, live EDID
read, preset switching and restore all worked. 720p120, 1440p30 and 1080p60
captured completely. A 32 s 1 kHz tone had no slips (largest step 0.32
samples), ten 1 s captures were 48,000 frames each, NO SIGNAL was byte-exact,
and three MJPEG and one YUY2 HDMI off/on handovers were clean.

Everything SDCC still compiles is on the recovery path (startup, rescue
SPI and settings, the USB stack, the UVC descriptors), hand-written assembly
(the Timer0 handler and par_sample), or video.c's main-loop timing code.
