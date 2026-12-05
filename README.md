# Spool Locator

When you tap a spool's NFC tag on the reader, Spoolman moves that spool to the reader's location (for example "Drybox 1" or "Shelf A"). Each reader gets its own location, the same way each printer reader gets its own feeder channel.

It uses the same hardware and wiring as the Snapmaker U1 drybox reader (ESP32-C3 + PN532).

## How it finds the spool

The reader looks up the tag's UID in Spoolman's **Card UIDs** custom field (`card_uids`). The paxx12 SpoolLink integration uses this same field, so a tag already linked through SpoolLink or the Filament Manager works here with no extra setup. To link a tag by hand, paste the UID from the serial log (e.g. `048C67B1780000`) into that spool's Card UIDs field. Use uppercase hex with no separators, and separate multiple UIDs with commas.

Then it sends `PATCH /api/v1/spool/{id}` with `{"location": "<this reader's location>"}`.

## Wiring (PN532 switches set to HSU/UART)

| PN532 | ESP32-C3 |
|---|---|
| SCL | GPIO3 |
| SDA | GPIO4 |
| VCC | 3V3 |
| GND | GND |

## Build and flash

This firmware is custom, so there's no web flasher. Build it with PlatformIO:

1. Install VS Code and its **PlatformIO IDE** extension.
2. Open this folder in VS Code (File → Open Folder).
3. Plug in the ESP32-C3 and click **Upload** (→) in the PlatformIO toolbar. If the board doesn't show up, hold BOOT while plugging it in, then try again.
4. Click **Serial Monitor** (plug icon) to watch the log.

Or from a terminal: `pio run -t upload` then `pio device monitor`.

## First-time setup

1. After flashing, join the Wi-Fi network named `Spool-Locator-XXXX`. A setup page should open; if not, go to `http://192.168.4.1`.
2. Choose **Configure WiFi**, pick your network, and fill in:
   - **Spoolman URL**: e.g. `http://10.10.10.20:7912`
   - **Location**: the name this reader assigns, e.g. `Drybox 1`
3. Save. The reader connects and is ready.

To change these later, **hold BOOT for 3 seconds** while the reader is running and the setup portal opens again. (Don't hold BOOT while plugging it in, because that puts the chip into flashing mode.)

## LED

| Signal | Plain LED (default) | RGB LED |
|---|---|---|
| No Wi-Fi | solid on | red |
| Idle, ready | off | dim green |
| Looking up a tag | on | blue |
| Spool moved, or already there | 2 blinks | 2 green blinks |
| Tag not linked to any spool | 4 fast blinks | 4 yellow blinks |
| Error (Spoolman unreachable, etc.) | 1 long blink | 1 long red blink |

If your board has a WS2812 RGB LED, set `-D LED_IS_RGB=1` in `platformio.ini`.

## Serial log examples

```
[tag] UID=048C67B1780000
[spoolman] spool #12 moved: "Shelf A" -> "Drybox 1"
```
```
[tag] no spool in Spoolman has card UID 04A1B2C3D4E5F6 (add it to the spool's Card UIDs field)
```

## Notes

- The reader searches up to 1000 spools (archived spools are skipped), the same limit SpoolLink uses.
- A tag left on the reader is handled once. Lift it and tap again to re-send.
- If Wi-Fi connects unreliably on a Super Mini, add `WiFi.setTxPower(WIFI_POWER_8_5dBm);` after the connection in `runWifiSetup()`. Some boards have weak antennas.
