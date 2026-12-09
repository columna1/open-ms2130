# Colour Pipeline, HDR & Ambilight (HyperHDR) Notes

This page describes exactly what open-ms2130 does to the colours of an HDMI input. Tools that calibrate against the stick, such as HyperHDR LUTs or OBS colour filters, can rely on it. The pipeline is part of the firmware's contract: a change to it will be called out in the release notes and on this page.

Measured 2026-12-09 with a Raspberry Pi 5 KMS source (`tools/pi_kms_pattern.py`, `pat steps` / `pat patches`) at 1080p60, captured 1:1 as YUY2. Every patch was noise-free (standard deviation 0.00) and identical between captures.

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
* **Deep colour (10/12-bit) is not supported.** None of the EDIDs set the HDMI VSDB DC_30/DC_36 bits, so sources send 8-bit RGB/4:4:4 or YCbCr 4:2:2 (which carries 12 bits without deep colour). If a source sends 10/12-bit RGB anyway, the picture is garbage: the input is measured 1.25×/1.5× too wide. See the *Deep Colour Input* entry in [ROADMAP.md](../ROADMAP.md).

## Ambilight / HyperHDR Use

* **Sizes for LED grabbers:** besides stock's 11 sizes, the stick offers `640×360`, `384×216` (16:9) and `320×240` (4:3) at 60/50/30/20/10 fps, in YUY2 and MJPEG, at both SuperSpeed and **USB 2.0 High-Speed**. That covers Raspberry Pi 3 / Zero 2 W hosts. `640×360@60` YUY2 is 27.6 MB/s; `320×240@60` is 9.2 MB/s. `640×480@60` YUY2 (37 MB/s) also works on USB 2.0. Prefer YUY2: MJPEG adds compression artefacts that skew calibration. With the default Pillarbox setting (UVC Backlight Compensation = 1), a 16:9 source in `320×240` is letterboxed to `320×180`. Use a 16:9 size, or set Backlight Compensation = 0 to stretch.
* **Behind an HDMI splitter:** the splitter decides what the stick receives. If it copies the TV's EDID to the source, the stick can get modes or deep colour it can't take (OUT OF RANGE, or garbage for 10/12-bit). Set the splitter's EDID switch to the stick's output (or a fixed 1080p 8-bit setting) where it has one. Many splitters merge the EDIDs of both outputs; for those, give the stick an EDID that matches the TV's capabilities you care about, either `edid set hdr` or the TV's own EDID (`open-ms2130-ctl edid set tv.bin --save`, as long as it doesn't set the deep-colour bits).
* **HPD:** keep the default `hpd always` policy behind a splitter. The stock-style `on-stream` policy makes the splitter see the stick come and go.
