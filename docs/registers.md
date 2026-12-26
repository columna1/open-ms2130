# MS2130 Hardware & Register Reference

Hardware-verified on live MacroSilicon **MS2130** silicon (`open-ms2130` firmware + live USB HID register dumps).

## SPI Flash Image Format (`3C C3`)
| Offset | Size | Field |
| :--- | :--- | :--- |
| `0x00` | 2 B | Magic: `0x3C 0xC3` |
| `0x02` | 2 B | `code_len` (big-endian, max `0xFFCC`) |
| `0x08` | 4 B | Boot flags (`0x80 0x00 0x00 0x00`) |
| `0x30` | `code_len` | 8051 code image loaded at `0x0000` |
| `0x30 + 0xF20B`, `0x30 + 0xF6E3` | 9 B, 8 B | Images of open-ms2130 for the MS2130 and MS2131 only (not stock images, not the MS2130S): the two pieces of code at fixed CODE addresses for the restart through the ROM's flash loader (`F0 00 00 00 00 00 00 80 FE` and `90 FF FF 74 01 F0 80 FE`). `code_len` is `0xF6EB` in these images |
| `0x30 + code_len` | 2 B | Header checksum: `sum(fw[0x02..0x2F]` excl. `0x0C..0x0F`) & 0xFFFF` (BE) |
| `0x32 + code_len` | 2 B | Code checksum: `sum(fw[0x30..0x30+code_len-1]) & 0xFFFF` (BE) |

### Persistent Settings Sector (`0x010000`–`0x010FFF`, open-ms2130)
(MS2130S: at `0x020000`, the saved EDID in the sector after it.) The largest possible image ends at `0x10000` (`0x30 + 0xFFCC + 4`), so the 4 KB sector at `0x010000` is never part of an image. It is used only when the JEDEC capacity byte is ≥ `0x11` (≥ 128 KB; the tested Zbit part is `0x14` = 1 MB); on a 64 KB part the address would wrap onto the image. It holds an append-only log of 16-byte records (`src/settings.c`):

| Offset | Size | Field |
| :--- | :--- | :--- |
| `0x0` | 1 B | Magic `0x53` (`'S'`) |
| `0x1` | 1 B | Record format version (`1`) |
| `0x2` | 12 B | One byte per setting, `0xFF` = not saved: `[0]` low-latency FRC, `[1]` pillarbox, `[2]` force USB 2.0, `[3]` HPD on-stream, `[4]` fit (`0` = over-budget inputs show OUT OF RANGE), `[5]` first-copy search, `[6]` MS2131 HDR, `[7]` MS2131 output jack level (as key `0x08`), `[8]` fast SDRAM clock, `[9..11]` reserved |
| `0xE` | 2 B | CRC-16/CCITT-FALSE (poly `0x1021`, init `0xFFFF`) over bytes `0x0..0xD`, little-endian |

At boot, the last slot with a valid CRC is loaded, and the next save goes into the slot after the last non-erased one. The sector is erased once all 256 slots are used. A torn write leaves a bad-CRC slot that is skipped.

### Saved EDID Sector (`0x011000`–`0x011FFF`, open-ms2130)
Same capacity rule as the settings sector (`src/edid.c`). If it holds a valid EDID, the firmware loads it into the EDID RAM at boot instead of the built-in table.

| Offset | Size | Field |
| :--- | :--- | :--- |
| `0x000` | 256 B | EDID (base block + at most one extension, checksums already fixed) |
| `0x100` | 8 B | Header: `'E' 'D' 'I' 'D'`, version `1`, `0`, CRC-16/CCITT-FALSE of the 256 EDID bytes (LE) |

The header is programmed after the data, so a torn save leaves no valid header and the built-in EDID is used. Clearing (`edid default --save`, `settings reset`) erases the sector.

## Hardware SPI Flash Controller (SFRs `0xC7`–`0xCA`, `P2.2`)
* `XDATA 0xF01F`: `0x00` before GPIO mux setup, `0x10` to enable hardware SPI.
* `P2.2` (SFR bit `0xA2`): SPI `CS#` (0 = active, 1 = idle).
* `SFR 0xC8` (`SPICON`): bit 7 (`0xCF` = `SPIF`) set when transfer completes; **write 1 to clear (`SETB 0xCF`)**.
* `SFR 0xC9` (`SPIDAT`): SPI shift/FIFO data register (write starts shift, read returns RX byte).
* `SFR 0xCA` (`SPICFG`): bits 7:6 enable 4-byte burst mode; clear (`&= 0x3F`) for single-byte mode. In burst mode four `SPIDAT` writes start one 32-bit transfer, `SPIF` rises once (clear with `SPICON = 0xC0`), and four `SPIDAT` reads return the answer. Switch inside the transaction, after opcode and address, and toggle `SPI_CTRL2` (`0xC7`) bit 6 low then `|= 0xD0` at each switch, as stock does. Used by the MS2130S build.

## System PLLs (`0xD110`–`0xD156`, `0xF00E`, `0xF026`–`0xF028`)
* `0xF026` (`PLL_PWR0`), `0xF027` (`PLL_PWR1`), `0xF028` (`PLL_RST`): bit 0 = PLL1 (USB3), bit 1 = PLL2 (SDRAM/Video), bit 2 = PLL3/VPLL.
* `0xF00E` (`PLL_GATE`): bit 0 = VPLL gate, bit 1 = PLL2 gate, bit 2 = PLL1 gate.
* **PLL1 (`0xD110`–`0xD11B`)**: 250 MHz USB 3.0 clock (`11 02 01 2e f2 02 00 2c 90 10 04 03`, lock = `0xD11B & 0x01`).
* **PLL2 (`0xD120`–`0xD12B`)**: Video/SDRAM system clock (`11 03 01 4a f4 02 00 2c 90 10 04 03`, lock = `0xD12B & 0x01`). Fout = 24 MHz / M × N / P with `0xD121` = M − 1, `0xD122` = (N − 1) & 1, `0xD123` = (N − 1) >> 1, `0xD124` bits 2:0 = P − 1: stock M = 4, N = 150, P = 5 = 180 MHz. The 2560×1440 modes use N = 140, P = 4 = **210 MHz** (`0xD123 = 0x45`, `0xD124 = 0xF3`; from the MS2131 1440p patches). A 2560-wide store of a 1440p60 input needs it (180 MHz: 97 % of the pixels wrong, 210 MHz: none). open-ms2130 changes it only with the SDRAM powered down and loads the read tap calibrated at that clock (UltraSemi stick: 180 MHz fails taps 13–17, 210 MHz fails 12–21). With `latency low` and `fast-sdram on` it uses N = 188, P = 4 = **282 MHz** (`0xD123 = 0x5D`) if the chip passes the tap test there and at 306 MHz (N = 204). Taps passing on that stick: 20 at 210 MHz, 14 at 240, 10 at 270–285, 9 at 300, 6 at 315, 2 at 330. PLL2 can also be changed with the SDRAM up but idle: same map.
* **PLL3 / VPLL (`0xD140`–`0xD156`)**: Fractional video / JPEG encoder PLL (24 MHz reference, VCO >= 2.5 GHz):
  * `0xD140`: bits 2:0 = powerdown (`0x07` = off, `0x00` = on), bits 7:4 = charge pump (`0x20`)
  * `0xD141`: bit 6 = bypass/reset, bit 1 = output enable
  * `0xD143`: loop filter (`0x02`)
  * `0xD145`: post-divider index `idx` → `post_div = 2 << idx` (`[2, 4, 8, 16, 32, 64, 128, 256]`)
  * `0xD147`: bit 0 = fractional mode enable (`1` = fractional, `0` = integer)
  * `0xD148`: integer multiplier (`M`); `0xD149`–`0xD14B`: 20-bit LE fractional multiplier (`F / 2^20`), `f_VCO = 24 MHz * (M + F / 2^20)`
  * `0xD14F`: `0x00`; `0xD150`: write `0x01` to latch; `0xD156`: lock status (`(val & 0x07) == 0x07`)
  * **Hardware constraint:** VPLL must be **at least** `2 × output_pixel_clock` (stock streams down to `0xF006 = 0x75`, 4 MHz, with the VPLL at `idx 4` = 80 MHz; ours does the same below 40 MHz). Originally written as "must track" (`960 MHz / (0xF006 + 1)`)** for the hardware MJPEG encoder to lock cleanly without vertical squishing or MCU slips. Setting `M = 106 (0x6A)`, `F = 0x0AAAAB` (`VCO = 2560.000 MHz`) yields exact `2×` across all standard dividers via `0xD145` alone: `idx 2` (`/8`) = `320 MHz` (`0xF006=0x02`, 160 MHz pclk), `idx 3` (`/16`) = `160 MHz` (`0xF006=0x05`, 80 MHz pclk), `idx 4` (`/32`) = `80 MHz` (`0xF006=0x0B`, 40 MHz pclk). Hold `0xF006 = 0xF0` while re-locking VPLL.

## Synopsys DWC3 USB 3.0 Core (SFR Bridges `0xD1`–`0xD6` & `0xD9`–`0xDE`)
* **DWC3 Register Bridge (32-bit LE):** `SFR 0xD5`/`0xD6` (`addr_lo`/`hi`), `SFR 0xD1`..`0xD4` (data). Standard Synopsys DWC3 offsets (`0xC110` `GCTL`, `0xC200` `GUSB2PHYCFG0`, `0xC2C0` `GUSB3PIPECTL0`, `0xC400`–`0xC40C` `GEVNT*`, `0xC700` `DCFG`, `0xC704` `DCTL`, `0xC708` `DEVTEN`, `0xC70C` `DSTS`, `0xC720` `DALEPENA`, `0xC800+ep*0x10` `DEPCMD*`). Always mask `EA` during 4-byte access.
* **DWC3 DMA RAM Bridge (32-bit LE):** `SFR 0xDD`/`0xDE` (`addr_lo`/`hi`), `SFR 0xD9`..`0xDC` (data).
  * `0x0000`..`0x77FF`: Ping-pong video DMA buffer 0 (30 KB, pre-stamped `0x00008C0C` 12-byte UVC header) in live HDMI mode (`0xF120 = 0x89`)
  * `0x7800`..`0xEFFF`: Ping-pong video DMA buffer 1 (30 KB, pre-stamped `0x00008C0C`) in live HDMI mode
  * *No-Signal mode (`0xF120 = 0x80`, CPU owns `0x0000`..`0xEFFF`):* `0x0000`..`0x3C0F` (`BUF_BG4`, 4 solid rows), `0x3C10`..`0xA57F` (`BUF_ROW[0..6]`, 7 bitmap text rows), `0xA580`..`0xE1BF` (`BUF_IND[0..3]`, 4 animated indicator bar phases) — safely below Audio SRAM at `0xF000`
  * `0xF000`..`0xF3FF`: Ping-pong audio DMA buffers (`0xF000` & `0xF200`, 192 B / 1 ms each)
  * `0xF800`..`0xF82F`: EP0 TRB pool
  * `0xF830`..`0xF85F`: Bulk IN EP `0x83` (phys EP 7) circular 3-TRB ring (`t0 -> 0x0000`, `t1 -> 0x7800`, `t2 -> LINK 0xF830`; `NORMAL|CSP|HWO`, `len=0`)
  * `0xF860`..`0xF88F`: Isochronous IN EP `0x82` (phys EP 5) circular 3-TRB ring (`t0 -> 0xF000`, `t1 -> 0xF200`, `t2 -> LINK 0xF860`; `ISOCHRONOUS_FIRST|CSP|HWO`, `len=192`)
  * `0xFA00`..`0xFAFF`: Event Buffer 0 (256 B = 64 × 4-byte events)
  * `0xFB00`..`0xFB07`: EP0 SETUP 8-byte buffer
  * `0xF400`..`0xF7FF`: EP0 IN overflow buffer: the UVC configuration descriptors (1315 B SS / 1189 B HS) are sent as two chained CONTROL_DATA TRBs (`0xF800` = 1 KB at `0xFC00` with `CHN`, `0xF810` = the rest here with `LST|IOC`)
  * `0xFC00`..`0xFFFF`: EP0 control IN/OUT data buffer (1024 B)
