# Building open-ms2130 with LUCC

LUCC compiles the firmware's C files as they are, with no changes for it.
With the lucc and open-ms2130 repositories side by side, run these commands
from open-ms2130. Both targets leave the USB device untouched.

```sh
make lucc
make lucc-sim
make lucc BOARD=ms2131
```

The first target produces `build/lucc/open_ms2130.bin`, the third
`build-ms2131/lucc/open_ms2130.bin`. The second builds the MS2130 image if
necessary, verifies the packed checksums, reports the static stack estimate
and runs the image in a host process. The normal SDCC builds stay in their
original locations. Use `LUCC=/path/to/lucc` to override the sibling path.

## Requirements

- Lua 5.4 or newer, SDCC including sdas8051 and the large-model libraries,
  Python 3, GNU Make and Git. Tested with Lua 5.5.1 and SDCC 4.6.0.
  Set SDCC_INCLUDE if the compiler's search paths use a custom layout.
- For simulation, a host C compiler and the local openms213x peripheral
  sources in `../openms213x/emulator`, next to this checkout and outside
  `build/`, so a clean build keeps them. They are outside version control.
  Set MODEL_DIR to use another copy.
- The first simulation fetches a pinned emu8051 revision into build/lucc.
  The Make rule generates a corrected copy of opcodes.c so stack accesses
  use indirect internal RAM above 0x7f. The upstream direct accesses would
  overwrite SFRs when the stack grows past 127.

## Boot and recovery

The LUCC image boots straight into the application, like the SDCC
firmware: there is no recovery loop or trial launch. Its USB stack, HID
flasher and settings reader are LUCC code. A LUCC image that hangs or
breaks USB before the HID flasher answers can only be recovered with an
external SPI programmer (for example a CH341A with a SOIC8 clip), or by
the MS2130 mask ROM loader if the image in flash is invalid. Keep a
programmer and a full backup before installing a LUCC image, and run
`make lucc-sim` first.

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

Earlier LUCC builds ran an SDCC recovery loop before the application and
needed changes to the sources; the hardware tests below say which build
each one used.

## Compiler coverage

`tools/lucc.mk` passes every C file of the board (`SRCS`) to LUCC at once,
which compiles them as one program into `firmware.asm`. SDCC assembles and
links it, with its library: the C startup (`__sdcc_gsinit_startup`: stack
pointer, XINIT copy and memory clearing) and the multiply and divide helpers
that LUCC calls. Nothing is compiled by SDCC.

