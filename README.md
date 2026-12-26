# open-ms2130

Open-source 8051 C firmware and hardware register reference for MacroSilicon / UltraSemi **MS2130** USB 3.0 HDMI capture sticks, written from scratch with SDCC.

Also check out my related project [llmon!](https://github.com/columna1/llmon) It's a low latency preview/monitor for video devices like this. It even has special functionality to view stats and change settings for devices running open-ms2130. In combination with this project, you can get latency down to around 30ms @60fps (~3 frames). You even get extra latency benefits on stock ms2130 firmware

> [!WARNING]
> **Always back up your existing SPI flash before flashing:** `open-ms2130-flash -r backup.bin` (see [Build & Flash](#build--flash)).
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
- **USB 3.0 SuperSpeed & USB 2.0 High-Speed UVC 1.10 (`345f:2130`)** (High-Speed offers a reduced mode list, below): Both uncompressed **YUY2** and hardware-encoded **MJPEG** (`0xF800`–`0xF827`, baseline YUV 4:2:2, ITU-T T.81 Q=75) Bulk streaming on EP `0x83` via the MS2130 hardware video packetizer (`0xF120`–`0xF12F`) and Synopsys DWC3 circular 3-TRB DMA ring (**0% 8051 CPU usage** during live video streaming).
- **USB UAC 1.0 HDMI Audio**: 48 kHz 16-bit stereo LPCM Isochronous IN streaming on EP `0x82` (IF 2 Audio Control with Master Mute and Volume, 0 to −40 dB on a hardware gain stage; IF 3 Audio Streaming Alt 0/1) via the `0xF100`–`0xF109` hardware audio packetizer and automatic HDMI ACR (`N`/`CTS`) sample-rate detection + hardware ASRC (`0xF841`–`0xF847`), running simultaneously with 1080p60/720p120 video at **0% 8051 CPU usage**.
- **Live HDMI RX Capture & Animated `NO SIGNAL` Screen**:
  - Open-source 256-byte EDID (`720×400@70` for VGA text and PXE boot screens, `640×480`, `480p`, `576p`, `800×600`, `1024×768`, `720p60/120`, `1280×800`, `1280×1024`, `1440×900`, `1600×900`, `1080p24/30/50/60`, `2560×1440@60/30`, `3840×2160@30`), Synopsys DWC HDMI RX + multi-band Gen3 TMDS PHY lock, live HDMI AVI InfoFrame color-space auto-CSC (`RGB` / `YCbCr 4:4:4` / `4:2:2` / `4:2:0` + DVI fallback), and clean hot-unplug/replug recovery.
  - Firmware-rendered **`NO SIGNAL`** screen with a subtle animated status indicator streamed from DWC3 SRAM whenever HDMI is disconnected, in both YUY2 and MJPEG (the MJPEG frame is a CPU-composed DC-only baseline JPEG with one restart interval per MCU row, ~17 KB at 1080p, paced to the committed frame rate; one plain frame without restart markers goes before live video, so decoders that keep the restart interval, like Intel QSV, decode the live frames whole). Switches seamlessly to/from live HDMI hardware DMA on exact frame boundaries.
  - **`OUT OF RANGE`** screen (amber indicator) when the source is locked but can't be shown: sizes outside 320–4096 × 240–2160, or (with `open-ms2130-ctl fit off`) inputs too fast for the SDRAM at the chosen output mode. By default those fast inputs (e.g. `1080p75`/`90`/`120` into `1080p60`, garbled before) are stored narrower and shown slightly softer instead.
- **Supported UVC Modes & Hardware Scaling**:
  - **Sizes** (stock's 11, both formats): `1920×1080`, `1600×1200`, `1360×768`, `1280×1024`, `1280×960`, `1280×720`, `1024×768`, `800×600`, `720×576`, `720×480`, `640×480`, plus `640×360`, `384×216` and `320×240` for ambilight/LED grabbers such as HyperHDR (all at 60 fps even on USB 2.0, see [docs/COLOUR.md](docs/COLOUR.md)), and **`2560×1440`** (below). `720×576`/`720×480` are treated as square pixels (a 16:9 input is letterboxed to `720×404` in `720×480`).
  - **Native `2560×1440`, no rescaling** (YUY2 on USB 3.0, MJPEG on both speeds; `30`/`25`/`20`/`15` fps): a 1440p input is stored 1:1 and comes out pixel-exact (checked per pixel with `tools/check_hash.py`). The frame doesn't fit the two stock frame buffers, so it uses one 4M-pixel buffer that the output reads (at a 120 MHz pixel clock) while the input writes it. The SDRAM clock goes from stock's 180 MHz to 210 MHz while one of these modes streams (at 180 MHz the 2560-wide store was 97 % wrong pixels), and a genlock keeps the read just behind the write so frames don't tear. Input frames that aren't shown (every 2nd at `1440p60` → 30) are kept out of the buffer, or they would overtake the read. The output always runs at a whole number of input frames: 30 fps from `1440p60` (every 2nd frame) or from `1440p30` (every frame), 25 fps from `1440p50` (also when 30 is requested), 20/15 fps at 3:1/4:1. `4K30` is stored 2048 wide and stretched, 1080p and smaller inputs are upscaled. The method (210 MHz SDRAM, one buffer, 120 MHz read, genlock) comes from the MS2131 patches [ms2131-1440p-firmware](https://github.com/danilobreda/ms2131-1440p-firmware) and [ms2131-tools](https://github.com/nirbhayagga/ms2131-tools).
  - **Low latency at `2560×1440`**: ~6 ms less with `open-ms2130-ctl latency low` (~11 ms with `fast-sdram on`), and up to 17 ms on top of that for 30 fps console games. See [Latency Modes](#latency-modes-low-and-tearfree).
  - **YUY2**: `60`/`50`/`30`/`20`/`10` fps at every size (`1080p60` = 248 MB/s), plus `1280×720@120`
  - **Hardware MJPEG**: `60`/`50`/`30`/`20`/`10` fps at every size (~5–15 MB/s at 1080p, fine on USB 2.0)
  - **Frame rate as committed**: the requested rate is honoured and locked to the input wherever possible: 30/20/10 fps from a 60 Hz source take exactly every 2nd/3rd/6th frame (verified with a page-flipped frame counter, no tearing), and rates that aren't a divisor (50 fps from 60 Hz) free-run with the FRC dropping frames. A source at or below the requested rate is streamed at its own rate (a 30 Hz source → 30 fps for a 60 fps request) rather than with repeated frames. Lower rates also lower the pixel clock, as stock does.
  - **USB 2.0 High-Speed**: MJPEG as above; YUY2 at stock's High-Speed rates (`1920×1080`/`1600×1200@10/5`, `1360×768`/`1280×1024`/`1280×960@15/8`, `1280×720`/`1024×768@20/10`, `800×600@30/20/10`, `720×576@50/25/20/10`, `720×480`/`640×480@60/30/20/10`), and the three small sizes at `60/50/30/20/10`. Payloads are 15 KB instead of 30 KB, so each fits one Linux `uvcvideo` bulk URB. `open-ms2130-ctl usb2 on` forces High-Speed at boot, for testing on a USB 3.0 port
  - Automatic hardware pre-scaler (downscale, e.g. `4K30` / `1440p60` → `1080p`, `1080p` → `720p120`) and post-scaler (upscale, e.g. `480p` / `720p` → `1080p60`), with hardware aspect-ratio pillarboxing/letterboxing (`0xF62E`/`0xF646` inside `0xF63A`) and live stretch toggle via UVC Backlight Compensation (`0` = Stretch, `1` = Pillarbox/Letterbox).
- **UVC 1.10 Processing Unit Controls**: Live hardware Brightness (`-128..127`), Contrast (`0..255`), Saturation (`0..255`), Hue (`-128..127`), and Backlight Compensation (`0..1` = Stretch / Aspect-Ratio Pillarbox) via standard V4L2/OBS/UVC controls, with automatic per-stage BCSH bypass (`0xF6BE`/`0xF6BF`) preserving bit-exact full-range passthrough when neutral.
- **Native Low-Latency Tuning & Exact Frame-Rate Matching Out of the Box**:
  - Live-switchable SDRAM FRC buffer mode: tear-free double-buffer by default (for OBS/recording), or single-buffer low-latency (`0xF596=0x00, 0xF589=0x0F`, ~17 ms less latency, which llmon selects automatically) via HID op `0xA2` / `open-ms2130-ctl latency low|tearfree` (see [Latency Modes](#latency-modes-low-and-tearfree), also for what it does at `2560×1440`)
- **Persistent Settings**: boot defaults for the FRC latency mode, pillarbox, HDMI hot-plug policy, input fitting, the first-copy search and, on the MS2131, the HDR pass-through and the level of the 3.5 mm output are saved in SPI flash (`open-ms2130-ctl latency low --save`, `pillarbox off --save`, `hpd on-stream --save`, `fit off --save`, `fast-sdram on --save`, `hdr on --save`, `jack-level -20 --save`, `settings [reset]`) as CRC-checked records in a 4 KB sector at `0x10000`. They survive replugs and `ms213x_flash -w` reflashes.
  - Sharpening and luma/chroma range-lift bypassed (`0xF6B0=0x00, 0xF6BE=0x11, 0xF6BF=0x11` when neutral)
  - Dynamic input-to-output frame-rate matching using `HDMI_MD_FRAME_TICKS` (`0xE160`) and an incremental 2D `(htot, vtot, 0xF006)` solver — locks within ~3–20 ppm across 23.976/24/29.97/30/40/50/59.94/60/119.88/120 Hz to eliminate cadence judder and rolling tears (~34 ms end-to-end latency in low-latency viewers). The output phase is locked just behind the input as well, so the latency is the shortest possible one at every stream start
- **Live EDID Switching, No Reflash**: `open-ms2130-ctl edid set 1080p60` swaps the EDID the source sees and pulses HPD so it renegotiates on the spot. Presets: `1080p` (cap at 1080p, no 1440p/4K30), `1080p60` (force it), `1440p30` (2560×1440 at 30 Hz with only the mandatory 640×480 fallback), `1080p120` (offers 120 Hz to consoles, 1080p60 stays preferred), `720p120`, `4x3` (retro/BIOS), `hdr` (HDR static metadata + BT.2020 for HDR sources and splitters, 8-bit; see [docs/COLOUR.md](docs/COLOUR.md)); you can also load any 128/256-byte `.bin`, e.g. one dumped from your monitor. `--save` keeps it across replugs and reflashes (own SPI flash sector at `0x11000`), `edid default --save` goes back to the built-in one, and `edid get` dumps the live EDID for `edid-decode`. The [LLMon](https://github.com/columna1/llmon) launcher's **open-ms2130 settings** window offers the same settings, live status and a graphical EDID editor (modes, name, audio, checked with `edid-decode`).
- **Live Signal Telemetry & Unique Serials**: Read-only HID status op (`0xA1`) with the companion `open-ms2130-ctl` CLI (`make ctl`) reporting HDMI input mode, exact refresh rate, color space, TMDS clock, audio sample rate, the committed UVC mode, FRC mode, and the firmware's git build ID while streaming. The USB serial number is the SPI flash factory 128-bit Unique ID, so multiple sticks get distinct, stable IDs.
- **Always USB-Reflashable**: Full [`ms213x_flash`](https://github.com/steve-m/ms213x_flash)-compatible HID vendor protocol on Interface 4 (`0xB5`/`0xB6`/`0xC5`/`0xC6`/`0xF7`/`0xF8`/`0xFE`), initialized before video/HDMI so firmware updates stay over USB 3.0. `0xFE` erases only the 64 KB image block (not the whole chip) when the flash has room for the settings sector. That block includes everything stock firmware keeps below `0x10000`. The MS2131 serial at `0xFC40` is read first and written back after the erase; anything else there needs a full 64 KiB backup to get back.

## Latency Modes: `low` and `tearfree`
One setting trades latency against guaranteed whole frames. What it does depends on the output mode:

| Output mode | `tearfree` (default) | `low` |
| :-- | :-- | :-- |
| **Up to `1920×1080`** | two frame buffers, every frame is whole: **33.3 ms** at 60 Hz | one frame buffer: **16.6 ms**, also for 30 fps from a 60 Hz source. No tear line while the output is locked to the input (below) |
| **`2560×1440`** | shows the newest input frame, and every frame is whole: **32.3 ms** | shows the newest input frame too, and reads it out faster: **26.6 ms** (USB 3.0), or **20.7 ms** with `fast-sdram on` (below), and picks the first copy of 30 fps games (below). Tears are rare |

The times up to `1920×1080` are from the start of the source's scanout to the complete UVC frame (`1080p60` input, YUY2, one setup). The output is locked to the input there, so they are the same at every stream start. (Before, they were up to 16 ms longer, at random.) This needs a rate that the input rate can be divided by: 50 fps from a 60 Hz source, for example, runs freely, and with `low` it can tear.

The `2560×1440` times are measured the same way (`1440p60` input, 30 fps YUY2 output; from a 1440p50 input `low` takes 23.8 ms, with `fast-sdram on` 20.8). Your viewer and display add their own. `low` needs ~367 MB/s from the USB port while a frame is sent; if it can't keep up, the stick reads a bit slower after a second or two (21.0 ms with `fast-sdram on`, and 24.3 ms if that is still too fast). Programs that keep reading the stick's status or controls (`open-ms2130-ctl watch`, for example) slow the video down: every request costs ~0.15 ms of the frame it falls into. In older firmware the latency setting had no effect at `2560×1440`. `low` is only faster with 1440p inputs above 40 Hz; with others (`1080p60` upscaled, for example) both settings read the frame the same way.

**Fast SDRAM clock (off by default).** The 20.7 ms need the stick's SDRAM at 282 MHz, an overclock of 57 % (stock runs it at 180, the other `2560×1440` modes at 210). So far this has been tested on one MS2130 and one MS2131 stick, for minutes at a time. To try it: `open-ms2130-ctl fast-sdram on --save`, then replug the stick. Chips differ, so with this setting saved the firmware tests at every boot whether this one is fit for it, with a margin (at 306 MHz), and otherwise stays at 210 MHz. `open-ms2130-ctl status` shows the result and the clock in use. It only runs that fast in a `2560×1440` stream that was started with `low`. If you see speckles or garbled blocks there, turn it off again with `open-ms2130-ctl fast-sdram off --save`; the SDRAM then never runs above 210 MHz, not even for the test.

```bash
make ctl                                      # builds build/open-ms2130-ctl (needs libusb-1.0; Windows: see below)
build/open-ms2130-ctl latency                 # show the current mode
build/open-ms2130-ctl latency low             # switch now, also while streaming
build/open-ms2130-ctl latency low --save      # and keep it as the boot default
build/open-ms2130-ctl latency tearfree --save # back to the default
```
The saved mode is stored on the stick, so it also applies on another PC or OS. [llmon](https://github.com/columna1/llmon) selects `low` by itself while it runs.

**Which one?** `low` for playing through the capture card, `tearfree` for recording, or if you see tearing.

**30 fps console games at `2560×1440`.** A console sends a 30 fps game at 60 Hz, so every picture arrives twice, and the 30 fps output takes one of the two. Which one used to be random at every stream start, and the second copy is 17 ms older. With `low`, the firmware detects this and moves to the first copy, about a second after a stream start or after the game drops a frame. It needs:
- **YUY2** output (so USB 3.0). With MJPEG you still get the newest frame, but not the first-copy search.
- A ~60 Hz `2560×1440` input and the 30 fps output mode.
- Motion in the bottom lines of the picture. With black bars or a still picture there it keeps the copy it has.

**What you may notice with `low` at `2560×1440`:** to find the first copy, the firmware briefly reads the end of single frames later. On the first copy of a 30 fps game that is invisible. With other content (60 fps games, film), or before the first copy is found, the bottom ~70 lines of those frames can be one input frame newer, every few seconds and more often right after a start or a hitch in the game. `tearfree` avoids that. `open-ms2130-ctl first-copy off` (add `--save` to keep it) turns only the search off and keeps the low latency, the better choice for 60 fps content.

## Compared with the Stock Firmware
Measured against a stock stick (`UltraSemi` / `USB3 Video`, `bcdDevice 31.00`) on the same host over USB 3.0. The stock EDID is from the `25ce_b559` image. The stock USB 2.0 rows were measured on a USB 2.0 port; they match the vendor table in the [YuzukiLOHCC-PRO](https://github.com/YuzukiHD/YuzukiLOHCC-PRO) repo (`Bitmap/reslist.png`) except that MJPEG `1600×1200` tops out at 50 fps. Stock picture tests used a Raspberry Pi 5 KMS source (`tools/pi_kms_pattern.py`) into the stock stick over USB 2.0. Rows marked *not measured* still need an A/B test.

| | Stock firmware | `open-ms2130` |
| :-- | :-- | :-- |
| **UVC output sizes** | 11: `1920×1080`, `1600×1200`, `1360×768`, `1280×1024`, `1280×960`, `1280×720`, `1024×768`, `800×600`, `720×576`, `720×480`, `640×480` | the same 11, plus `640×360`, `384×216`, `320×240` (60 fps YUY2 also on USB 2.0), and `2560×1440@30/25/20/15` stored 1:1 from a 1440p input |
| **UVC frame rates** | 60/50/30/20/10 on every size. Committed rates are honoured (30 → 30.01 fps and 10 → 10.00 fps measured) | 60/50/30/20/10 on every size, plus `720p120`. Committed rates are honoured and locked to the source where they divide it (60 Hz → exactly every 2nd/3rd/6th frame for 30/20/10 fps) |
| **Above 60 fps** | no | `1280×720@120` YUY2 |
| **USB 2.0** | separate, smaller mode list: YUY2 only at low rates (`1080p@10/5`, `720p@20/10`, `800×600@30/20/10`, `640×480@60/30/20/10`…), MJPEG up to `1080p50` / `720p60`. Streams cleanly (`640×480@60` YUY2, `1080p50` MJPEG: 0 errors; `1080p@10` YUY2 needs ~42 MB/s and runs at full rate only on a good port) | stock's YUY2 list; MJPEG at 60/50/30/20/10 on every size (`1080p60` works). 84 of 84 modes exact on the port stock was measured on. The four YUY2 modes that need ~41.5 MB/s (`1080p@10`, `1280×1024@15`, `720×576@50`, `720×480@60`) depend on the host's High-Speed bulk throughput, as on stock |
| **Aspect ratio** | always stretches to the UVC frame | pillarbox/letterbox in hardware (default), or stretch |
| **HDMI input (EDID)** | up to `1080p60`, `3840×2160@30`, `4096×2160@30` (both verified, scaled with symmetric borders), and `4K50/60` as YCbCr 4:2:0 (untested: the Pi 5 driver doesn't offer 4:2:0-only modes). Also `1280×960`, `1280×768`, `1440×576`, 21:9 VICs, `1080p25`, `720p24/25/30`. No `720p120`, no `1440p` | up to `1080p60`, `720p120`, `2560×1440@60/30`, `4K24/25/30`. No 4:2:0 `4K50/60`, no `4096×2160`, no `1280×960` |
| **EDID** | fixed in the firmware (it also describes itself as a monochrome display) | live switching and presets over HID, a saved custom EDID, QS set so the RGB range is explicit |
| **RGB quantization range** | ignored: limited RGB is correct, but full-range RGB comes out as Y 0..255 with chroma clipped at 254 (crushed blacks, too much contrast). Measured with Pi 5 RGB patches | full-range RGB converted to limited; range picked from AVI Q / CTA-861 rules |
| **FRC latency** | double buffer | tear-free double buffer by default (same layout as stock), live switch to single-buffer low latency (~17 ms less) |
| **Frame-rate matching** | output free-runs: a 59.94 Hz source gets a repeated frame every ~16 s (968 frames) | output timing locked to the measured input rate (~3–20 ppm), no cadence judder |
| **HDMI hot-plug (HPD)** | raised only while an app streams video or audio, so the source sees the display appear and disappear (a modeset on every stream start, ~1 s before the first real frame) | always raised by default, so the source stays connected; `open-ms2130-ctl hpd on-stream --save` gives stock's behaviour (35 mA idle) |
| **No signal** | black frames | animated `NO SIGNAL` screen (YUY2 and MJPEG) |
| **Picture controls** | Brightness/Contrast/Hue/Saturation `0..100` | the same four (hardware ranges, bit-exact bypass at neutral), plus Backlight Compensation as the aspect toggle |
| **Audio** | UAC 1.0, 48 kHz stereo, Mute only | UAC 1.0, 48 kHz stereo, Mute and Volume (0 to −40 dB) |
| **USB serial** | hard-coded in the image (`20210623` on USB 3.0, `20210621` on USB 2.0), so every stick is identical | SPI flash 128-bit UID, unique per stick |
| **Telemetry / settings** | none | `open-ms2130-ctl`: input mode, exact refresh, colour space, bandwidth, build ID. Settings persist in flash |
| **Power (KM003C, USB 3.0, Pi 5 1080p60 source)** | idle 13 mA (HPD low, so the source stops transmitting; link suspended), audio-only 164 mA, 1080p60 YUY2 184 mA, MJPEG 185 mA | idle 100 mA with HDMI locked (HPD stays high, so the source keeps driving TMDS; 34 mA with no signal), audio-only 129 mA, 1080p60 YUY2 180 mA |

## Known Issues
- **USB 2.0 High-Speed: YUY2 is limited to low frame rates** (stock's list, e.g. `1080p@10`, `640×480@60`), and the four modes at ~41.5 MB/s need a port that sustains it (on one AMD CPU xHCI port behind hubs they ran at 87–97 % of the rate; on the chipset port, full rate). Use MJPEG on USB 2.0, or a USB 3 port, cable and hub.
- **The YUY2 NO SIGNAL screen streams below the committed rate** (~11 fps at 1080p on USB 3.0, ~23 fps at 640×480 on USB 2.0) because the CPU sends it in hundreds of row-sized transfers per frame. The MJPEG NO SIGNAL screen runs at full rate. (Fixed: before 2026-12-09 no mode streamed at High-Speed, because 30 KB payloads spanned two of Linux `uvcvideo`'s 16 KB High-Speed URBs.)
- **HDR is passed through, not tone-mapped, and 10/12-bit deep colour is reduced to 8 bits.** Deep colour input (e.g. behind a splitter that forwards a TV's EDID) is decoded correctly, but the built-in EDIDs don't advertise it because the capture is 8-bit anyway. A source switching colour depth causes two short glitches (PHY relock, then a follow-up ~2.5 s later). See [docs/COLOUR.md](docs/COLOUR.md).
- **Inputs wider than 1920 px lose horizontal detail in the ≤ 1080p output modes.** There they are stored at half the input width (`2560×1440` → 1280 wide, `4K` → 1920 wide) before scaling to the output, to stay within the pre-scaler/SDRAM write rate. Use the `2560×1440` mode for full detail.
- **`2560×1440` modes:** with `latency low`, the first 1–5 frames after a stream start can tear while the genlock locks in, and content that isn't a 30 fps game can show the bottom ~70 lines one input frame (17 ms) newer every few seconds (more often right after a start). See [Latency Modes](#latency-modes-low-and-tearfree). The SDRAM runs 17 % above stock's clock while they stream (as in the MS2131 patches), or 57 % with `latency low` and `fast-sdram on` on chips that pass the boot test (tested on one stick, for minutes at a time, not months). Requested rates that aren't a whole number of input frames are rounded to one (30 → 25 fps from 50 Hz). On USB 2.0 (MJPEG only) very detailed content can exceed the link: noise-like 1.77 MB frames ran at ~22 fps instead of 30. The YUY2 NO SIGNAL screen at this size streams at ~5 fps.
- Upscaled modes (e.g. `720p` → `1080p`) lose the bottom output line (it is black); downscales are exact. After a long `720p120` stream the next stream sometimes starts with ~15 short frames until the watchdog resets the bridge (also in older builds). The first frame after a mode switch can show the previous mode in its top rows. Live ↔ NO SIGNAL handovers have a short freeze or gap. Details in [ROADMAP.md](ROADMAP.md).

## Supported Hardware & Current Scope
- **Tested on:** MS2130 USB 3.0 HDMI capture sticks (standard 25-series SPI NOR flash) on USB 3.0 SuperSpeed. USB 2.0 High-Speed works with a reduced YUY2 list (stock's) and every MJPEG mode.
- **MS2131 (experimental, `make BOARD=ms2131`):** runs on two cards so far (PCBs `MS2131_V1.2_20230416` and `U166-C-V1_2`, an Xbox Series S or a laptop as the source, one 1440p monitor, Linux host). Working there: capture, USB audio, HDMI OUT with and without a stream, the monitor's EDID passed on to the source, the status LEDs (HDMI input locked, monitor on HDMI OUT, stream open; on the `U166-C-V1_2` board the one by the USB port is always on, whatever the firmware does, so only the two HDMI ones follow there), and reflashing over USB. On the second card, HDR from a laptop reached an HDR monitor on HDMI OUT (`open-ms2130-ctl hdr on`, see [docs/COLOUR.md](docs/COLOUR.md#hdr)). The 3.5 mm output and its level setting (`open-ms2130-ctl jack-level`) were checked by ear on both cards. The microphone jack carried a line-level signal into the USB audio on the second card (it replaces the HDMI sound while plugged in, as stock). Not tested: a real microphone, a console as the HDR source, other sources, monitors and boards. Make a full 64 KiB backup first (see [Build & Flash](#build--flash)), and don't flash the MS2130 build: HDMI OUT stays dead with it.
- **MS2130S (experimental, `345f:2132`)** — [Simulate boot, verify a backup and read stock registers](docs/MS2130S.md). HDMI input, video capture and audio work, with every video mode of the stock firmware: YUY2, MJPEG, NV12 and RGB24, up to `2160p60` and `1080p240` in MJPEG. Tested on one card, over USB 3.0 and 2.0. After each plug-in, leave it connected to a running PC for about 5 seconds, otherwise the next one starts the ROM loader and the firmware has to be flashed again. Never flash the MS2130/MS2131 images to an MS2130S.
- **MS2131S** remains untested.
- **Current scope:** Uncompressed YUY2 and hardware-encoded MJPEG output (stock's 11 sizes from `640×480` to `1920×1080` plus `640×360`/`384×216`/`320×240`, at 10 to 60 fps plus `720p120`, and `2560×1440` at 15 to 30 fps, scaling HDMI inputs from `640×480` up to `3840×2160@30`) and 48 kHz 16-bit stereo PCM audio (32 and 44.1 kHz HDMI audio is resampled to 48 kHz by the hardware ASRC at the correct pitch, but with audible-quality limits (~−35 dBc images); 88.2 and 96 kHz go through the resampler too, at lower quality than 48 kHz; 176.4/192 kHz is not supported, and the EDIDs only advertise 32/44.1/48 kHz). Idle power gating is in (132 → 100 mA idle); further improvements are planned — see [ROADMAP.md](ROADMAP.md).

## Toolchain
Install **SDCC 4.2.0 or newer** (Small Device C Compiler; releases are built with 4.6.0) and Python 3; check with `sdcc --version`, and if your distribution ships an older one, use the [SDCC release](https://sourceforge.net/projects/sdcc/files/) instead:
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
Compiles the 8051 C firmware (~49 KB of code for MS2130 and ~53 KB for MS2131; the linker allows 64,512 bytes, `--code-size 0xFC00`; an image for either chip is always 63,263 bytes, because 8 bytes of it sit at a fixed address near the end) with `sdcc` and packs `build/open_ms2130.bin` in the MS2130 `3C C3` flash image format with verified header and code checksums (`make verify` re-checks an existing image).

Back up your existing firmware, then flash over USB with our own tool (Linux and macOS, needs the libusb-1.0 development files; for Windows see [below](#open-ms2130-flash-on-windows)):
```bash
make flash-tool
build/open-ms2130-flash -r backup.bin   # the whole 64 KiB
make flash                              # or: build/open-ms2130-flash build/open_ms2130.bin
```
For an **MS2131**, add `BOARD=ms2131` to every `make` command; the files are then in `build-ms2131/`. The tool works with open-ms2130, the stock firmware and the ROM loader, and verifies what it wrote.

**It refuses an image for another board.** Every open-ms2130 and stock image seen so far contains the USB ID it enumerates with, and the tool compares that with the card's before it erases anything. Two cases need `-b ms2130`, `-b ms2131` or `-b ms2130s` to say what the card is: a card in the ROM loader, which has the same ID on both boards, and a card that already got the firmware of another board. Read the marking on the chip or the card's label first.

**MS2131** cards store their own 8-digit serial one digit per byte at flash offset `0xFC40`, after the code ([#1](https://github.com/columna1/open-ms2130/issues/1)). A full backup (`-r`) includes the serial. When restoring a backup from another card, the flasher keeps the destination card's valid serial and verifies the result with that substitution. If the destination has no valid serial, the backup can restore it. A separate `-v` compares the original file byte for byte, so it reports a difference for a donor backup.

On MS2130 and MS2131, both protocols write the header last. The HID path checks that the first and last firmware pages read as erased before programming. If an update fails, leave the card plugged in and retry. To select a card, use `open-ms2130-ctl list` and pass `-s SERIAL` to the flasher. The flasher omits serial numbers from its output.

[`ms213x_flash`](https://github.com/steve-m/ms213x_flash) still works, on Windows too, but **does not check the board**. Its `-r` leaves out the MS2131's serial number ([steve-m/ms213x_flash#4](https://github.com/steve-m/ms213x_flash/issues/4)), and the first flash from stock firmware erases it. Version 0.10 exits with a non-zero code after a successful write; the write is good when it prints `Successfully written and verified flash`.

Unplug and replug the stick to boot the new firmware.

**No replug after a flash.** When the card already runs an open-ms2130 build with the reload command, the flasher starts the new firmware itself: after `Verified` it asks the running firmware to restart through the chip's ROM loader, which loads the flash again as a replug does, waits, and prints `The card restarted and runs the new firmware`. The card is off USB for about a second (measured on an MS2131). `-n` skips this. It is the old firmware that does the restart, so the first flash of a build with this feature still needs one replug; so does a card on stock firmware, an MS2130 or MS2131 in the ROM loader, and an MS2130 or MS2131 image without the feature (an older release). `open-ms2130-ctl restart --reload` does the same without flashing. If the ROM loader does not accept the image, the card comes back as the ROM loader (`534d:2130`) and both tools say so: flash again with `-b ms2130` or `-b ms2131` (the tools name the one), no replug needed. If the card does not come back at all, replug it. The Windows build of the flasher does the same, with the same messages; there this step has only run against simulated cards so far (`open-ms2130-ctl.exe restart --reload` has run on Windows 11 with a card). Measured on one MS2131 so far. On one MS2130 the same code worked in a shorter test: `restart --reload` had the card back after 2.4 s, and an image written without a replug was the one that ran afterwards. Details in [DEVELOPMENT.md](docs/DEVELOPMENT.md#restart-through-the-roms-flash-loader). An MS2130S does it in another way ([MS2130S.md](docs/MS2130S.md#start-a-new-image-without-a-replug)): there the image needs no extra code, but without a valid image in the flash the card needs a replug. The flasher also starts the image it has written through an MS2130S's ROM loader.

### `open-ms2130-ctl` on Windows
The control CLI uses the Windows HID driver that already serves the stick, so it needs no libusb, no Zadig and no driver change, and it can run while a viewer or llmon uses the stick. Build one static `open-ms2130-ctl.exe` (Windows 10 or newer) by cross-compiling from Linux, or natively in MSYS2:
```bash
make ctl-win                                          # mingw-w64 (Debian/Ubuntu: gcc-mingw-w64-x86-64)
make ctl-win WIN_CC="zig cc -target x86_64-windows-gnu"  # or with zig
make ctl                                              # in an MSYS2 UCRT64 shell: pacman -S mingw-w64-ucrt-x86_64-gcc make
```
The commands are the same as on Linux. `list` shows each stick's serial number, with no bus/address numbers.

On Windows, CLI processes take turns using the same stick. `watch` releases it between updates and skips a refresh if the device is busy. If another HID tool keeps interrupting commands, pause its polling and try again. If a change could not be confirmed, check the current setting or `edid info` before repeating it. Close other HID clients, including `watch`, before running `flashread`, which needs exclusive access.

### `open-ms2130-flash` on Windows
> **Tried on one machine so far**: Windows 11 with MS2131 cards (backup, verify and write with open-ms2130 or the stock firmware on the card, and a write through the ROM loader) and an MS2130 stick with open-ms2130. Not tried: an MS2130 with stock firmware or in its ROM loader, and the MS2130S. Please report how it goes.

The flasher also builds as one static `open-ms2130-flash.exe` that uses the Windows HID driver, like the control CLI: no libusb, no Zadig, no driver change.
```bash
make flash-tool-win                                   # mingw-w64, or WIN_CC="zig cc -target x86_64-windows-gnu"
make flash-tool                                       # in an MSYS2 UCRT64 shell
```
The options and all checks are the same as on Linux: the board check, the image checks, `-r` backups that never go over an existing file, the MS2131 serial number, the header page last, the verify pass, and the start of the new firmware without a replug (`-n` skips it). For that last step the tool closes the card, so other programs can open it from then on.

The Windows HID driver only passes 8-byte feature reports on to the card, so this build uses the slow HID protocol for every card, including ones that run open-ms2130 (`-c` changes nothing there). For a 62 KiB image on an MS2131 that took about 10 s to write and 15 s to read back with open-ms2130 on the card, 16 s and 22 s through the ROM loader, and 37 s and 55 s with the stock firmware on the card (which answers that slowly on Linux too). The fast protocol is only in the libusb build.

The tool opens the card for itself alone. Close llmon's settings window, `open-ms2130-ctl watch` and other HID tools first; if another program has the HID interface open, the tool says so and writes nothing. open-ms2130 builds from before the report ID fix (`7083cd8`) can't be reached through the Windows HID driver: the tool refuses them and writes nothing, update those once from Linux or macOS.

If a write is interrupted, the card has no header page and starts the ROM loader on the next replug. Run the same command again with `-b ms2130` or `-b ms2131` (what the card really is). That worked on Windows with an MS2131 (the cable pulled during the write); the libusb build on Linux or macOS and `ms213x_flash` remain as other ways back.

## Repository Layout
- `src/main.c` — Safe-boot initialization order and non-blocking USB + HDMI poll loop
- `src/hw.c` / `.h` — Shared hardware helpers: register sequences from tables, PLL start-up, waits
- `src/spi_flash.c` / `.h` — Hardware SPI NOR flash controller (`SFR 0xC7`–`0xCA`, `P2.2`)
- `src/dwc3.c` / `.h` — Synopsys DWC3 USB 3.0/2.0 core driver & async `DEPENDXFER` state machine
- `src/usb_hid.c` / `.h` — USB 3.0/2.0 enumeration, EP0 control engine, HID flasher/register server
- `src/uvc.c` / `.h` — UVC 1.10 / UAC 1.0 descriptors, `VS_PROBE`/`VS_COMMIT`, live ↔ no-signal switching
- `src/video.c` / `.h` — Video streams: start, stop and watchdog, `0xF12x` packetizer, hardware MJPEG encoder, picture controls
- `src/video_clock.c` — PLL2/VPLL, idle power gating, SDRAM auto-calibration & FRC buffers
- `src/video_timing.c` — Output timing for an input and a UVC mode, input fit, hardware scaler
- `src/genlock.c` — Output VSYNC locked to the input, first copy of 30 fps games, two-speed read, latency switch
- `src/video_int.h` — What these four share
- `src/nosig.c` / `.h` — Pre-rendered DWC3 SRAM **`NO SIGNAL`** / **`OUT OF RANGE`** screen (YUY2 rows and composed MJPEG) with animated live indicator & clean EOF handover to hardware DMA
- `tools/nosig_jpeg.py` — Byte-exact reference model of the MJPEG `NO SIGNAL` encoder (`python3 tools/nosig_jpeg.py 1920 1080 0 out.jpg [1]`, `1` = OUT OF RANGE)
- `src/audio.c` / `.h` — HDMI RX audio extraction, ACR sample-rate detection, `0xF84x` hardware ASRC & `0xF10x` Isoch IN audio packetizer
- `src/hdmirx.c` / `.h` — Built-in EDID, Synopsys DWC HDMI RX, Gen3 TMDS PHY I2C lock, hot-plug detection & live EDID reload (HPD pulse)
- `src/edid.c` / `.h` — Live EDID upload (HID `0xA3`) and the saved boot EDID in SPI flash
- `src/ms2130_regs.h` — MS2130 SFR & XDATA register definitions and access macros
- `tools/open_ms2130_ctl.c` — Host telemetry CLI (`make ctl`: libusb-1.0 on Linux, the Windows HID driver on Windows)
- `tools/pack_fw.py` — Packs Intel HEX into MS2130 `3C C3` flash image and verifies checksums
- `docs/registers.md` — Hardware-verified MS2130 register map and architecture notes
- `docs/COLOUR.md` — Exact RGB → YCbCr pipeline (measured per code, for LUTs), HDR behaviour, ambilight/HyperHDR and splitter notes
- `docs/DEVELOPMENT.md` — Contributor workflow: building, safe flashing, live HID register debugging, and V4L2/FFmpeg/ALSA verification recipes
- `ROADMAP.md` — Planned features, compatibility goals, and future improvements

## Disclaimer & License
`open-ms2130` is an independent open-source project and is **not affiliated with, endorsed by, or associated with MacroSilicon or UltraSemi**. USB VID:PID `345f:2130` is used strictly for compatibility with existing MS2130 hardware, OS UVC/UAC drivers, and `ms213x_flash`.

Released under the **MIT License** — see [LICENSE](LICENSE). Built with [SDCC](https://sdcc.sourceforge.net/) and tested with [`ms213x_flash`](https://github.com/steve-m/ms213x_flash).