* **Endpoint Resource & TX FIFO Allocation:**
  * Issue `DEPSTARTCFG(XferRscIdx = 2)` **once** in `SET_CONFIGURATION` before configuring all non-EP0 endpoints: Bulk IN EP `0x83` (`phys_ep 7`, TX FIFO 1, gets `XferRscIdx 2`), Isoch IN EP `0x82` (`phys_ep 5`, TX FIFO 2, gets `XferRscIdx 3`) and the idle HID Interrupt IN EP `0x84` (`phys_ep 9`, TX FIFO 3, no event enables, never started, so every host poll is NAKed/NRDY). TX FIFOs 0–4 are sized by the boot ROM (`GTXFIFOSIZ0..4` at `0xC300` = `00000042 00420184 01C60103 02C90184 044D0103`).
* **Clean stream stop/restart on Bulk IN EP 7 (`0x83`):**
  1. Enable `EPCmdCmpltEn` (`1 << 13`) in `DEPCFG` param 1 for EP 7.
  2. On `CLEAR_FEATURE(ENDPOINT_HALT)`: stop `0xF120 = 0x80`, flush bridge (`0xF00B` bit 7 + `0xF00C` bit 0), issue `DEPENDXFER` with `CmdIOC|ForceRM|XferRscIdx`, and defer `CLEARSTALL` (and any queued `XFERNOTREADY`) until `EPCMDCMPLT` (`ev_type == 7`, `cmd_type == 8`) arrives.
  3. On stream start: populate the 3-TRB ring in DWC3 SRAM *while `0xF120 = 0x80`*, then write `0xF120 = 0x89` immediately followed by `DEPSTRTXFER`.
* **Isochronous IN Audio on EP 5 (`0x82`):**
  1. `DEPCFG` param 0: `EPType = 1` (Isoch), `MPS = 192`, `FIFONum = 2`; param 1: `bInterval_m1 = 3` (1 ms), `XferCompleteEn | XferNotReadyEn | EPCmdCmpltEn` (**omit** `XferInProgressEn` so 1 kHz audio microframes cannot overflow the 64-entry DWC3 Event Buffer during HDMI PHY lock delays).
  2. On `XFERNOTREADY` (when IF 3 Alt 1 is active): read current microframe `ev >> 16`, populate the 3-TRB ring while `0xF100 = 0x00`, write `0xF100 = 0x05`, and schedule `DEPSTRTXFER` at `(uframe + 16) & ~7` (retrying `+= 8` up to 20× on `CMDSTS == 3` Bus Expiry).
  3. On `SET_INTERFACE(IF 3, Alt 0)`: write `0xF100 = 0x00` and issue async `DEPENDXFER`.

## Hardware Audio-to-USB Packetizer (`0xF100`–`0xF109`), I2S Bridge (`0xF0A0`–`0xF0B6`) & ASRC (`0xF841`–`0xF847`)
Autonomously streams 48 kHz 16-bit stereo PCM (192 B / 1 ms) from HDMI RX to DWC3 Isoch IN EP `0x82` with **0% 8051 CPU usage**:
* `0xF0B0`–`0xF0B6`: Audio FIFO / I2S bridge (`F0B1|=0xF3, F0B2=0x0F, F0B3=0x00, F0B4=0xFF, F0B5=0x1F, F0B6=0xDF, F0B1&=~0x02, F0B0|=0x01`)
  * `0xF0B0` bit 2: zeroes the samples to USB (measured: exact zeros in the capture, the analogue output unchanged). Used for `blank --capture --mute`; `0xF0A3 = 0` silences the analogue output too.
* `0xF0A0`–`0xF0A5`: Audio I2S receiver/formatter (`0x09, 0x80, 0x08, 0xFF, 0x08, 0x00`). `0xF0A2` bit 3 must stay set (`0x04`/`0x10` = silent)
* `0xF0A3`: **output gain**, linear: out = in × `val` / 256, `0xFF` ≈ unity, `0x00` = silent (measured: `0x80` → −6.02 dB, `0x01` → −48.2 dB). Attenuation only. UAC Volume (0 to −40 dB) and UAC Mute use it
* `0xF00D |= 0x04`, `0xF061 |= 0x40`, `0xF098 |= 0x11`: Audio clocks & HDMI→USB routing
* `0xF084..0xF086 = 0x40, 0x71, 0x02`: **device audio clock divider N/M** (the 48 kHz clock that the ASRC outputs to and the UAC FIFO is filled at). N = `0xF084`, M = `0xF086` bits 1:0 : `0xF085` (10 bits); the rate is proportional to N/M, and 64/625 is nominal (consistent with 480 MHz / 16 / 625 = 48 kHz). Stock writes it once (`0x40` or `0x80` in `0xF084`, depending on a mode byte) and never trims it.
  * Measured with a Pi 5 tone (captured pitch, 15 s per setting, set between streams), against the predicted ppm of N/M relative to 64/625: 77/752 −62.3 (measured −62.2), 81/791 +19.75 (+19.9), 30/293 −106.7 (−106.6), 47/459 and 94/918 −34.04 (−33.7 / −33.8). All within ~0.3 ppm.
  * `0xF085` ±1 (M ±1) = ∓1575 ppm, measured as a clean ±77.6-sample phase shift over a 1 s excursion. **Changing the ratio mid-stream doesn't glitch** (no slips; the ASRC absorbs the step).
  * N = 98 (98/957) broke it (pitch −27 %), so N has an upper limit somewhere in 95–98: stay at N ≤ 94. `0xF086` bit 0 (M + 256) gives a ~30 % rate change; bits 2–7 and `0xF080`–`0xF083`/`0xF087` have no effect on the rate. `0xF084` = `0x80` with `0xF086` = `0x04` gave −37 ppm, not understood.
  * Its three registers can't change together, so every change of N/M costs a little phase: 47/459 <-> 64/625 and back adds 0.0028 samples with the writes back to back (`aclk_cost[]`).
  * `audio.c` servos it against the host (see *UAC clock drift* in the ROADMAP): exact offset of a pair = `k / (64 M)` with `k = 625 N − 64 M`, a small integer for every pair below (−7..+9).
  * Exact N ≤ 94 / M ≤ 1023 ratios within ±200 ppm of nominal (ppm): −186.0 (43/420), −153.4 (73/713), −106.7 (30/293), −62.3 (77/752), −34.0 (47/459), 0 (64/625), +19.75 (81/791), +94.1 (17/166), +161.8 (89/869), +177.8 (72/703). Dithering between neighbours gives any average in that range.