- **Startup.** As SDCC does for the file that defines `main`, LUCC emits the
  reset vector, the interrupt vectors of the handlers declared there
  (Timer0's `aclk_t0_isr`) and the jump to `main`.
- **Assembly.** A `__naked` function whose body is one `__asm ... __endasm`
  block (`xinit_fixup`, `aclk_t0_isr`, `par_sample`, and the DWC3 register
  accessors such as `dwc3_reg_write`) goes to the assembler as written, in
  CSEG. Its parameters follow SDCC's convention, and LUCC defines the
  `_name_PARM_n` slots the assembly reads. Names of statics of the same file, such as `_par_src`,
  become LUCC's names for them, and the SFRs they use become equates. Other
  inline assembly is limited to `nop`.
- **Pointers.** LUCC pointers are 16 bits and address CODE or XDATA, which
  LUCC works out from what they point to across the whole program. A
  function whose pointer parameter receives CODE addresses from some calls
  and XDATA addresses from others gets one copy per combination:
  `ep0_send` and `ep0_put_bytes` take descriptors from code memory and HID
  and UVC buffers from XDATA, so each has a `__code1` copy. A cast to a
  `__code` pointer, such as the HID CODE-read command's
  `((const __code uint8_t *)0)[addr]`, reads code memory. A pointer that
  can address either space at run time carries a byte that says which, and
  each read through it tests that byte. Upstream's `hdmirx_load_edid` used
  one until it began reading the built-in EDID by index; the firmware has
  none now. LUCC
  rejects a store through such a pointer or passing one on, and a CODE
  address stored to memory or returned, rather than use the wrong space.
- **Other SDCC features.** `__bit` and `__data` variables become XDATA
  bytes, `__sfr` and `__sbit` declarations become direct accesses, and
  `__reentrant` is ignored: LUCC frames are static, so no function may run
  twice at once.

`tools/outline.py` shares repeated code in the LUCC area and leaves the
OUTLINE_KEEP functions inline, static ones included, as in SDCC builds. LUCC
uses 16 bytes of SDCC's overlay segment as scratch registers, which moves
the stack start up. See `lucc/targets/mcs51/README.md` for the ABI and
supported operations.

Const tables, such as the USB descriptors, the built-in EDID and the NO
SIGNAL font and JPEG headers, are in CONST, as with SDCC. The outliner's jump
shortening (`--area LUCC`) works on the LUCC area only.

The first assembly of `firmware.asm`, which only produces the listing the
outliner reads, warns about constants truncated to 16 bits: before outlining
the LUCC area is longer than 64 KiB. The second assembly and the link
check the final code.

Upstream places two pieces of reload code at the fixed addresses 0xF20B and
0xF6E3 (`#pragma codeseg RLDSW`, `RLDCATCH`), which LUCC puts in those areas.
The firmware has to end below 0xF20B. The SDCC build fills the gap between
the two pieces (RLDGAP, 1,203 B from 0xF230) with three files. The LUCC
build compiles one program, so it puts CSEG there instead: the naked
assembly functions and SDCC's library helpers (1,070 B on the MS2130).
LUCC lists CSEG last among the code areas, so the rest stays packed from 0.

| Board | SDCC: free below 0xF20B | LUCC: free below 0xF20B | LUCC: free in the gap |
|---|---|---|---|
| MS2130 | 4,616 B | 5,392 B | 133 B |
| MS2131 | 1,605 B | 1,298 B | 133 B |

On the MS2131, SDCC also puts edid.c behind the second piece (RLDEND, from
0xF6EB up to 0xFBCC), which leaves 76 B there. LUCC builds one program and
leaves RLDEND empty, so its 1,249 B there are unused.

The MS2130S and MS2131S link flat below 0xFC00 (pack_fw.py lays the image
out in banks) and have no reload pieces:

| Board | SDCC: free below 0xFC00 | LUCC: free below 0xFC00 |
|---|---|---|
| MS2130S | 13,212 B | 14,949 B |
| MS2131S | 8,229 B | 9,576 B |

(Upstream main 8330b04, LUCC ec788aa, 2026-12-29.) `make BOARD=ms2130s
lucc-test-boot` runs upstream's simulated boot test (uCsim) on the LUCC
build of an S board; it passes on both. The harness below models the
MS2130 only, so the MS2131 build has not run anywhere yet.

Before these sizes, LUCC's delay loops were several times too slow:
`delay_10us` counted in two bytes through an outlined decrement. On the
MS2130S simulated boot that set off the watchdog in NO SIGNAL's start. The
byte is now one register and the loop is `nop; djnz`, as with SDCC.

## Simulation scope

The harness loads the packed CODE payload at zero and boots it. It runs
three polling passes, checks the USB device descriptor, reads every HID
status page, reads flash and CODE over HID, and tests a simulated page
write across 0xffff. It uses instantaneous SPI transfers, modeled register
readiness and a synthetic 5E 32 13 flash chip. It also uploads an EDID over
HID, checks both repaired checksums and the contents of DDC RAM and flash,
and clears the saved EDID. Without a saved EDID it checks that boot loaded
the built-in table, read from CODE and padded with zeros (the table ends
at the next CODE symbol in the map), with its checksums. It injects a bad settings CRC, fills the last
slot, repeats an unchanged save, and tests rollover, reboot and reset. All
simulated NOR writes are in memory.

The harness then calls the linked HDMI decoders, if LUCC kept them as
functions (it inlines a static function with one caller, and then skips
this test), with synthetic receiver
register values. It checks all 2,048 combinations of colour space,
quantization and 7-bit VIC, the transition to DVI with no AVI header, and
all 16 deep-colour codes. This checks the register decoding and calling
convention. It does not simulate a physical HDMI signal or PHY training.

To replay a 512 KiB backup with blank or valid saved EDID, run the command
below. The harness replaces the first 64 KiB of its in-memory copy with the
new image before boot. The later test writes also stay in memory.

```sh
make lucc-sim FLASH_SNAPSHOT=../full.bin
```

The simulator skips the boot ROM but runs the image from its reset vector,
through SDCC's C startup, to main. It does not establish physical USB
enumeration, streaming or timing. The stack report is a static call-path
estimate.

The hardware tests below used earlier builds, before LUCC compiled the
unchanged sources: from the receiver driver to the USB streaming code, an
SDCC recovery loop with one driver at a time compiled by LUCC; from the
all-LUCC image on, every file but three SDCC pieces.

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

## Hardware test of the all-LUCC image

Image SHA-256 prefix bd9cd113: 61,490 bytes of CODE, 60,014 from LUCC,
3,022 free, worst-case stack 44 bytes. The stick booted straight into it at
5 Gbps with the flash-UID serial number and the same 1,675-byte
configuration descriptor. A full-chip HID read matched, and the image
reflashed the stick over USB with ms213x_flash (an SDCC build, then itself
again from that build); readback matched, and settings and the saved EDID
survived. Settings and EDID commands, 720p120, 1440p30, 1024x768 and
1080p60 inputs (MJPEG and YUYV capture complete), a 32 s 1 kHz tone (no
slips, largest step 0.32 samples), ten one-second audio captures of 48,000
frames, MJPEG NO SIGNAL (byte-exact) and a 900-frame YUY2 handover all
passed.

The genlock is now LUCC code. With the Pi's KMS counter pattern at 1440p60
(tools/pi_kms_pattern.py) captured 1:1 as 2560x1440 YUY2 at 30 fps, 900
frames per run, the LUCC image tore 4 frames in tear-free mode (the first
frame, then three bottom-strip tears in a row around frame 110) and 9 in
low-latency mode (bottom strip). The SDCC build of the same sources, on the
same stick and input, tore 4 and 4 in tear-free mode and 11 and 11 in
low-latency mode, at the same places. Per run, LUCC counted 25-41 genlock
outliers and 16-28 late output events against 1-3 and 3-8 for SDCC; late
input events and the longest main-loop gap (26-28 uframes, including HID
reads) were similar. In three MJPEG HDMI off/on handovers at 1080p60 the
last live frame before NO SIGNAL was truncated each time (the nosig.c FID
restart noted above, seen in 2 of 5 runs earlier and none with image
a5bfd13b), and the first frame of one stream did not decode.


## Hardware test of the unchanged sources (2026-12-21)

Image SHA-256 prefix f76e1c9a (commit 334345e, 59,420 bytes), all of it
compiled by LUCC from upstream main bb73c3a. It booted from LUCC's reset
vector through SDCC's startup at 5 Gbps with the flash-UID serial number
and the same 1,675-byte configuration descriptor. It reflashed itself over
USB with ms213x_flash, and full-chip readbacks matched; settings and the
saved EDID survived. 720p120, 1440p30, 1024x768 and 1080p60 inputs gave
complete MJPEG and YUYV captures. A 32 s 1 kHz tone had no slips (largest
step 0.32 samples) and ten one-second captures were 48,000 frames each.
MJPEG NO SIGNAL matched the reference byte for byte at 1920x1080 and
640x480. In three MJPEG HDMI on/off/on runs at 1080p60 the last live frame
before NO SIGNAL was cut off once (the nosig.c FID restart).

Tear test as above (Pi KMS counter at 1440p60, 2560x1440 YUY2 at 30 fps,
900 frames per run), now with the OUTLINE_KEEP functions inline:

| Run | Torn frames | Outliers | Late output events |
|---|---|---|---|
| Tear-free 1 | 32 (bursts at frames 259-309; one counter step of 6 where 2 is normal) | 10 | 11 |
| Tear-free 2-5 | 1, 0, 4, 1 | 0, 0, 2, 2 | 31, 32, 15, 15 |
| Low latency 1-2 | 10, 10 | 2, 1 | 12, 16 |

The SDCC build tore 4 and 4 frames (tear-free) and 11 and 11 (low latency)
with 1-3 outliers and 3-8 late output events per run; the earlier LUCC image
had 25-41 outliers and 16-28 late output events. Outliers now match SDCC,
late output events remain higher, and the first tear-free run's burst did
not recur in four more runs.

### Upstream b1308db on the stick (2026-12-29)

`recovery/ms2130-lucc-b1308db-d0c366d9.bin` (lucc-main a3232c7, lucc
5144e3b), written with upstream's open-ms2130-flash over the firmware it
replaced, which restarted into it without a replug. The full-chip readback
matched the image; settings and the saved EDID were unchanged. A second
write from the LUCC firmware itself verified too; that time the card came
back after the tool's 10 s wait (it re-enumerated on its own).

- Boot: USB 3 (5 Gbps), flash-UID serial, status and version over HID.
- Video, with the Pi 5 as source: 1024x768, 1080p60, 720p120 and 1440p30
  inputs gave complete YUY2 and MJPEG captures at the requested rates
  (720p120 output in YUY2 at 118.5 fps; MJPEG at that size goes to 60).
- Audio: a 32 s 1 kHz tone at a 720p120 input, no slips (largest phase step
  0.43 samples, no frequency offset); five one-second captures had 48,000
  frames each.
- NO SIGNAL: MJPEG at 1920x1080 and 640x480 at the requested rate, YUY2 at
  1920x1080 at 16.8 fps (below the rate, as the README says). 600 MJPEG
  frames through two plug-ins and an unplug during one stream all ended with
  an EOI marker.
- Tear test (upstream's tests/tearfree.py, Pi KMS counter at 1440p60,
  2560x1440 YUY2, tear-free): 0 of 3,600 frames torn in 40 starts, and 0 of
  1,080 in 12 starts with --stress.

### Smaller LUCC code on the stick (2026-12-29)

`recovery/ms2130-lucc-ec788aa-8899d00d.bin` (lucc-main 54ad6dd, lucc
ec788aa: 6,503 B free below 0xF20B), written with open-ms2130-flash over
the b1308db image above and verified; it re-enumerated on its own after the
tool's 10 s wait.

- Video, with the Pi 5 as source: 1080p60, 720p120, 1440p30 and 1024x768
  inputs gave complete YUY2 and MJPEG captures at the requested rates
  (720p120 in YUY2 at 119.0 fps).
- Audio, 720p120 input, six 34 s 1 kHz tones: no frequency offset in any.
  Five had no slips; the first had a one-sample slip about 1 s in and one
  back the other way at 26 s. Five one-second captures had 48,000 frames
  each.
- NO SIGNAL: MJPEG at 1920x1080 and 640x480 near the requested rate, YUY2
  at 1920x1080 at 18.3 fps. In three 600-frame MJPEG streams through two
  plug-ins and an unplug, two cut off the frame the input dropped during;
  every other frame ended with an EOI marker.
- Tear test (tests/tearfree.py, Pi KMS counter at 1440p60, tear-free):
  0 of 3,600 frames torn in 40 starts, 0 of 1,080 in 12 starts with
  --stress.

An INC/DEC rewrite of in-place 16- and 32-bit +1/-1 chains saved 97 B in
LUCC's output but cost 125 B of sharing in tools/outline.py, which only
shares straight-line runs, so it was not kept.
