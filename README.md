# Spool Locator

When you tap a spool's NFC tag on the reader, Spoolman moves that spool to the reader's location (for example "Drybox 1" or "Shelf A"). Each reader gets its own location, the same way each printer reader gets its own feeder channel.

## How it finds the spool

**1. Spool ID written on the tag (preferred).** The reader reads the tag's NDEF records and looks for a Spoolman spool ID. Any of these work:

| Written on the tag | Example |
|---|---|
| Spoolman label format (recommended) | `web+spoolman:s-4` |
| Spoolman spool URL | `http://10.10.12.5:7912/spool/show/4` |
| Just the number | `4` |
| JSON field | `{"spool_id": 4}` |

To write one with a phone, open **NFC Tools** → **Write** → **Add a record** → **Text**, enter `web+spoolman:s-4` (with your spool's number), and tap the tag. Use the spool ID shown in Spoolman. If the tag also holds OpenSpool data for the printer, add the text record as an extra record and keep the OpenSpool record first.

**2. Tag UID (fallback).** If the tag has no spool ID, the reader looks up its UID in Spoolman's **Card UIDs** custom field (`card_uids`), the same field paxx12 SpoolLink uses. This only works if every tag has a unique UID. Some cheap NTAG clones share one UID, so write spool IDs on those.

Then it sends `PATCH /api/v1/spool/{id}` with `{"location": "<this reader's location>"}`.

## Wiring (PN532 switches set to HSU/UART)

| PN532 | ESP32-C3 |
|---|---|
| SCL | GPIO3 |
| SDA | GPIO4 |
| VCC | 3V3 |
| GND | GND |

## Build and flash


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
