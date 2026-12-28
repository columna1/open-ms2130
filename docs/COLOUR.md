# Colour Pipeline, HDR & Ambilight (HyperHDR) Notes

This page describes exactly what open-ms213x does to the colours of an HDMI input. Tools that calibrate against the stick, such as HyperHDR LUTs or OBS colour filters, can rely on it. The pipeline is part of the firmware's contract: a change to it will be called out in the release notes and on this page.

Measured 2026-12-09 with a Raspberry Pi 5 KMS source (`tools/pi_kms_pattern.py`, `pat steps` / `pat patches`) at 1080p60, captured 1:1 as YUY2. Every patch was noise-free (standard deviation 0.00) and identical between captures.

The numbers are from an MS2130. The MS2131 runs the same pipeline. **The MS2130S and MS2131S have another one:** there, 24 RGB patches came out within 2.2 codes of BT.601 limited range in YUY2 (4 with a limited-range source), and NV12 and RGB24 are possible too. Don't use the exact table below for them; their measurements are in [MS2130S.md](MS2130S.md#video-capture).

## Pipeline

```
HDMI RX ─► input CSC (0xF038/0xF039) ─► scaler (pre/post, SDRAM FRC) ─► YUY2 or MJPEG (4:2:2)
```

* **Output:** YCbCr 4:2:2, **BT.601 matrix, limited range** (Y 16–235, Cb/Cr 16–240). The UVC `VS_COLORFORMAT` descriptor says so (BT.709 primaries/transfer, BT.601 matrix). MJPEG frames carry the same limited-range codes: decode them without range expansion (FFmpeg `yuvj422p` pixel format, no `-color_range` conversion).
* **RGB input, limited range** (AVI Q = limited, or CE timings such as 1080p/720p without Q): matrix only, no range change. A grey wire code `v` (16–235) comes out as `Y = v`, giving 220 distinct codes.
* **RGB input, full range** (AVI Q = full, or IT timings such as 1024×768, and DVI): the CSC scales into limited range (`0xF039` bit 4). The result is monotonic but slightly below ideal BT.601 (fixed-point truncation): grey 255 → Y 234 (not 235), and 219 distinct Y codes. Least-squares fit, `v` = 0–255:

  | input | Y | Cb | Cr |
  |---|---|---|---|
  | grey `(v,v,v)` | `0.8563 v + 15.60` | 128 | 128 |
  | red `(v,0,0)` | `0.2560 v + 15.62` | `−0.1478 v + 127.61` | `0.4381 v + 127.64` |
  | green `(0,v,0)` | `0.5028 v + 15.60` | `−0.2901 v + 127.62` | `−0.3669 v + 127.64` |
  | blue `(0,0,v)` | `0.0975 v + 15.62` | `0.4379 v + 127.58` | `−0.0710 v + 127.60` |

  Scaled back by 255/219 (Y) and 255/224 (Cb/Cr), these are the BT.601 coefficients (Kr 0.298, Kg 0.586, Kb 0.114) to within 0.3 %. The deviation from an ideal BT.601 conversion is −1.4 to +0.3 codes. The full measured table (all 256 codes per channel) is [`colour_full_range_rgb.csv`](colour_full_range_rgb.csv).
* **YCbCr input** (4:4:4, 4:2:2, 4:2:0): passed through unconverted. The AVI full-range-YCbCr (`YQ`) and BT.709 colorimetry flags are ignored, so a BT.709 source is still labelled BT.601.
* **Processing that is off by default:** sharpening and range lift are bypassed. Brightness/Contrast/Hue/Saturation (UVC Processing Unit) are bypassed at their defaults, so the result is bit-exact. Changing them from the defaults puts the hardware BCSH in the path.
* **Scaling** uses the hardware filters. Flat areas keep their exact values (the patch values above are identical after 4K30 → 1080p), but edges are filtered. Letterbox/pillarbox bars are Y 16, Cb/Cr 128.

## HDR

