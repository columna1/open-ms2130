# MS2130 Hardware & Register Reference

Mapped from live USB HID register snapshots and 8051 firmware analysis (`MS2130_undated_backup_25ce_b559.bin`).

## SPI Flash Image Format (`3C C3`)
| Offset | Size | Field |
| :--- | :--- | :--- |
| `0x00` | 2 B | Magic: `0x3C 0xC3` |
| `0x02` | 2 B | `code_len` (big-endian, max `0xFFCC`) |
| `0x08` | 4 B | Boot flags (`0x80 0x00 0x00 0x00`) |
| `0x30` | `code_len` | 8051 code image loaded at `0x0000` |
| `0x30 + code_len` | 2 B | Header checksum: `sum(fw[0x02..0x2F]` excl. `0x0C..0x0F`) & 0xFFFF` (BE) |
| `0x32 + code_len` | 2 B | Code checksum: `sum(fw[0x30..0x30+code_len-1]) & 0xFFFF` (BE) |

## Hardware SPI Flash Controller (SFRs `0xC7`–`0xCA`, `P2.2`)
Verified from `0xBD17` / `0xBBF6` / `0xBDE3` / `0xA583` / `0x645B`:
* `XDATA 0xF01F`: `0x00` before GPIO mux setup, `0x10` to enable hardware SPI.
* `P2.2` (SFR bit `0xA2`): SPI `CS#` (0 = active, 1 = idle).
* `SFR 0xC8` (`SPICON`): bit 7 (`0xCF` = `SPIF`) set when transfer completes; **write 1 to clear (`SETB 0xCF`)**.
* `SFR 0xC9` (`SPIDAT`): SPI shift/FIFO data register (write starts shift, read returns RX byte).
* `SFR 0xCA` (`SPICFG`): bits 7:6 enable 4-byte burst mode; clear (`&= 0x3F`) for single-byte mode.

## Synopsys DWC3 USB 3.0 Core (SFR Bridges `0xD1`–`0xD6` & `0xD9`–`0xDE`)
Verified from `0x38D4` / `0x38E1` / `0xA08E` / `0xAFB6` / `0x8461` / `0x91C6` / `0x9D56`:
* **USB3 IRQ:** 8051 `EXT0` (vector `0x0003`, `IE.0`).
* **DWC3 Register Bridge (32-bit LE):**
  * `SFR 0xD5` (`addr_lo`), `SFR 0xD6` (`addr_hi`) — standard Synopsys DWC3 offsets (`0xC110` `GCTL`, `0xC200` `GUSB2PHYCFG0`, `0xC2C0` `GUSB3PIPECTL0`, `0xC400`–`0xC40C` `GEVNT*`, `0xC700` `DCFG`, `0xC704` `DCTL`, `0xC708` `DEVTEN`, `0xC70C` `DSTS`, `0xC720` `DALEPENA`, `0xC800+ep*0x10` `DEPCMD*`).
  * `SFR 0xD1`..`0xD4`: bytes 0..3 (little-endian). Always mask `EA` during 4-byte access.
* **DWC3 DMA RAM Bridge (32-bit LE):**
  * `SFR 0xDD` (`addr_lo`), `SFR 0xDE` (`addr_hi`)
  * `SFR 0xD9`..`0xDC`: bytes 0..3 (little-endian).
  * **DMA RAM map:**
    * `0xF800`..`0xF97F`: EP0–EP7 TRB pools (48 B / 3 TRBs each, stride `0x30`)
    * `0xFA00`..`0xFAFF`: Event Buffer 0 (256 B = 64 × 4-byte events)
    * `0xFB00`..`0xFB07`: EP0 SETUP 8-byte buffer
    * `0xFB10`..`0xFBFF`: EP0 control IN/OUT data buffer
* **MS2130 USB Clocks / PHY Wrapper (`0xF0xx` / `0xF2xx`):**
  * `0xF005 |= 0x40`, `0xF00B |= 0x03`, `0xF209 = 0x02`, `0xF221 = 0x03`, `0xF082 = 0x00`, `0xF215 = 0x01`, `0xF12A = 0x00`.
* **Stock DWC3 Init Constants:**
  * `0xC19C |= (1 << 14)`
  * `GUSB2PHYCFG0 (0xC200) = 0x0000140F`
  * `0xC11C &= ~0x02`
  * `GCTL (0xC110)`: `PRTCAPDIR = 2` (Device Mode)
  * `GUSB3PIPECTL0 (0xC2C0) |= 0x01020000`
  * `DEVTEN (0xC708) = 0x00000C56`

## USB HID Vendor Protocol (Interface 4, Report ID 1, 8-byte feature reports)
| Cmd | Direction | Meaning |
| :--- | :--- | :--- |
| `0xB5` | Set+Get | Read XDATA: `B5 <hi> <lo>` → response byte 3 |
| `0xB6` | Set | Write XDATA: `B6 <hi> <lo> <val>` |
| `0xC5` | Set+Get | Read 8051 SFR: `C5 <sfr>` → response byte 2 |
| `0xC6` | Set | Write 8051 SFR: `C6 <sfr> <val>` |
| `0xF7` | Set/Get | SPI flash read: `F7 01 <a2> <a1> <a0> <len_hi> <len_lo>`, then `F7 00 00 00 00 <off_hi> <off_lo> 00` |
| `0xF8` | Set | SPI flash write: `F8 01 <a2> <a1> <a0> <len_hi> <len_lo>`, then `F8 00 <6 bytes>` chunks |
| `0xFE` | Set | SPI flash chip erase |

## XDATA Video Pipeline Blocks
* **`0xF0xx`**: `0xF030`/`0xF039` video routing, `0xF060`–`0xF065` DDC/EDID RAM
* **`0xF1xx`**: `0xF120`–`0xF12F` Output Pixel Clock PLL (`VPLL`)
* **`0xF5xx`**: SDRAM & FRC — Buffer 0 `0xF591`–`0xF593`/`0xF584`–`0xF586`, Buffer 1 `0xF594`–`0xF596`/`0xF587`–`0xF589` (`F596=0x00, F589=0x0F` = single-buffer low-latency)
* **`0xF6xx`**: Output Timing Generator (`F620` latch, `F622`–`F625` `htot`/`vtot`, `F62E`–`F651` active windows with `HDE_START >= 96` for SDRAM line prefetch), Sharpening (`F6B0`), Luma/Chroma (`F6BE`/`F6BF`)
* **`0xFCxx`**: UVC video-to-USB bridge & bulk DMA
