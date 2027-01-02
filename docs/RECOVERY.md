# Recovery with the flash pins

For a card whose firmware no longer gets USB working, so that every replug starts the same broken image again. Opening the card is enough, without an SPI programmer.

**If the card still shows up on USB, don't open it.** As a capture card or as the ROM loader (`534d:2130`, or `345f:0001` on the MS2130S and MS2131S), it can be written with `open-ms2130-flash`, see [Build & Flash](../README.md#build--flash).

## How it works
At every power-up, the chip's mask ROM reads the image from the SPI flash. If it can't read a valid header, it starts its own USB loader instead. Shorting the flash's data output to ground for that moment makes the header unreadable, whatever the flash holds. Firmware can't prevent this, because none has run yet.

## The pins
> [!CAUTION]
> This is at your own risk. A short to the wrong pin can destroy the card or the USB port. Never touch pin 8 (3.3 V) with the short, nor pins 3 and 7: many boards connect those straight to 3.3 V.

The flash is a small chip with 8 pins and a marking that starts with `25`, such as `25VQ80`. A dot on the chip marks pin 1. Seen from above, the pins count counter-clockwise from there. This is an MS2130 with the USB plug on the right:

![Flash chip on an MS2130 board, pins 2 (data output) and 4 (ground) marked](images/flash_pins_ms2130.jpg)

| Pin | Signal | Pin | Signal |
| :--- | :--- | :--- | :--- |
| 1 | `CS#` | 8 | `VCC`, 3.3 V: **don't touch** |
| **2** | **`DO`, data output** | 7 | `HOLD#`: **don't touch** |
| 3 | `WP#`: **don't touch** | 6 | `CLK` |
| **4** | **`GND`** | 5 | `DI` |

This is the usual pinout of a `25xx` flash. Look up the marking if your chip is another one. Other boards have the chip in another place.

## Steps
1. Unplug USB **and all HDMI and audio cables**. A connected HDMI device may keep the card powered, and then the ROM doesn't start again.
2. Open the case and connect **pin 2 to pin 4**. Either of these works without touching pin 3:
   - a SOIC8 clip **without the programmer attached**, with a jumper wire between its contacts for pins 2 and 4
   - a thin insulated wire with bare ends, held on both pins. Don't lay tweezers across them.
3. Plug in USB with the short in place, and wait about 3 seconds.
4. **Remove the short and leave USB plugged in.** The flash can't be read or written with it.
5. Check for the ROM loader, on Linux with `lsusb`: `534d:2130` (MS2130, MS2131) or `345f:0001` (MS2130S, MS2131S).
6. Write an image that is known to work, for example from a [release](https://github.com/columna1/open-ms213x/releases) or your backup, and wait for `Verified`:

   ```bash
   build/open-ms2130-flash -b ms2130 image.bin     # or ms2131, ms2130s, ms2131s: what the card really is
   ```
7. Unplug the card and plug it in again without the short.

**The old firmware starts instead of the ROM loader:** the short had no contact at power-up. Unplug everything and try again.

**`Access denied` on Linux:** your user may not open the ROM loader. Allow it, then replug (with the short again) or trigger udev:

```bash
echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="534d", ATTR{idProduct}=="2130", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/70-ms213x-rom.rules
sudo udevadm control --reload
sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=534d
```

On an MS2130S or MS2131S, use `345f` and `0001` instead.

**It doesn't work at all:** write the flash with an SPI programmer (CH341A + SOIC8 clip, set to 3.3 V).

## What was tried
- **One MS2130, pins 2 and 4:** the ROM loader started although the flash held a complete, valid image. With the short removed, the flash could be read, written and verified over USB.
- **One opened MS2130S:** a wire that held a flash signal low during power-up started the ROM loader, and the flash could be written after it was released. Which pin that was is not known.
- **Not tried:** the MS2131 and the MS2131S. Their ROMs also start the loader when the header is not valid, so it should work there.