* The `hdr` EDID preset (`open-ms2130-ctl edid set hdr [--save]`) advertises HDR static metadata (SDR, SMPTE ST 2084 / PQ, HLG) and BT.2020 colorimetry, alongside 1080p60 (preferred), 4K30 and 720p. Sources that only send HDR to an HDR-capable display (and splitters that merge EDIDs) will then enable HDR.
* There is no tone mapping. PQ/HLG/BT.2020 code values pass through unchanged: a Pi 5 sending the same pattern in SDR and in BT.2020 + PQ (1080p60 and 4K30) gave identical captures. HDR content therefore looks flat and desaturated, and the grabber software has to tone-map it (HyperHDR does this with its HDR LUT). The RX sees the AVI colorimetry (BT.2020: C = 3, EC = 6), but the firmware doesn't act on it.
* **HDMI OUT (MS2131, MS2131S):** the source's DRM InfoFrame (the HDR static metadata: EOTF, mastering display, MaxCLL / MaxFALL) goes on to the monitor while the source keeps sending it, and stops about 0.6 s after the source stops. The receiver keeps the last one until unplug, so the firmware goes by its "received" bit, not by the stored copy. The monitor's own HDR support reaches the source only with `open-ms2130-ctl hdr on [--save]` (default off, as stock): a console or PC can then switch to HDR by itself, and the capture gets HDR video as it is (flat, see above). With `hdr on` the monitor's 10-bit deep colour (DC_30) reaches the source too, because HDR10 is meant for 10 bits; 12-bit (DC_36) is never passed on. The link is still capped at 300 MHz, so a source can send 10-bit up to e.g. 1080p60 or 1440p30, and stays at 8-bit for 1440p60 (10-bit would need 302 MHz). `hdr off` takes effect at once, also while the monitor is unplugged or doesn't answer (it only takes things out of the EDID the source already has); `hdr on` needs the monitor, to read its EDID again. 10-bit RGB from a laptop at 2560x1080p60 went out to a monitor that lists DC_30, and its capture was clean. On a DisplayHDR 400 monitor (Dell G2724D, 2560x1440 at 60 and 72 Hz, 8-bit) a laptop's HDR switched the monitor to HDR mode with a normal picture, and back. Not tested: a console as the source (an Xbox Series S only sends HDR at 4K).
* **Deep colour (10/12-bit) input is captured, reduced to 8 bits.** The firmware reads the colour depth from the source's GCP and sets the PHY to match, so 10/12-bit RGB (and, by the same path, YCbCr 4:4:4) gives the same picture as 8-bit. A Pi 5 sending the same 8-bit pattern at 8, 10 and 12 bpc gave bit-identical captures at 1080p60/50/30/24, 720p60, 576p and 480p, in YUY2 and MJPEG, with audio intact. `open-ms2130-ctl status` shows `10-bit deep colour` / `12-bit deep colour`. The extra bits are dropped, and nothing is gained. So none of the built-in EDIDs set the HDMI VSDB DC_30/DC_36 bits (only the HDMI OUT of the MS2131 and MS2131S passes a monitor's DC_30 on, with `hdr on`), and sources normally send 8-bit RGB/4:4:4 or YCbCr 4:2:2 (which carries 12 bits without deep colour, and is what a Pi 5 sends at 4K30 with `max bpc` 12). Deep colour matters when an EDID you load sets those bits, for example a TV's EDID forwarded by a splitter. A source that switches its colour depth causes two short picture glitches: the PHY relocks, and relocks once more ~2.5 s later.

## Ambilight / HyperHDR Use

* **Sizes for LED grabbers:** besides stock's 11 sizes, the stick offers `640×360`, `384×216` (16:9) and `320×240` (4:3) at 60/50/30/20/10 fps, in YUY2 and MJPEG, at both SuperSpeed and **USB 2.0 High-Speed**. That covers Raspberry Pi 3 / Zero 2 W hosts. `640×360@60` YUY2 is 27.6 MB/s; `320×240@60` is 9.2 MB/s. `640×480@60` YUY2 (37 MB/s) also works on USB 2.0. Prefer YUY2: MJPEG adds compression artefacts that skew calibration. With the default Pillarbox setting (UVC Backlight Compensation = 1), a 16:9 source in `320×240` is letterboxed to `320×180`. Use a 16:9 size, or set Backlight Compensation = 0 to stretch.
* **Behind an HDMI splitter:** the splitter decides what the stick receives. If it copies the TV's EDID to the source, the stick can get modes it can't take (OUT OF RANGE; 10/12-bit deep colour is fine up to 300 MHz TMDS, e.g. 1080p60 at 12-bit). Set the splitter's EDID switch to the stick's output (or a fixed 1080p 8-bit setting) where it has one. Many splitters merge the EDIDs of both outputs; for those, give the stick an EDID that matches the TV's capabilities you care about, either `edid set hdr` or the TV's own EDID (`open-ms2130-ctl edid set tv.bin --save`).
* **HPD:** keep the default `hpd always` policy behind a splitter. The stock-style `on-stream` policy makes the splitter see the stick come and go.