* `0xE240` bit 0 & `0xFC3B` bit 0: HDMI RX audio FIFO reset pulse (`E240|=1, FC3B&=~1` → 2 ms → `E240&=~1, FC3B|=1`)
* `0xE260` bits 10:1 (`0x07FE`): called "mute", but **does not silence the UAC path** (audio passes unchanged with `0xE260 = 0x7FF`). Still pulsed around the FIFO reset; UAC Mute is `0xF0A3 = 0`
* `0xE25C` (16-bit): RX audio FIFO fill, `0x100` ±2 in steady state at 32/44.1/48 kHz; `>= 0x1F0` = overflowed (FIFO reset)
* `0xE27C`: RX audio FIFO status: `0x06` healthy, `0x00` no audio, `0x1D` wedged (bits 4:3 = over/underflow latched, bit 0 empty)
* `0xE364` (`PDEC_AUD_STS`): bit 7 = audio sample packets arriving (`0x81` while the source plays, `0x01` when it doesn't)
* `0xE390` (`CTS`, 20-bit) & `0xE394` (`N`, 20-bit): HDMI Audio Clock Regeneration parameters (`fs = TMDS_Hz * N / (128 * CTS)`)
* `0xF841`–`0xF847`: Hardware audio resampler (ASRC) — `0xF842..0xF844` = 24-bit input rate in Hz (e.g. `48000 = 0x00BB80`), `0xF845..0xF847` = `192000` (`0x02EE00`), `0xF841` bit 0 = enable / bit 3 = bypass (stock programs it the same way: in = nominal rate, out = `0x02EE00`, bypass only when in == out)
  * **At 48 kHz open-ms2130 bypasses it** (`0xF841` bit 3) once the device clock follows the source (`src_*` in `audio.c`). With it on, each quarter-sample step is a burst of switching between two output phases: up to -18 dB of an 8 kHz tone for a millisecond or more, 5 to 20 times a second, most of all while the clock servo follows the host. Bypassed, the samples come out unchanged, but where the two sample clocks meet, samples are repeated and lost at random for as long as they stay there (`edge_*`).
  * It is not a plain ratio: scaling both fields ×4 breaks it (wrong pitch, garbage). At 48 kHz it tracks the source vs **device audio clock** offset (−30 ppm with a Pi 5) by stepping the output phase by 0.25 sample (spurs at about −52 dBc, median SNR 76 dB for a −18 dBFS tone). It does *not* track the USB host clock: see the UAC clock drift issue in the ROADMAP (a sample is dropped every ~0.55 s once a stream has run ~105 s). Bypass at 48 kHz is clean (79.5 dB) but drops or repeats a sample every ~0.5 s instead.
  * 32/44.1 kHz conversion is close to zero-order hold: a 1 kHz tone at 44.1 kHz gets an image at 48000 − 43100 = 4.9 kHz at −37 dBc (32 kHz: 17 kHz at −34 dBc), SNR ~31–34 dB. Pitch is exact. None of the spare bits of `0xF840`/`0xF841` and none of `0xF848`–`0xF84F` changed this.
  * **88.2–192 kHz need another receiver PLL setting** (`0xFC00`–`0xFC10`, see there): with the one for ≤ 48 kHz at a TMDS clock ≥ 100 MHz the RX FIFO wedges (`0xE27C = 0x1D`, fill 0, samples still arriving) and stays wedged after the source goes back to ≤ 48 kHz. Measured on an MS2131 at 1080p60 and 2560×1440p60: with `0xFC05 = 0x05`, `0xFC08 = 0x80` and `0xFC00` bits 7:4 = `3`, a switch from 48 to 96 kHz gives `0xE27C = 0x06`, the right pitch and level, and the picture stays locked. At 720p60 and 1080p30 (74.25 MHz) 96 kHz worked before, as that band already had `0x05`/`0x80`. The setting has to be there before the FIFO runs at the new rate: written when it is already wedged, it doesn't get it going again. `audio_update_rate()` writes it with the FIFO in reset (`0xE240` bit 0 set, `0xFC3B` bit 0 clear): at a lock, where the FIFO is in reset from the start of the PHY lock, and at a rate change once two polls in a row (~0.1 s apart) found the new rate class. 88.2 kHz: FIFO healthy and pitch right, but the ASRC output is rough (tone to the rest ~34 dB), like 32/44.1 kHz. **176.4/192 kHz are not supported**: the values written for them (`0x04`/`0x40`, bits 7:4 = `1`) were not tried on hardware, and nothing says the ASRC takes these rates (health b1 on status page 14 is set). The MS2130 is not tried on hardware either. Not done either: `0xF062` bit 4, which may be needed for a high rate on a very low TMDS clock (CTS ≤ ~2 × N).
  * Once wedged: FIFO reset, DMI soft resets (`0xE800` bit 15, `0xE808` bits 0–9), mute, ASRC and `0xF0B0` toggles, the PHY PLL reset (`0xFC00`) and stock's `0xF063` bit 4 pulse don't clear it. Re-running the RX PHY CDR init (PHY I2C `0x08`/`0x31`/`0x51`/`0x71` writes) does, without disturbing a running 1080p60 stream. `audio_poll_rate()` does that automatically (wedged for 0.5 s, at most every 3 s; above 48 kHz twice at most). The EDIDs only offer 32/44.1/48 kHz, as stock does.
  * Stock firmware also polls `0xFC16` and pulses `0xF063` bit 4 when it isn't `7` for 10 polls (code `0x1453` in `25ce_b559`). Under open-ms2130 `0xFC16` reads `3` at ≥ 100 MHz with the ≤ 48 kHz setting (healthy), `7` with a setting that fits the audio rate and `1` when the FIFO is wedged, so this isn't mirrored.
* `0xF100`: Audio packetizer control (`0x00` = stop/reset, `0x05` = enable Isoch IN packetizer)
* `0xF102`–`0xF103`: Ping-pong base (`0xF000` LE), `0xF104`–`0xF105`: total size (`0x0400` LE), `0xF106`–`0xF107`: packet length (`0x00C0` = 192 B LE), which may change while it runs: it applies to packets that end after the write, and each TRB keeps the length of its packet, `0xF108`–`0xF109`: TRB ring base (`0xF860` LE)

## Hardware Video-to-USB Packetizer (`0xF10C`–`0xF12F`)
Autonomously streams UVC-headered 30 KB Bulk payloads from `0xF6xx` directly into DWC3 SRAM & TRB ring with **0% 8051 CPU usage**:
* `0xF10C`–`0xF10D`: DWC3 Event Buffer base (`0xFA00` LE)
* `0xF120`: Packetizer control — `0x80` = stop/reset, `0x89` = enable Bulk UVC hardware packetizer
* `0xF122`–`0xF123`: Ping-pong DMA buffer base (`0x0000` LE)
* `0xF124`–`0xF125`: Total ping-pong size (`0xF000` = 60 KB LE)
* `0xF126`–`0xF127`: Single buffer half size (`0x7800` = 30 KB LE) = one UVC payload incl. its 12-byte header. At USB 2.0 High-Speed use `0xF124 = 0x7800` / `0xF126 = 0x3C00` (15 KB, as stock does) and report 15360 as `dwMaxPayloadTransferSize`: Linux `uvcvideo` caps High-Speed bulk URBs at 32 × 512 B, and a payload spanning two URBs corrupts the next one
* `0xF128`–`0xF129`: TRB ring base in DWC3 SRAM (`0xF830` LE)
* `0xF12A`: Video packetizer FSM soft reset (`0x80` = hold reset/flush, `0x00` = normal; frame-synchronized — must be held across ≥ 1 VSYNC while `0xF120 = 0x89` and the video bridge are running, then cleared to `0x00`, which cleanly unsticks a wedged `0xF120` packetizer with zero EP 7 / EP 5 disruption). Also needed after every stream stop: the packetizer keeps a half-filled payload (after MJPEG typically BUF1 = `0x6xxx` bytes of the last JPEG), and the next stream sent it ahead of its first frame. `video_stream_stop()` holds `0xF12A = 0x80` with `0xF120 = 0x89` and the bridge in reset until the next ~100 ms tick or the next stream start
* `0xF130`: Packetizer status (`0x0C`–`0x0E` while frames flow; `0x00` while `0xF120 = 0x89` means it has never seen a frame start from the bridge)
* `0xF134`–`0xF135` / `0xF136`–`0xF137`: Fill level of BUF0 / BUF1 (`0x000C` = only the 12-byte UVC header stamped, up to `0x7800`). They park at `0x000C`/`0x0660`/`0x7800` even while healthy, so they are **not** a usable progress signal. **The packetizer keeps its BUF0/BUF1 ping-pong position across `0xF120 = 0x80` stops** (neither `0xF120 = 0x00` nor an idle `0xF12A` pulse resets it): the half holding only a fresh header (`0x000C`) is the one it fills next, unless the other half reads `0x0000` (nothing stamped: seen after `1360×768@15` and `640×480@60` stops, BUF0 `0x0000` / BUF1 `0x000C`), in which case BUF0 is filled next. DWC3 must be started on the matching TRB (`video_stream_start()` does this; starting at TRB0 regardless caused the ~every-other-STREAMON "no frame start" stall)
* `0xF138`–`0xF13B`: 32-bit LE live UVC SCR/PTS clock counter

## Clocks, Soft Resets & Video Bridge (`0xF003`–`0xF065`)
* `0xF003`: Video/SDRAM clock enables (bit 6 = SDRAM clock, `0xFF` all enabled)
* `0xF004`: bit 0 = video clock enable
* `0xF005`: bit 6 = USB clock enable
* `0xF006`: Output pixel clock divider from 480 MHz (`f_pix = 480 MHz / (val + 1)`; `0x00` gates clock off, `0xF0` slows clock during VPLL relock; `0x02` = 160 MHz for 1080p60/720p120, `0x05` = 80 MHz for 720p60/1024×768, `0x0B` = 40 MHz for 640×480). Lower frame rates use larger dividers with standard-looking htot/vtot, as stock does (`1080p10` = `0x13`, 24 MHz, 2133 × 1125; `1080p5` = `0x27`)
* `0xF007`: bits 1:0 = YUY2/bridge clock enables
* `0xF00B`: Active-low soft resets — bits 1:0 = USB, bit 5 = `0xF6xx` video proc, bit 6 = `0xF5xx` SDRAM controller, bit 7 = video-to-USB bridge FIFO
* `0xF00C`: bit 0 = active-low YUY2/USB bridge reset (pulse low with `0xF00B` bit 7 to flush bridge FIFO cleanly between streams)
* `0xF014`–`0xF015`: SDRAM clock divider/gate — set `0xF014 = 0x33` *before* releasing `0xF00B` bit 6, then `0xF014 = 0x23` and `0xF015` bit 0 = `0` (`|= 0x16`) for active SDRAM operation & auto-calibration (`0x32` / bit 0 = `1` puts SDRAM into idle/gated state). Bit 3 (`0x08`) is reported to force HPD low (set = disconnected, clear = connected; [ms-tools #21](https://github.com/BertoldVdb/ms-tools/issues/21), confirmed there on an MS2131). It reads `0` on both stock and `open-ms2130` (`0xF015 = 0x17`). `open-ms2130` doesn't use it: HPD is driven through `0xF063` bit 3 and `0xE000` bit 0 (see below), and every `0xF015` write is a read-modify-write that leaves bit 3 alone. It is an alternative HPD control for stock firmware (EDID swap with ms-tools: set bit 3, rewrite `0xF900`, clear bit 3).
* `0xF030`–`0xF03E`: Video input routing & input CSC:
  * `0xF038` (`REG_VID_IN_FMT`): bit 1 (`0x02`) = YCbCr input enable (`0` = RGB, `1` = YCbCr); bit 5 (`0x20`) = wide-input (`in_w > 1920`, e.g. 1440p60 / 4K30) or YCbCr 4:2:0 half-clock mode (requires capping pre-scaler SDRAM width `mem_w <= in_w / 2`, i.e. `pre_h >= 2.0x`)
  * `0xF039` (`REG_VID_ROUTE9`): bits 3:0 = `0x04 | mode` (`0x04` = RGB→YUY2 CSC, `0x05` = YCbCr 4:4:4, `0x06` = YCbCr 4:2:2, `0x07` = YCbCr 4:2:0). RGB path, measured with exact RGB patches from a Pi 5: bit 4 (`0x10`) = **input is full-range RGB**, scale to limited-range output (RGB 0 → Y 16, 255 → Y 234, chroma 16..240); clear = the input is already limited (16..235) and only the matrix is applied, so full-range RGB comes out as Y 0..255 with chroma clipped at 255. Bit 5 (`0x20`) = BT.709 coefficients instead of BT.601 (red → Y 54/63 instead of 76/81). Bits 6/7 had no visible effect. Without bit 4, saturated colours from a limited source come out ~2 % low (red Cr 237 instead of 240): chroma is scaled by 219 instead of 224.
  * Static routing defaults: `F030|=0x10`, `F031|=0x01`, `F03A|=0x0A`, `F03B=0x01`, `F03E=0x01`
* `0xF04C`: bit 1 = format select (`0` = YUY2, `1` = MJPEG; **must** be set before `0xF120 = 0x89` as the packetizer latches the framing mode on start), bit 0 = bridge enable
* `0xF04D`: bits 6:5 (`0x60`) = bridge output enable
* `0xF050`: bit 0 = bridge pause/reset (`0` = running, `1` = paused)
* `0xF056`: bit 0 = FRC/bridge enable
* `0xF051`–`0xF054`: **tick timer**, the only crystal-clocked time base the CPU has. It raises the 8051 *Timer0* interrupt (vector `0x000B`, `ET0`); the standard `TL0`/`TH0` don't count on this core. Setup (as stock): `F051 = 0`, `F052`/`F053` = 16-bit reload (LE), `F054 = 0`, `F051 = 1`, then `TR0`, `ET0`, `EA`. The ISR must write `F054 = 0` to acknowledge, or the interrupt re-fires at once (a storm that starves the main loop: HID flashing took > 5 min). Period = `(reload + 1) x 1024 + 1` clocks of the 24 MHz crystal (measured against USB SOF at reloads 0..23; the `+ 1` fits to 1.015). Stock uses reload `117` (= 24 x 5000 / 1024, a 5.0 ms tick). There's no readable count, so time resolution is one tick. At reload 0 (42.7 us) ticks are lost while interrupts are masked (−12 ppm, and ~−940 ppm with the extra clock not accounted for); from reload 5 up the counts matched within the measurement noise. open-ms2130 uses reload 10 (469 us) for the audio clock servo (`audio.c`, `t0_ticks`).
* `0xF060`–`0xF065`: HDMI RX / DDC wrapper — `0xF062` bit 7 = CPU EDID RAM access (`0xF900`–`0xF9FF`), `0xF063` bit 3 (`0x08`) = HPD high

## Hardware Baseline MJPEG Encoder (`0xF800`–`0xF827`)
Autonomously encodes baseline YUV 4:2:2 (16×8 MCU) JPEG frames with full `SOI`/`DQT`/`SOF0`/`DHT`/`SOS`/`EOI` framing directly into the `0xF12x` UVC Bulk packetizer at **0% 8051 CPU usage**. Configuration registers `0xF800`–`0xF827` are treated as write-only (read-back is unreliable); see `0xF829` for the readable frame-size counter. Width must be a multiple of 16 and height a multiple of 8.
* `0xF820` (`REG_JPEG_RST`): Soft reset — write `0x02`, wait ≥ 8 NOPs, write `0x00`, then `0x01` to release (hold `0x02` when idle / YUY2).
* `0xF800`–`0xF803` (`REG_JPEG_CTRL`): 32-bit BE run control — write `00 00 00 00` to halt before programming, `00 00 00 01` to start encoding.
* `0xF829`–`0xF82B` (`REG_JPEG_FRAME_SIZE`): **readable** 24-bit LE byte size of the last encoded JPEG frame — matches the host's V4L2 `bytesused` exactly (verified: 10/12 random samples equal a captured frame's size during 1080p60). Unlike the configuration registers this range reads back live.
* `0xF826` (`REG_JPEG_QTAB_ADDR`) & `0xF827` (`REG_JPEG_QTAB_DATA`): Quantization table port — write `0xF826 = 0x00`, then write **128 bytes** sequentially to `0xF827` (64-byte Luma Q-table + 64-byte Chroma Q-table in ITU-T T.81 zig-zag order; hardware emits `DQT` markers and table IDs `0x00`/`0x01` automatically).
* `0xF804`–`0xF805`: Frame height (**big-endian**).
* `0xF806`–`0xF809`: Encoder mode/header flags (`0x01, 0xE2, 0x00, 0x00`).
* `0xF80A`–`0xF80B`: Total 16×8 MCU count minus 1 (`(width * height) / 128 - 1`, **big-endian**).
* `0xF80C`–`0xF80D`: Frame width (**big-endian**).
* `0xF80E`–`0xF81F`: YUV 4:2:2 component sampling factors (`Y=2×1, Cb=1×1, Cr=1×1`): `00 01 00 00 21 10 00 00 11 07 00 00 11 07 00 00 00 01`.
* `0xF821`–`0xF822`: SOF0 frame width (**little-endian**).
* `0xF823`–`0xF824`: SOF0 frame height (**little-endian**).
* **Initialization sequence:** Halt JPEG (`0xF803=0, 0xF820=2`) and clear `0xF04C` bit 1 before bridge reset, configure output timing (`0xF006` + `VPLL = 2 × pixel_clk` + `0xF6xx`), wait for `0xF620` VSYNC latch, release bridge resets (`0xF050`/`0xF00B`/`0xF00C`), set `0xF04C |= 0x02`, program `0xF800`–`0xF827` with interrupts masked (`EA = 0`), enable bridge output (`0xF04C |= 0x01`, `0xF007 |= 0x03`, `0xF04D |= 0x60`), then arm `0xF120 = 0x89` + DWC3 EP7 TRB ring.

### Idle power gating (`video_power_down()` / `video_power_up()`)
Measured VBUS current with a locked 1080p60 input, pipeline idle (132 mA ungated):
| Write (idle) | Saves | Restore |
| :--- | :--- | :--- |
| `0xF014 = 0x32`, `0xF015 \|= 0x01` (SDRAM clock idle) | 22 mA | With the VPLL and `0xF006` already running: `0xF003` bit 6, `0xF00B` bit 6, `0xF5ED` bit 0, ~40 ms, `0xF5CF` bit 5 clear, `0xF014 = 0x23`, `0xF015 &= ~0x01`, `0xF500` trigger (content is lost; `0xF5C1` and the FRC registers are kept). Gating also powers the SDRAM down (`0xF5CF` bit 5, `0xF5ED` bit 0) and resets its controller (`0xF00B` bit 6), as stock does. A clock-only restart, or a bring-up with the VPLL off, changes which `0xF5C1` taps work |
| VPLL power-down: `0xD141 &= ~0x40`, `0xD140 \|= 0x07`, `0xF00E &= ~0x01`, `0xD141 &= ~0x02` | 9 mA | full `video_vpll_set()` relock (~80 ms fixed settle) |
| `0xF006 = 0x00` (output pixel clock) | ~1 mA | `video_apply_pixel_clock()` |
| `0xF003 = 0x00` | 2 mA | saved value (`0xFF`) |
| `0xF004 &= ~0x01` | ~0 | `\|= 0x01` |
| PLL2 off (`0xF00E` bit 1, `0xD120` bit 0, `0xF026`/`0xF027` bit 1) | 1 mA | not gated (blocking init) |
| `0xF00D = 0x00` | — | **kills UAC audio**; never gate |
| `0xF00B` bits 5–7, `0xF5ED` bit 0, `0xFC00 \|= 0x07` + `0xFC01 \|= 0x40`, `0xE2C0` PDDQ, `0xFC21`–`0xFC23`, `0xFC3B`, `0xF061` bits 0–1 | ≤ 1 mA each | not gated |
`0xF060 = 0x00` drops the TMDS clock detection but saves only 2 mA: almost all of the ~64 mA a locked HDMI input costs is analog (termination current driven by the source). With the clocks gated, `0xF618` (input active pixels), `0xE160` and the AVI/audio paths keep working, so `hdmirx_poll()` still tracks mode changes.

## SDRAM Controller & Frame Rate Converter (`0xF500`–`0xF5EF`)
* `0xF500`: bit 0 = one-shot SDRAM init trigger (self-clears `0xE1 -> 0xE0`; trigger once after init, do not re-trigger while FRC is active)
* `0xF5ED` bit 0 = SDRAM power up, `0xF5CF` bit 5 = refresh/write inhibit (`0` = active)
* `0xF5C1` bits 4:0: **SDRAM read-capture delay tap** (32 taps). Load a new value with a `0xF5CF` bit 7 pulse (set, ~0.2 ms, clear); it takes effect live. Which taps work differs per chip. It also depends on how the SDRAM was last brought up. After boot, or after a full power cycle (`0xF5ED` off/on + `0xF00B` bit 6 reset + `0xF500` trigger, as stock does at every idle/stream transition), the UltraSemi stick fails taps 12–20 (`++++++++++++.........+++++++++++`). After restarting only the clock (`0xF014`/`0xF015`, what open-ms2130's idle gating did until the fix), or after a full cycle with the VPLL/output clock off, it fails taps 4–6, 14–17 and 26–28 (`++++...+++++++....++++++++...+++`). This happens every time. What decides it is whether the VPLL runs while the SDRAM comes up; the VPLL rate, the output mode and later VPLL relocks don't matter. The image errors follow whichever map is current: a bad tap corrupts ~1.5 % of stored pixels (2-pixel words read back with data from other lines, i.e. noisy, fuzzy video at any input rate). The old firmware's BIST tap 5 was good for the boot state but bad after the first clock-only restart.
* `0xF5C0` bit 0: SDRAM tap test. Write 1 to start, wait (stock ~12 ms; the result is there within 0.5 ms), read 1 = pass. Without FRC traffic (no HDMI input, or before the FRC is set up) it is deterministic and matches the image errors tap for tap. While streaming it is noise, even with `0xF581` cleared. With the VPLL / output clock off every tap fails. Stock (config byte `0x06` in both the MACROSILICON and UltraSemi builds) sweeps all 32 taps with it at boot and loads the centre of the longest passing run, wrapping from 31 to 0. If no tap passes, it falls back to `0xF5E0 &= ~0x70`, `0xF5C2 = 0x20`, `0xF5C3[3:0] = 0`, `0xF5D6 = 0x03`, `0xF5CF[3:0] = 2` and tap 0. open-ms2130 does the same in `video_sdram_calibrate()`.
* `0xF5E0`: SDRAM BIST (`0x80 -> 0x81 -> ~50 ms -> 0x00`; reads `0x03` on pass). It also rewrites `0xF5C1` (tap 5 on the UltraSemi stick) and `0xF5C2`/`0xF5D6`. Stock never runs it with config `0x06`, and open-ms2130 no longer does either.
* `0xF5D8`–`0xF5DF`: change with the SDRAM state (measured values after boot, `80 00 80 00 …` after a clock-only restart, `00` after a controller reset). Unknown meaning.
* `0xF581` (`|= 0x21`), `0xF583` (`0x10`), `0xF58B` (`|= 0x80`), `0xF58C` (`0x25`): FRC enable/config
* `0xF591`–`0xF593` / `0xF584`–`0xF586`: Buffer 0 start (`0x000000`) / end (`0x0FFFFF`). Addresses are 32-bit words (2 YUY2 pixels): a buffer holds 2,097,152 px, the whole SDRAM 4,194,304. A 2560×1440 store (1,843,200 words) needs one buffer `0x000000..0x1FFFFF` (Buffer 0 end `F586 = 0x1F`, Buffer 1 = the same range); the output then reads the buffer the input is writing, so the 2560×1440 modes genlock the output to the input (`0xF620` below). The aux window (`0xF5A5`) inside it did no harm: pixel-exact frames with UAC audio streaming.
* `0xF594`–`0xF596` / `0xF587`–`0xF589`: Buffer 1 start / end. Stock / **tear-free** double-buffer = `0x100000..0x1FFFFF` (`F596=0x10, F589=0x1F`). Aliasing Buffer 1 onto Buffer 0 (`F596=0x00, F589=0x0F`) gives **single-buffer low-latency mode** (~17 ms less latency at 60 Hz, but the output can tear where its read pointer crosses the input write pointer). It can be switched live while streaming. open-ms2130 boots tear-free and switches with HID op `0xA2` key 1. Write the bytes so the transient range is `0x000000..0x1FFFFF`: start first when aliasing, end first when splitting.
* `0xF5A5`–`0xF5A7` / `0xF5A8`–`0xF5AA`: Aux buffer `0x180000..0x1FFFFF`, which overlaps double-buffer Buffer 1 in stock firmware too
* `0xF58E` bit 1 (`0x02`): **FRC drops input frames**. Set it when the input runs faster than the output (open-ms2130: 120 Hz input → 60 Hz output, the 2:1 harmonic): without it the double-buffer writer laps the reader and, depending on the phase at stream start, every output frame was torn between two input frames (30/30 torn → 0/30). It must stay clear otherwise: with it set, 60 Hz → 720p120 repeated a single frame forever. Bit 5 (stock writes `0x22`) and `0xF582` bit 7 had no visible effect. Measured with a page-flipped frame counter from a Pi 5. With one buffer (2560×1440) it isn't needed for whole frames, and it costs a frame: the input frame it drops is the one the output is about to read, so the one before it is shown (36 ms from page flip to UVC frame, 19 ms with the bit clear). The frame after it is written and reaches the last line only ~0.6 ms after the read, so an output VSYNC that is a bit late gives a tear near the bottom (#44). open-ms2130 never sets it there and picks the input frames with the write freeze below.
* `0xF582` bit 3 (`0x08`): **write freeze**. Set, the FRC stores no new input frames and the output keeps reading the last one. `0xF581` bit 0 (clear) does the same. Both take effect at the start of an input frame: the one being written is finished. With one buffer, open-ms2130 sets it 2 ms after the start of the input frame it shows (at the latest 1 ms before the next one) and clears it 2 ms after the start of the last one it skips.
* **Read and write at the same time, 2560 wide (SDRAM at 210 MHz):** the limit is the pixel rate within a line, not the average load. Input + output pixel clock up to 377 Mpx/s was pixel-exact (217 + 160), from 385 (225 + 160) on ~94 % of the stored pixels are wrong. So a 1440p60 input (241.5 Mpx/s) works with a 120 MHz read (`0xF006 = 3`) but not with 160 MHz (`2`), at any `htot` from 2636 to 5200, and moving the picture within the line doesn't help; 1440p50 (200 Mpx/s) works with 160 MHz. The limit scales with the SDRAM clock, about 1.8 Mpx/s per MHz: next to a 1440p60 input, a 120 MHz read is pixel-exact from 198 MHz on (192: 93 % wrong), 160 MHz from 225 (222: 8 % wrong) and 240 MHz from 268.5 (267: 84 % wrong). When trying this, raise `vid_dbg_bw_fast`, or the picture is stored narrower and looks corrupted too. The read isn't the problem: a frozen frame is read pixel-exact at 240 MHz (`1`). `0xF006` can be changed in the middle of a frame while the writer is frozen. `vtot` writes take effect in the running frame; below the current line, the counter runs on to 8192 (~180 ms).
* `0xF597`–`0xF598` & `0xF599`–`0xF59A`: Line stride in 32-bit words (`mem_w / 2`, LE)

## Video Scaler, Timing Generator & Post-Processing (`0xF600`–`0xF6EF`)
* `0xF600`: bit 0 = latch scaler / video processing registers
* **Pre-scaler (HDMI input → SDRAM):**
  * Shrinking horizontally (`0xF604` > `0xF606`), the pre-scaler writes at most **2048** px per line: 4K30 into a 2560-wide store lost everything right of x = 2048 with any `0xF601` filter; 2048 wide (stretched by the post-scaler) was whole. 1:1 has no such limit (2560 × 1440 pixel-exact), with `0xF038` bit 5 set.
  * `0xF601`: horizontal filter (`0x47` for 1:1, `0x4B` for `1x < r < 2x`, `0x53` for `2x <= r < 4x` e.g. 1440p/4K30, `0x63` for `>= 4x`). The filtered modes (bit 3 set, e.g. `0x4B`, 4-tap with overshoot) delay the image by one output pixel; `0x43` is 2-tap and position-exact but softer. `video_timing.c` compensates (`sc_h_pre`: `mem_w + 1`, window starts 1 px early)
  * `0xF602`–`0xF603`: H downscale ratio (`(in_w << 12) / mem_w`, LE; `0x1000` = 1:1)
  * `0xF604`–`0xF605`: `in_w` (LE), `0xF606`–`0xF607`: `mem_w` (LE)
  * `0xF609`: vertical filter (`0x03` for 1:1, `0x00` for `1x < r < 4x`, `0x24` for `>= 4x`). Low 2 bits: `00` filtered (one output line late), `01` 2-tap (half a line late), `02` like `00`, `03` nearest (exact, aliased). `video_timing.c` keeps `00` and compensates (`sc_v_pre`: `mem_h + 1`, window starts 1 line early)
  * `0xF60A`–`0xF60B`: V downscale ratio (`(in_h << 12) / mem_h`, LE; `0x1000` = 1:1)
  * `0xF60C`–`0xF60D`: `in_h` (LE), `0xF60E`–`0xF60F`: `mem_h` (LE)
  * `0xF618`–`0xF619`: Live detected input active pixel count (RO, reads `0x0780` = 1920 when locked to 1080p). It counts **after the programmed pre-scaler input setup** (`0xF604` / `0xF038` bit 5): 4K30 reads `0x0780`, and a 720 px input read `0x0168` (360) while the scaler was still set up for 4K. Reprogram the scaler from the HDMI RX size (`0xE14E`…) before trusting it.
* **Output Timing Generator:**
  * `0xF620`: bit 0 = timing latch (self-clears to `0x00` on output VSYNC). It does **not** clear while the video bridge is in reset or idle (not streaming), so never busy-wait on it in a stop path. Re-armed after every clear it is a precise output-VSYNC event (the 2560×1440 genlock does that and writes vtot with each re-arm). `0xF1AC` (the MS2131 patches' output event) is USB-side: it steps once per USB frame, at its end (`+0x68` on an MS2131, `+0xA8` here at 1440p30 YUY2), not at the output VSYNC. Don't time it by polling HID: continuous HID polling at 1440p30 delays frames on stock MS2131 firmware ([issue #2](https://github.com/columna1/open-ms2130/issues/2)) and on open-ms2130 YUY2 (see `gl_dbg_late` in DEVELOPMENT.md), so the 24–37 ms spacing first noted here was at least partly the measurement. Without polling, frames arrive every 33.36 ms ± 25 us. No readable output line counter was found in `0xF000`–`0xF8FF`.
  * `0xF622`–`0xF623`: `htot` (LE; `2370` @ 160 MHz = 60.01 Hz / 67.51 kHz line rate matching 1080p60; `1778` @ 160 MHz = 119.99 Hz for 720p120; `1778` @ 80 MHz = 59.99 Hz for 720p60)
    * Writes take effect in the running line. The pixel counter only stops where it equals `htot`: if it is already past a shorter new value, that line is 65536 pixels long (0.55 ms at 120 MHz). Longer values are always safe. `0` ends every line at once, so `vtot` is reached within microseconds. To shorten it without that chance, write `0xFFFF`, wait a line, then write the new value: always one long line, so it can be planned for (in the blanking)
  * `0xF624`–`0xF625`: `vtot` (LE; `1125` for 1080p, `750` for 720p)
  * `0xF62E`–`0xF651`: 3 active window blocks (`0xF62E` Win 0, `0xF63A` Win 1, `0xF646` Win 2; `hde_start >= 96` required for SDRAM line prefetch). Win 1 defines the full UVC output frame (`out_w × out_h`); Win 0 & Win 2 define the centered active video window (`disp_w × disp_h`, matching `0xF660`–`0xF663`) with pure black hardware pillarbox/letterbox borders outside Win 0/2.
* **Post-scaler (SDRAM → UVC output):**
  * `0xF65B`–`0xF65C`: H upscale ratio (`(mem_w << 12) / out_w`, LE; `0x1000` = 1:1)
  * `0xF65D`–`0xF65E`: V upscale ratio (`(mem_h << 12) / out_h`, LE; `0x1000` = 1:1)
  * `0xF660`–`0xF661`: `out_w` (LE), `0xF662`–`0xF663`: `out_h` (LE)
  * Vertical upscale output is one line late (row 0 = fill colour). A Win 0 taller than `out_h` corrupts the second output line, so `video_timing.c` moves Win 0 up one line instead (`sc_v_post`; the last line is lost)
  * `0xF65A`: bit 5 = horizontal nearest-neighbour, bit 6 = vertical nearest-neighbour, bits 1–2 garble the picture. No phase control (`0x00` = filtered)
  * `0xF668` / `0xF669` / `0xF66A`: Y / Cb / Cr of the fill outside the image window (pillarbox/letterbox bars). `0x10 0x80 0x80` = limited-range black (stock leaves `0xF668 = 0`)
  * `0xF030` bit 0 + `0xF032`–`0xF037`: stock sets these with a 4K input and runs the pre-scaler 1:1 on a 1920×1080 input (a front-end 2:1 decimation, `0xF038` bit 5 clear). Not understood yet: writing stock's values live garbled the picture
* **Post-processing & Test Pattern:**
  * `0xF6B0 = 0x00`, `0xF6B4 = 0x7A`, `0xF6B5 = 0x00`: Sharpening & range-lift bypass
  * `0xF6BE` (`REG_LUMA_PROC`): Per-stage luma BCSH bypass — bit 0 (`0x01`) = brightness bypass, bit 4 (`0x10`) = contrast bypass (`0x11` = full-range luma passthrough)
  * `0xF6BF` (`REG_CHROMA_PROC`): Per-stage chroma BCSH bypass — bit 0 (`0x01`) = saturation bypass, bit 4 (`0x10`) = hue bypass (`0x11` = full-range chroma passthrough)
  * `0xF6C0`–`0xF6C3`: Hardware BCSH — `0xF6C0` Brightness (signed `-128..127`, neutral `0x00`), `0xF6C1` Contrast (`0..255`, neutral `0x80`), `0xF6C2` Saturation (`0..255`, neutral `0x80`), `0xF6C3` Hue (signed `-128..127`, neutral `0x00`)
  * `0xF6E9`: bit 0 = built-in test pattern enable (`0` = live HDMI, `1` = pattern)
  * `0xF6EA`: pattern select (`0` = black, `1` = color bars, `9` = grayscale ramp)

## Synopsys DWC HDMI RX (`0xE000`–`0xEFFF`), EDID RAM (`0xF900`–`0xF9FF`) & TMDS PHY (`0xFC00`–`0xFC3F`)
All `0xE000`–`0xEFFF` registers are 32-bit little-endian (writes commit on byte 3). Reads go through **one shared 32-bit latch**: reading byte 0 of any register loads all four of its bytes, and reading byte 1–3 of *any* register returns the latch, whichever register filled it (measured in `0xE000`–`0xE3FF`: `0xE14C` then `0xE161`/`0xE162` returns `0xE14D`/`0xE14E`). Always read byte 0 first and the other bytes straight after. Over HID that isn't atomic: open-ms2130's `0xB5` handler reads only the byte asked for, so a lone upper-byte read returns whatever was last read at byte 0, and a firmware read in between (`hdmirx_poll`, 10 Hz) can change the latch even in a byte-0-first dump. Stock's `0xB5` handler reads the register's byte 0 itself before the byte asked for, so on stock a lone `0xE162` read returns the right value (MS2131, [issue #2](https://github.com/columna1/open-ms2130/issues/2)):
* `0xE000`: bit 0 = HPD assert; bits 27:24 = 5V detect
* `0xE088`: `HDMI_VIDEO_STS` (`0x07` = H/V/DE locked)
* `0xE090`: bits 29:28 = AVMUTE / video enable (`0x10000000` = live video unmuted; `0x20000000` = force black)
* `0xE09C`: `HDMI_CKM_RESULT` — bit 17 = `CLK_RATE_STABLE`, bits 15:0 = TMDS clock rate (`0x6300` ≈ 148.5 MHz)
* `0xE0BC`: `HDMI_STS` — bits 31:28 = current deep-colour mode from the GCP (`4` = 24-bit, `5` = 30-bit, `6` = 36-bit measured, `7` = 48-bit; `0` without a GCP), low byte follows it (`0x41` / `0x52` / `0x62`). Byte reads of `0xE0BF` return 0: read the word. `hdmirx_dc_apply()` copies it into PHY reg `0x03`
* `0xE14E`–`0xE151`: Detected `Htotal` (`0x0898` = 2200) & `Hactive` (`0x0780` = 1920). `Htotal` is the upper half of the 32-bit word at `0xE14C`: byte reads of `0xE14E`/`0xE14F` return 0, read the word (`dwc_hdmi_read32(0xE14C) >> 16`). `Hactive` (low half of `0xE150`) reads fine bytewise.
* `0xE160`–`0xE163`: `HDMI_MD_FRAME_TICKS` — Measured VSYNC-to-VSYNC HDMI input frame period in 24 MHz crystal ticks (32-bit LE; e.g. `400,000` @ 60.000 Hz, `400,400` @ 59.940 Hz, `480,000` @ 50.000 Hz). Read `0xE160` first, then `0xE161`..`0xE163` (shared read latch, see above). The value is rewritten at every input VSYNC and flips by one tick every 1–3 frames (Pi 5: `0x061BD6`/`0x061BD7`), so a change marks the VSYNC that just passed: the 2560×1440 genlock's input event. No input VSYNC flag or line counter was found in `0xE000`–`0xE3FF`.
* `0xE168`–`0xE171`: Detected `Vactive` (`0x0438` = 1080) & `Vtotal` (`0x0465` = 1125)
* `0xE150`: `Hactive` (and `Htotal`, `0xE14E`) are counted in TMDS clocks: 2400 / 2880 (2750 / 3300) for 1080p at 10 / 12-bit deep colour. The firmware scales them by 8/bpc. The front end (`0xF618`) and everything after it see the real pixels
* `0xE2C0`–`0xE2D4`: Synopsys Gen3 PHY I2C master (`0xE2C8` reg, `0xE2CC` wr data, `0xE2D0` rd data, `0xE2D4` `1`=WR/`2`=RD). **Wait for the end of a transfer** before the next one: `0xEFE0` bits 30:28 (arbitration lost / no ACK / done, cleared by writing them to `0xEFE8`), as stock does. A transfer takes a little longer than the fixed ~0.8 ms wait used before: after boot `0x02` still read its reset value `0x2000`, and `0x27` read `0x13DA`, a mix of its own value and the next one ([issue #48](https://github.com/columna1/open-ms2130/issues/48)). Regs `0x32`, `0x52`, `0x72` keep their reset value `0x4440`, see ROADMAP *PHY Equaliser Set-Up*. The register layout matches the Synopsys e405 PHY (Linux `dw-hdmi-phy-e405` patches, 2017):
  * PHY `0x02` `PHY_CMU_CONFIG` = `0x2260` = `(0x08 << 10) | (1 << 9) | cfg_clk × 4` with a 24 MHz configuration clock. Changing bits 6:5 (`0x2220`) only rescales the clock measurement (CKM read ×0.8); it is not a deep-colour setting
  * PHY `0x0D` bit 1: needed for a restart (PDDQ pulse, `0xE2C0` bit 1) at a low TMDS clock. At 27 MHz (480p, Intel source) the clock measurement came back after 112 of 112 restarts with it and 14 of 112 without; until a later restart or a new clock `0xE09C` then reads 0 ([issue #48](https://github.com/columna1/open-ms2130/issues/48)). Stock sets it; reset value 0, survives PDDQ, not the PHY reset (`0xE2C0` bit 0)
  * PHY `0x03` `PHY_SYSTEM_CONFIG` = `0x0100`; bits 6:5 = colour depth (`0` 8, `1` 10, `2` 12, `3` 16-bit). Must match `HDMI_STS`: with it at 8-bit, a 10/12-bit input decodes as green noise; set, the controller unpacks the pixels. The e405 driver also sets bit 11 (fast switching); open-ms2130 doesn't
* `0xE380`: `HDMI_PDEC_GCP_AVMUTE` — bit 1 = AVMUTE set, bit 0 = cleared, `0` = no packet since the signal started (an Xbox Series X sets it 0.1 to 0.5 s before a mode change); byte 1 changed `0x01` → `0x02` at 12-bit deep colour (byte 0 `0x61` in both)
* `0xE3A0` (`HDMI_PDEC_AVI_HB`) & `0xE3A4` (`HDMI_PDEC_AVI_PB`): Live CEA-861 AVI InfoFrame header & PB1..PB4 (`(PB >> 5) & 3` = color space `Y1:Y0`: `0`=RGB, `1`=YCbCr422, `2`=YCbCr444, `3`=YCbCr420; `(PB >> 18) & 3` = RGB quantization range; `(PB >> 24) & 0x7F` = VIC; `(PB >> 14) & 3` = colorimetry C, `(PB >> 20) & 7` = extended colorimetry EC: BT.2020 RGB from a Pi 5 = C 3 / EC 6, read but not acted on)
* `0xE400`: bit 31 must remain `0` for live video output
* `0xE800`: `HDMI_DMI_DISABLE_IF` — low bits `0..4` are active-high **disable** bits (`VID_DISABLE` etc.)! Must be `0x00005F00` (not `0x401F`!); pulse bit 15 (`0x0000DF00 -> 0x00005F00`) after PHY CDR settles (~20 ms)
* `0xF900`–`0xF9FF`: 256-byte DDC EDID RAM (write while `0xF062` bit 7 = 1, then clear bit 7 to hand to DDC slave). CPU reads return `0xFF` unless bit 7 is set. Changing it live only takes effect once the source re-reads it, which it does after an HPD low pulse (≥ 100 ms; open-ms2130 holds HPD low ~600 ms)
* `0xFC00`–`0xFC10`: TMDS analog PHY PLL wrapper (`0xFC01` bit 6 = powerdown, must be cleared to 0; `0xFC00` bits 2:0 = PLL reset; VCO post-divider bands in `0xFC05`/`0xFC08`: `< 50 MHz` → `0x04`/`0x40`, `50–100 MHz` → `0x05`/`0x80`, `>= 100 MHz` → `0x06`/`0x00`, with `0xFC00` = `0x6x`). It clocks the RX audio FIFO too, and what that needs goes by the audio rate: ≤ 48 kHz runs with all three (and with `0x05`/`0x80`/`0x3x` at ≥ 100 MHz), 88.2/96 kHz needs `0x05`/`0x80` with `0xFC00` = `0x3x` at ≥ 100 MHz (measured, MS2131), 176.4/192 kHz presumably `0x04`/`0x40` with `0x1x` (not tried, and those rates are not supported). open-ms2130 keeps the TMDS bands up to 48 kHz and uses the other two above, at any TMDS clock (`audio_pll_set()`)

## HDMI Transmitter (MS2131 only, `0xFB00`–`0xFB0F`, `0xFD00`–`0xFDEE`)
Drives HDMI OUT. The DDC and PHY I2C masters are laid out like the Synopsys DesignWare HDMI TX (Linux `dw-hdmi`: `0x7E00` is `0xFD80` here, `0x3020` is `0xFDE0`). The start sequence is in `src/hdmitx.c`.

* `0xFB02` bit 0: monitor connected; valid without an input signal. Needs `0xFD04` bit 2.
* `0xFB09`–`0xFB0B`, `0xFB0D`: InfoFrame version, type and length, then checksum and payload, all written to `0xFB0D`. `0xFB0E`: bit 6 = send AVI, bit 5 = send audio, bit 2 = send DRM (HDR). `0xFB0F` bit 0: send a vendor InfoFrame (VSIF, type `0x81`) written through the same window (libre213x's notes; not used here).
* Don't read `0xFB0C`–`0xFB0F` in a register dump: a read of the data port `0xFB0D` takes a byte out of the packet queue and garbles the AVI, audio and DRM InfoFrames on HDMI OUT (libre213x's notes). The firmware never reads `0xFB0D`; it does read `0xFB0E` back, with no problem seen so far.
* `0xFD80`–`0xFDA7`: DDC master, 8 bytes per read: `0xFD80` = `0x50`, offset to `0xFD81`, `0x04` to `0xFD84`, wait for `0xFD17` bit 1 (bit 0 = error), read `0xFDA0`–`0xFDA7`, clear with `0x0C` to `0xFD20`. Needs `0xF016` bit 6 and `0xFD1F` = `0x0F`.
* `0xFDE1`, `0xFDE2`, `0xFDE6`: PHY register, data (high byte first), `0x10` = write; done / error in `0xFD1C` bits 1 / 0.
* HDMI OUT also needs the pixel clock PLL (`0xD140`, `0xF00E` bit 0), so the MS2131 build keeps it on while idle.

## SPI NOR Flash Unique ID
* Read with `4B 00 00 00 <dummy>` then 16 bytes. The three bytes after `0x4B` must be `0x00`: the Zbit part on tested sticks (JEDEC `5E 60 14`, `90` → `5E 13`) treats them as an offset into its 128-bit UID area and returns all-`0x00` for `FF FF FF` (the "4 dummy bytes" form), while Winbond/GigaDevice ignore them. Example Zbit UID: `75D1421647616853 50504A3336334131` (the last 12 bytes are ASCII, apparently a lot code, so all 16 bytes are used for the serial).

## Fast Flash Requests (vendor requests to interface 4)
Used by `open-ms2130-flash`; HID reports carry only 6 or 8 bytes per control transfer. `bmRequestType` `0x41` (OUT) / `0xC1` (IN), `wIndex` = 4, page = flash address / 256. Anything else stalls. Hosts detect support by `STATUS`.

| `bRequest` | Direction | Function |
|---|---|---|
| `1` BEGIN | OUT, no data | Erases the image area like HID `0xFE`. `wValue` = the USB product ID the image is made for (`0x2130`, `0x2131`). **Stalls without erasing when that is another board** |
| `2` WRITE | OUT, 256 bytes | Programs page `wValue` (0..255, so never the saved settings). Only after BEGIN |
| `3` READ | IN, 256..1024 bytes in whole pages | Reads from page `wValue` |
| `4` STATUS | IN, 8 bytes | `'O' 'F'`, version (1), 1 after BEGIN, then zeros |

The tool writes page 0 last. The image has no header until then, so an interrupted update leaves nothing that looks bootable.

## USB HID Vendor Protocol (Interface 4, Report ID 1, 8-byte feature reports)
The interface is a standard HID interface (23-byte vendor report descriptor, one feature report) with an Interrupt IN endpoint `0x84` (MPS 64, `bInterval` 16, like stock) that never carries data. Linux `usbhid` refuses a HID interface without one ("couldn't find an input interrupt endpoint", logged again each time a libusb client released the interface), so it now binds as `hid-generic` (`/dev/hidrawN`). libusb clients (`ms213x_flash`, `open-ms2130-ctl`, `ms2130_reg`, llmon) detach it before claiming the interface.

Both report framings are accepted. libusb clients send and read the 8 data bytes alone (`wLength` 8). The Windows HID stack (`HidD_SetFeature`/`HidD_GetFeature`, hidapi on Windows) and Linux hidraw put the report ID `0x01` in front of them (`wLength` 9): the firmware skips it in a SET_REPORT and puts it in front of a GET_REPORT reply. No command byte is `0x01`, so the two cannot be confused. Stock firmware accepts both as well.

| Cmd | Direction | Meaning |
| :--- | :--- | :--- |
| `0xB5` | Set+Get | Read XDATA: `B5 <hi> <lo>` → response byte 3. The MS2130S build answers with four consecutive bytes (3..6) like stock, and loads the HDMI core's 32-bit latch from the right register first, so one command reads a whole `0xE000`–`0xEFFF` register consistently |
| `0xB6` | Set | Write XDATA: `B6 <hi> <lo> <val>` |
| `0xC5` | Set+Get | Read 8051 SFR: `C5 <sfr>` → response byte 2 |
| `0xC6` | Set | Write 8051 SFR: `C6 <sfr> <val>` |
| `0xF7` | Set/Get | SPI flash read: `F7 01 <a2> <a1> <a0> <len_hi> <len_lo>`, then `F7 00 00 00 00 <off_hi> <off_lo> 00` |
| `0xF8` | Set | SPI flash write: `F8 01 <a2> <a1> <a0> <len_hi> <len_lo>`, then `F8 00 <6 bytes>` chunks |
| — | Vendor | Whole-page flash access for `open-ms2130-flash`, as vendor requests to interface 4 (`bmRequestType` `0x41`/`0xC1`, `wValue` = address / 256). `1` OUT, no data: start an update; `wValue` = the product ID the image is made for, any other board stalls. `2` OUT, 256 bytes: write a page. `3` IN, 256–1024 bytes: read whole pages. `4` IN, 8 bytes: `4F 46 01 <updating> 0 0 0 0`. *MS2130S:* pages only in order, anything else stalls and ends the update; status is `4F 46 01 <state> <next_lo> <next_hi> 0 0`, state `0` idle, `1` active, `2` done, `3` failed |
| `0xFE` | Set | SPI flash erase before `ms213x_flash -w`. open-ms2130 block-erases (`0xD8`) only `0x000000..0x00FFFF` (the largest possible image) when the flash is ≥ 128 KB, so the settings and saved-EDID sectors at `0x10000`/`0x11000` survive; smaller parts get a chip erase (`0xC7`). Stock firmware and the mask ROM loader always chip-erase |
| `0xD5` | Set+Get | *open-ms2130 debug, read-only:* DWC3 core register `D5 <hi> <lo>` → response `[D5, hi, lo, b0, b1, b2, b3]` (32-bit LE) |
| `0xD9` | Set+Get | *open-ms2130 debug, read-only:* DWC3 SRAM word `D9 <hi> <lo>` (e.g. TRB rings `0xF830`/`0xF860`, event buffer `0xFA00`) → same layout as `0xD5` |
| `0xA1` | Set+Get | *open-ms2130 telemetry, read-only:* `A1 <page>` → response `[A1, page, d0..d5]` (LE). Older firmware never answers with `A1` in byte 0, which is how hosts detect support. Pages below. |
| `0xA2` | Set+Get | *open-ms2130 settings (protocol ≥ 4):* `A2 <key> <set> <val>` sets `key` to `val` when `set` ≠ 0, then answers `[A2, key, value, known]`. `known` = 1 for supported keys (`value` = current setting), 0 otherwise. Key `0x01` = FRC buffer mode: `1` single-buffer low-latency, `0` double-buffer tear-free (built-in default); with 2560×1440 output there is one buffer either way, and `1` keeps `0xF58E` bit 1 clear and enables the first-copy search. Key `0x02` = pillarbox: `1` pillarbox/letterbox (built-in default), `0` stretch (same as the UVC Backlight Compensation control; protocol ≥ 5). Key `0x04` = HPD policy (protocol ≥ 10): `0` always high (built-in default), `1` high only while a UVC/UAC stream is open, dropped ~3 s after the last one (stock behaviour). Key `0x05` = fit (protocol ≥ 11): `1` inputs over the SDRAM bandwidth budget for the output mode are stored narrower (built-in default), `0` they show the OUT OF RANGE screen. Key `0x06` = first-copy search at 2560×1440 with the low-latency setting (protocol ≥ 15): `1` on (built-in default), `0` off. Key `0x09` = fast SDRAM clock (protocol ≥ 16): `1` 282 MHz for 2560×1440 streams started with the low-latency setting, if the chip passed the test at boot, `0` never above 210 MHz (built-in default); from the next stream start. The test only runs if the saved key `0x89` was `1` at boot, so `1` needs that and a replug. Key `0x07` = HDR on the MS2131's HDMI output (`known` = 0 in MS2130 builds): `1` the source sees the monitor's HDR support, `0` it's removed (built-in default). Key `0x08` = level of the 3.5 mm output, MS2131 cards with a codec only (`known` = 0 on others): 1 dB steps, `0x7F` = +6 dB (built-in default), `0x79` = 0 dB, `0x30` = -73 dB, mute below. Keys `0x01`/`0x02`/`0x04`..`0x09` change the live setting only. While a 2560×1440 stream runs, key `0x01` takes effect at the next output frame. *Protocol ≥ 5:* key `0x80 \| k` is the saved boot default for key `k` in SPI flash (`0xFF` = not saved, so the built-in default applies; set `0xFF` to clear one), and key `0xFE` with `set` ≠ 0 clears every saved default (`value` = store state, as in status page 12). Responses carry a 5th byte, `result`, which is non-zero only when saving failed: `1` no settings store (flash < 128 KB), `2` write/verify failed, `3` unknown field. A save can erase a 4 KB sector (once every 256 saves), so allow a few hundred ms. Key `0x0A` = test pattern (live only, never saved): `0` off, `1`–`17` = pattern generator code + 1 (`0xF6EA`: `0` black, `1` blue, `2` green, `3` red, `4` white, `5` grid, `6`/`7` gradients, `8` colour bars, `9`/`0x0A` grey ramps, `0x0B` grey bars, `0x0C` RGBW ramps, `0x0D` stripes, `0x0E`–`0x10` red/green/blue ramp) shown in the USB capture in place of a locked HDMI input (`0xF6E9` bit 0; HDMI OUT is tapped before it and keeps the live picture); without an input the NO SIGNAL screen stays. Key `0x0B` = blank (live only): bits 2:0 = `0` off, `1`–`5` = black/white/red/green/blue; bit 4 = HDMI OUT, bit 5 = USB capture (neither = both; an MS2130 drops bit 4); bit 6 = the audio of the blanked sides too. Read back: what is blanked now, plus bit 7 = the chip has an HDMI OUT. HDMI OUT: fill colour in `0xFB10`–`0xFB12`, `0xFB13` bit 0, and the picture mute `0xFB07` bit 1, without which the fill does not show (audio: `0xFB07` bit 2, not checked). USB capture: the pattern generator with the matching solid colour, before any test pattern of key `0x0A`; audio through the `0xF0A3` gain, like the UAC mute. |

| `0xDA` | Set+Get | *open-ms2130 debug, read-only:* raw SPI transaction `DA <nout 1..4> <o0..o3> <skip>` → response `[DA, 7 bytes read after skip dummy bytes]`; only ID/status/SFDP opcodes (`9F 4B 5A 90 05 35 15 AB FF`) are accepted, anything else answers `[00 …]` |

| `0xA3` | Set+Get | *open-ms2130 live EDID (protocol ≥ 6):* every answer starts `[A3, sub]`. `A3 00` info → `d2` live source (`0` built-in, `1` uploaded since boot, `2` saved one loaded at boot), `d3` saved EDID present (`0xFF` = no flash store), `d4` HPD pulse in progress, `d5` last result, `d6` applies since boot. `A3 01 <off> <b0..b4>` stages up to 5 bytes at `off` in a 256-byte XDATA buffer. `A3 04 <off>` reads 5 staged bytes, `A3 02 <off>` reads 5 bytes of the live EDID RAM (`[A3, sub, off, b0..b4]`). `A3 03 <flags>` applies the staged EDID (`flags` b0 = built-in instead, b1 = also save as the boot EDID, or with b0 clear the saved one): it checks the header and extension count (≤ 1), recomputes both checksums, rewrites `0xF900`, and pulses HPD low for ~600 ms without blocking → `d2` result (`0` ok, `1` no flash store, `2` flash write failed, `4` not a valid EDID), `d3` live source, `d4` saved. Saving erases a 4 KB sector, so allow a few hundred ms |

| `0xA4` | Set+Get | *open-ms2130 restart through the ROM's flash loader (protocol ≥ 19; on the MS2130S through a reset, see [MS2130S.md](MS2130S.md#start-a-new-image-without-a-replug)):* `A4 <go> 'L' 'D'` → `[A4, go, result]`. `go` = 0 only checks, `go` = 1 with `result` 0 starts it: the firmware leaves once the host has read this answer, the ROM loads the image in the flash again, and the card re-enumerates with the new firmware about half a second later (or as `534d:2130` when the ROM does not accept the image). Any other SET_REPORT before the answer is read calls it off. `result`: `0` ok, `1` not in this build (reserved: MS2130 and MS2131 builds have the op and never answer it), `2` not `'L' 'D'` or `go` > 1, `3` the flash does not start with `3C C3`, `4` the image in the flash has no hand-over catch (its code is shorter than `0xF6EB`, or CODE `0xF6E3`–`0xF6EA` is not `90 FF FF 74 01 F0 80 FE`): reloading it would hang the card, `5` `0xFF10` is not 2 (MS2130S: the flash header is not written back yet after a start, ask again). Hosts test status page 4 `d4` b2 before they send it. See [DEVELOPMENT.md](DEVELOPMENT.md#restart-through-the-roms-flash-loader) |

`0xA1` status pages (read by `tools/open_ms2130_ctl.c`, protocol version 10):

| Page | Contents |
| :--- | :--- |
| `0` signal | `d0` flags: b0 HDMI locked, b1 +5V present (`0xE000` bits 27:24; on an MS2131 it reads 1 with no cable in, seen on boards `MS2131_V1.2_20230416` and `U166-C-V1_2`), b2 TMDS clock stable (`0xE09C` bit 17), b3 UVC streaming, b4 NO SIGNAL screen active, b5 USB SuperSpeed, b6 UAC streaming, b7 pillarbox. `d1..2` input width, `d3..4` input height (0 when not locked), `d5` AVI colorspace (`0` RGB, `1` 4:2:2, `2` 4:4:4, `3` 4:2:0) |
| `1` timing | `d0..3` input frame period in 24 MHz ticks (`0xE160`, `0` = unknown; fps = 24e6 / ticks), `d4..5` raw `0xE09C` TMDS rate (TMDS kHz = raw × 375 / 64) |
| `2` audio | `d0..3` detected HDMI ACR sample rate (Hz), `d4` UAC mute, `d5` UAC alt setting |
| `3` output | `d0` UVC format index (`1` YUY2, `2` MJPEG), `d1` frame index (`1` 1080p, `2` 720p, `3` 1024×768, `4` 640×480), `d2..5` frame interval (100 ns) |
| `4` info | `d0` protocol version, `d1` page count, `d2` SPI flash UID valid, `d3` settings (b0 = low-latency single-buffer FRC), `d4` build (b0 = git tree dirty at build time, b1 = git ID valid; *protocol ≥ 19:* b2 = this build has the reload op `0xA4`; set in MS2130 and MS2131 builds) — *`d3`/`d4` protocol ≥ 4*. `d5` EDID (*protocol ≥ 6*): b0..1 live source (as `A3 00` `d2`), b2 saved EDID present, b3 HPD pulse in progress; *protocol ≥ 10:* b4 HPD policy on-stream, b5 HPD driven high now |
| `13` range | RGB quantization (*protocol ≥ 7*): `d0` AVI Q1:Q0 (`0` default, `1` limited, `2` full, `0xFF` = DVI, no AVI InfoFrame), `d1` AVI VIC, `d2` b0 = RGB input treated as full range (the CSC scales it to limited, `0xF039` bit 4), `d3` input bits per component (*protocol ≥ 13*: `8`, `10`, `12`, `16` from the GCP deep-colour mode) |
| `12` store | Persistent settings store (*protocol ≥ 5*): `d0` state (`0` disabled: flash < 128 KB or JEDEC ID unreadable, `1` empty: built-in defaults, `2` a record was loaded), `d1..2` records used of 256 in the current sector, `d3` saved low-latency, `d4` saved pillarbox (`0xFF` = not saved), `d5` JEDEC capacity byte (log2 bytes, `0x14` = 1 MB) |
| `14` audio2 | (*protocol ≥ 8*) `d0..1` UAC volume (int16, 1/256 dB, `0` to `-40*256`), `d2` live `0xF0A3` gain, `d3` health (b0 RX audio FIFO wedged, b1 HDMI rate > 48 kHz = unsupported; *protocol ≥ 18*: 88.2 / 96 kHz are resampled to 48 kHz and b1 is set above 96 kHz only, which stays unsupported), `d4` FIFO wedge recoveries, `d5` raw `0xE27C` |
| `15` fit | (*protocol ≥ 11*) `d0` input state for the committed output mode: `0` no signal, `1` live, `2` live fitted (stored narrower), `3` OUT OF RANGE (unsupported size), `4` OUT OF RANGE (over the SDRAM budget); `d1` b0 fit policy on, b1 OUT OF RANGE screen shown (page 0 b4 is set for both CPU-drawn screens), b2 a TMDS clock but no frames (e.g. a source above 340 MHz); `d2..3` stored SDRAM width; `d4..5` unfitted SDRAM load (Mpx/s, `0` = unknown). Recomputed when the input, the fit setting or the stream changes |
| `16` rawin | (*protocol ≥ 11*) `d0..1` / `d2..3` raw detected active width / height (also for sizes page 0 rejects), `d4..5` input `Htotal` (*protocol ≥ 13*: in pixels, also for deep colour; before, in TMDS clocks) |
| `17` link | (*protocol ≥ 17*) `d0..1` / `d2..3` / `d4..5` TMDS errors on channel 0 / 1 / 2 since the last DMI reset (`0xE824` / `0xE828`, bits 14:0; `0x7FFF` = that many or more, `0xFFFF` = no valid count). The counters need bit 4 of `0xE800` set and are restarted by the DMI reset pulse (bit 15) |
| `11` build | `d0..3` first 8 hex digits of the git commit as a LE u32 (`6bff1cea` → `EA 1C FF 6B`), `d4..5` git commit count. `tools/gen_version.py` writes the same values to `build/fw_version.h`, which `ms2130_reg vidstat <build>` compares against — *protocol ≥ 4* |
| `7` mjpeg | `d0..2` last sampled encoded frame size, `d3..5` mean of the last ~1 s of 10 Hz samples (bytes, 24-bit; `0` unless the live hardware MJPEG path is streaming) — *protocol ≥ 2* |
| `8` out timing | `d0` live `0xF006` divider, `d1..2` htot, `d3..4` vtot, `d5` b0 = hardware path live; output fps = 480 MHz / (div + 1) / (htot × vtot) — *protocol ≥ 2* |
| `9` mjpeg peak | `d0..2` largest sampled frame size in the last ~1 s window — *protocol ≥ 2*. `d3` SDRAM clock now (b1..0: `0` 180, `1` 210, `2` 282 MHz, `3` unknown: PLL2 didn't lock), b6 = this boot tested the chip for 282 MHz, b7 = it passed — *protocol ≥ 16* |
| `5`/`6`/`10` uid | SPI flash 128-bit Unique ID bytes `0..5` / `6..11` / `12..15` (`d0..3`); also the USB iSerial as 32 hex chars. Before protocol 3 the UID was 64-bit and page 6 carried only bytes `6..7` |

## MS2130S audio path (`src/audio.c`)

The receiver FIFO (`0xE240`, `0xE25C`, `0xE27C`, `0xE364`) and N/CTS (`0xE394`, `0xE390`) are as on the MS2130. Measured on the card in [MS2130S.md](MS2130S.md) unless marked *stock*.

* `0xFC00–0xFC10`: receiver audio clock PLL; set for the source rate from N and CTS (`audio_s_clock_set()`, stock `0x8DCB` / `0x996C`). `0xFC16`: status, low bits 7 or 3 = running.
* `0xF700–0xF70B`: audio packetizer, laid out like `0xF100` on the MS2130. It writes nothing until the endpoint has a transfer.
* `0xF0B0–0xF0BB`, `0xF084–0xF086`, `0xF025–0xF027`: audio path setup (*stock* `0xB8E8`).
* `0xF080` bit 7: must be set, otherwise the samples clip at full scale.
* `0xD28E` bit 1: clear = silence.
* `0xD2A2` / `0xD2A3`: level for both channels. `0xD2A2` = 9 passes full level (*stock*), 8 uses `0xD2A3`: out = in × (256 − v) / 256, `FF` = silent. `0xD2A4/A5` and `0xD2A6/A7` are two more stages that do the same.

## MS2130S video path (`src/video_s.c`)

Measured on the card in [MS2130S.md](MS2130S.md) unless marked *stock* (taken from the stock firmware's order, effect not isolated).

* SFR `0xFA` bit 0: what a reset of the 8051 starts, `1` = code RAM, `0` = the mask ROM (loads the flash). SFR `0xFE = 1`: reset the 8051. `0xFA = 0`, `0xFE = 1` starts the image in the flash without a replug. SFR `0xFC = 1`: stock writes it after setting up clock channel 0, probably the CPU clock.
* `0xD100 + n * 0x40`: clock generator channel n (1 USB, 2 SDRAM, 3 output pixel clock and receiver reference); gates in `0xF00E` bit n. VCO = 24 MHz × (`+8` integer + `+9..+11` 20-bit fraction), output = VCO / (2 << `+5`). `+0x10 = 1` applies a new ratio, also on a running clock. `+0x16` bits 2:0 read 3 or 7 while running.
* `0xF007`: bit 7 = output follows the input frame by frame (needs an output clock 1 to 2 % fast; with less it runs free or drops frames, depending on the size), bits 1:0 = output enables.
* `0xF130`: bits 1:0 = input encoding (*stock*: 0 RGB, 2 4:2:2, 1 4:4:4, 3 4:2:0; 4:2:0 not tested), bit 4 = BT.709 instead of BT.601 for RGB input. `0xF131` bit 4 = scale full-range RGB to limited-range YCbCr. It rounds down (0.8 codes on average over all greys, white 233 to 234); `0xFC91` = `0x81` makes that 0.3 and white 235. `0xF135` bit 0 has nearly the same effect. Clearing `0xF131` bit 3 stopped the stream.
* `0xF5xx`: SDRAM and frame buffer, laid out as on the MS2130. `0xF5B5 = 0` also stopped the periodic drops with a slow output clock (not used).
* `0xF610..0xF617`: input and stored width/height; `0xF622..0xF629`: stored and output width/height. The scalers take sizes instead of ratios (`0xF632`/`0xF633` bit 7).
  * `0xF607` bits 0 (horizontal) and 1 (vertical), set at reset: the input scaler steps by in / (stored - 1) instead of in / stored. Reductions then end one column and one line early (dark last line). 1:1 needs them set.
  * `0xF604` bits 5:2 = horizontal filter as in the MS2130's `0xF601`. Bits 1:0 = `0` or `2`: not scaled. The 4-tap filter takes pixels outside the picture as 0, so the outer 2 to 3 columns are too bright.
  * `0xF634`/`0xF635` bits 2:0 (vertical / horizontal): taken off the stored size for the step of the output scaler. With `0` the last line or column of an enlargement is blended with nothing (half brightness).
  * `0xF640..0xF646` = picture window, `0xF648..0xF64E` = frame window. A picture window wider than the frame is cropped.
* `0xF06C`: bit 0 = input straight to the encoder or output, no scaler; bit 1 clear with `0xF007` bit 5 set = input at half width; bit 2 clear with `0xF007` bit 6 set = output with two pixels per clock (window and `0xF638` halved).
* `0xF065` bit 0 and `0xF660` bit 0 = scaler locked to the input's lines, for the JPEG buffer; `0xF664` (16-bit) = offset between input and output in lines.
* `0xF636` bits 5:3 / `0xF637` bits 2:0 = buffer format: `0`/`0` NV12 (with `0xF636` bit 6), `1`/`4` RGB24, `2`/`1` YUY2. RGB24 output: `0xF06D` bit 5 clear, `0xF06E` = `2`, `0xF136` bits 3:2 = `2`.
* `0xFE80..0xFEBF`: chroma buffer for NV12, same layout as `0xF580`. `0xF5BF` = `7` ties it to the luma buffer. Writing it while streaming upsets the order of the frames until the next start.
* `0xF860..0xF89F`: buffer for finished JPEGs, same layout; `0xF861` bit 3 and `0xF86B` bit 5 set = repeats frames, clear = drops them. `0xF141` = output period, `0xF145` = `62500`, `0xF149` = the difference, all in 150 MHz ticks (32-bit). `0xF14F` = `0` / `3` with the two modes. `0xF04C` bit 2 selects this path.
* `0xF008` bit 2 = encoder clock of 300 MHz or more (*stock*). `0xD240..0xD25E` = table for 4:2:0 input, with `0xF007` bit 4 and `0xF006` bit 2 (*stock*, not tested).
* `0xF638..0xF64F`, `0xF65A..0xF65D`: output timing, see `timing_configure()`.
* `0xF620`: bit 0 = timing latch, clears at an output VSYNC.
* `0xF70C`, `0xF720..0xF73B`: packetizer, same layout as `0xF10C`, `0xF120..0xF13B`. Halves of `0x7400` bytes.
* `0xFE00..0xFE67`: MJPEG encoder, write-only (reads return an unrelated constant). See `jpeg_configure()`. `0xFE20`: reset (`2`), run (`1`), bits 7:6 = engines (`0` = eight). Engine records of 8 bytes at `0xFE04`, `0xFE30`, `0xFE38` .. `0xFE60`: height (BE), `1`, `0xE6` (with restart markers), `0`, `0`, MCU count - 1 (BE). `0xFE26`/`0xFE27`: quantization table index and data. `0xFE21..0xFE24`: width and height for the JPEG header (LE). `0xF04C` bit 1 selects MJPEG.
* `0xFC80` bit 0 = sharpening. `0xFC90..0xFC93` = brightness (signed), contrast, saturation, hue (signed). `0xFCB9` bit 0 = pattern generator in place of the picture, `0xFCBA` bits 4:0 = its pattern, with the codes of `0xF6EA` (0 = black).
