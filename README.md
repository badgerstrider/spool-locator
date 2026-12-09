# Spool Locator

Tap a filament spool's NFC tag on the reader, and Spoolman moves that spool to the reader's location (for example "Drybox 1" or "Office Closet"). Put one reader at each storage spot and Spoolman always knows where every spool is.

It's built from the same hardware as the Snapmaker U1 drybox NFC reader: an ESP32-C3 and a PN532.

## 🔌 Web flasher

**[badgerstrider.github.io/spool-locator](https://badgerstrider.github.io/spool-locator/)**

You can flash the reader straight from your browser, with nothing to install.

> **Browser support:** use **Chrome, Edge, Brave or Opera on a desktop or laptop computer**. The flasher uses Web Serial, which **Safari, Firefox and phone or tablet browsers don't support**. Use a USB-C cable that carries data, not a charge-only one.

## Requirements

Both of these must be **installed and running** before the reader can do anything:

- **[Spoolman](https://github.com/Donkie/Spoolman)**: the reader looks up spools and updates their location through Spoolman's API. It must be reachable from the reader's Wi-Fi network (default port `7912`).
- **[paxx12 Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware)** on the Snapmaker U1, with the Spoolman integration (SpoolLink) turned on under *Firmware Config → Settings → Snapmaker Components → Spoolman Integration*. This creates the **Card UIDs** field in Spoolman and keeps the printer, Spoolman and your tags in sync.

Hardware for each reader:

- ESP32-C3 board (e.g. ESP32-C3 Super Mini)
- PN532 NFC module, with its mode switches set to **HSU/UART**
- NTAG213/215/216 tags on your spools

## Wiring

| PN532 | ESP32-C3 |
|---|---|
| SCL | GPIO3 |
| SDA | GPIO4 |
| VCC | 3V3 |
| GND | GND |

### Buzzer (optional)

A 12 mm **passive** buzzer plays a sound for each scan result. Make sure it says *passive* (externally driven), not active.

**Piezo buzzer (simplest):** a piezo draws only a few milliamps, so it connects straight to the board:

| Buzzer | ESP32-C3 |
|---|---|
| **+** | **GPIO1** (optionally through a 100 Ω resistor) |
| **−** | **GND** |

**Magnetic buzzer** (louder, lists a coil resistance around 16 Ω or 30–50 mA): it draws more current than a GPIO pin should supply, so drive it through an NPN transistor:

| From | To |
|---|---|
| ESP32-C3 **GPIO1** | 1 kΩ resistor → transistor **base** |
| Transistor **base** | 10 kΩ resistor → **GND** (keeps it off while booting) |
| Transistor **emitter** | **GND** |
| Transistor **collector** | buzzer **−** |
| Buzzer **+** | **3V3** (or 5V if your buzzer is rated 5V, for more volume) |
| 1N4148 diode | across the buzzer: stripe (cathode) to buzzer **+**, other end to buzzer **−** |

Any small NPN transistor works, such as an S8050, 2N2222 or BC547. Check the pin order on its datasheet, because they differ.

| Sound | When |
|---|---|
| Rising two-note chirp ✓ | Spool checked or moved |
| Crickets 🦗 | Unknown tag |
| Low descending "bonk" | Error |

To turn the sounds off, set **Buzzer sounds** to `off` on the setup page (hold BOOT for 3 seconds to open it).

## Setup

1. Flash the reader with the [web flasher](https://badgerstrider.github.io/spool-locator/). If the board isn't detected, unplug it, hold **BOOT** while plugging it back in, then try again. When it finishes, press **RESET**.
2. On your phone or computer, join the Wi-Fi network named `Spool-Locator-XXXX`. A setup page should open. If it doesn't, go to `http://192.168.4.1`.
3. Choose **Configure WiFi**, pick your network, and fill in:
   - **Spoolman IP address**: just the address, e.g. `192.168.1.50`. The reader adds `http://` and Spoolman's default port `7912` itself. If your Spoolman uses a different port, type it as `192.168.1.50:8000`.
   - **Location**: the name this reader assigns, e.g. `Drybox 1`
4. Save. The reader connects and is ready.

To change these settings later, **hold BOOT for 3 seconds** while the reader is running and the setup page opens again. Don't hold BOOT while plugging the board in, because that puts it into flashing mode.

## Toolhead readers (Snapmaker U1)

A reader can also be set up for one of the U1's four toolheads. Mount one at each spool holder, and when you tap a spool on it, that toolhead loads the spool's filament details from Spoolman.

**Needs:** the paxx12 Extended Firmware with the Spoolman integration (SpoolLink) turned on, and Spoolman.

**Setup:** on the setup page, fill in the optional **Toolhead reader** section:
- **Snapmaker U1 IP address**: just the address, e.g. `192.168.1.60`. The reader adds Moonraker's port `7125` itself.
- **Toolhead number**: `1` to `4`.
- **Location** is optional here. Set it (for example `U1 Toolhead 2`) if you also want Spoolman's location updated; leave it blank for toolhead-only.

**How it works:** SpoolLink finds a toolhead's spool by the card UID the printer receives, looked up in Spoolman's Card UIDs field. Tags from the same batch can share one real UID, so the reader gives every spool its own stand-in UID based on its spool ID (`534C00` followed by the ID in hex, e.g. spool 4 is `534C0000000004`). On each tap it:

1. finds the spool (spool ID written on the tag, or the tag's UID as a fallback),
2. adds the spool's stand-in UID to its **Card UIDs** in Spoolman if it isn't there yet (other UIDs and fields are kept),
3. sends that UID to the printer for the chosen toolhead (`POST /printer/filament_detect/set`), and SpoolLink loads the spool's filament details onto it.

The serial log shows `[spoolman] linked UID … to spool #4 for SpoolLink` the first time a spool is used, and `[printer] toolhead 2 updated` on every tap.

## Tagging your spools

The reader finds the spool in one of two ways.

### 1. Spool ID written on the tag (recommended)

Write the Spoolman spool ID to the tag as an NDEF record. Any of these formats works:

| Written on the tag | Example |
|---|---|
| Spoolman label format (recommended) | `web+spoolman:s-4` |
| Spoolman spool URL | `http://192.168.1.50:7912/spool/show/4` |
| Just the number | `4` |
| JSON field | `{"spool_id": 4}` |

**To write a tag with your phone:** open the free **NFC Tools** app → **Write** → **Add a record** → **Text**, enter `web+spoolman:s-4` (with your spool's ID from Spoolman), then tap **Write** and hold the tag to the phone.

**Tags with OpenSpool data for the printer:** a tag can hold both. Keep the OpenSpool record first and add the `web+spoolman:s-N` text record as a second record. The printer reads the OpenSpool data, and the Spool Locator finds the spool ID.

### 2. Tag UID (fallback)

If a tag has no spool ID written on it, the reader looks up the tag's UID in Spoolman's **Card UIDs** field, the same field SpoolLink uses.

> ⚠️ This only works if every tag has a **unique** UID. Some cheap NTAG clones all share the same UID, so every tag would match the same spool. If that happens, write spool IDs on your tags (method 1) and clear the Card UIDs field on the affected spool.

After finding the spool, the reader sends `PATCH /api/v1/spool/{id}` with `{"location": "<this reader's location>"}`.

## LED

| Signal | Plain LED (default) | RGB LED |
|---|---|---|
| No Wi-Fi | solid on | red |
| Idle, ready | off | dim green |
| Looking up a tag | on | blue |
| Spool moved, or already there | 2 blinks | 2 green blinks |
| Unknown tag (no matching spool) | 4 fast blinks | 4 yellow blinks |
| Error (Spoolman unreachable, etc.) | 1 long blink | 1 long red blink |
| Heartbeat: everything reachable (every 60 s) | 3 quick blinks | 3 quick blue blinks |

Every 60 seconds the reader checks that it can reach Spoolman, and the U1 too if it's a toolhead reader. If they all answer, it blinks 3 times quickly. If a reader stops doing its heartbeat blink, something it needs is offline; the log says which.

Most ESP32-C3 Super Minis have a plain single-color LED. If your board has a WS2812 RGB LED, set `-D LED_IS_RGB=1` in `platformio.ini` and build from source.

## Troubleshooting with the serial log

Open the flasher page, click **Connect**, and choose **Logs & Console** (or use any Web Serial terminal at 115200 baud).

```
[pn532] found chip PN532, firmware 1.6
[tag] UID=048C67B1780000 spool ID on tag=4
[spoolman] spool #4 moved: "Office Closet" -> "Drybox 1"
```

| Log message | Meaning |
|---|---|
| `[pn532] not found` | Check the wiring, and that the PN532 switches are set to HSU/UART. |
| `tag says spool #N but Spoolman has no such spool` | The ID written on the tag doesn't exist in Spoolman. |
| `no spool ID on the tag and no spool has card UID …` | Write a spool ID to the tag, or add its UID to the spool's Card UIDs field. |
| `couldn't read tag contents, hold it still` | The tag moved away mid-read. Hold it on the reader a moment longer. |
| `GET … failed` | The reader can't reach Spoolman. Check the Spoolman IP address and that Spoolman is running. |
| `[heartbeat] … did not answer` | The 60-second check couldn't reach Spoolman or the U1, so there's no heartbeat blink. |
| `[retry] spool #N queued` | A tap couldn't get through. The reader retries it every 10 s for 60 s, then plays the success sound if it works. |

## Notes

- A tag left on the reader is handled once. Lift it and tap again to re-send.
- If Spoolman or the U1 doesn't answer, the reader keeps the last tap and retries it for 60 seconds. A newer tap replaces it.
- UID lookup searches up to 1000 spools (archived spools are skipped), the same limit SpoolLink uses.
- If Wi-Fi connects unreliably on a Super Mini, add `WiFi.setTxPower(WIFI_POWER_8_5dBm);` after the connection in `runWifiSetup()` and build from source. Some boards have weak antennas.

## Build from source (optional)

You only need this to change the code. The web flasher is rebuilt automatically every time code is pushed to `main`.

1. Install VS Code and its **PlatformIO IDE** extension.
2. Open this folder in VS Code (File → Open Folder).
3. Plug in the ESP32-C3 and click **Upload** (→) in the PlatformIO status bar.
4. Click **Serial Monitor** (plug icon) to watch the log.

Or from a terminal: `pio run -t upload` then `pio device monitor`.
