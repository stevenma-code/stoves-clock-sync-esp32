# Bluetooth protocol notes

How the clock on a Stoves Richmond Deluxe (Okida OT timer) is set over Bluetooth Low Energy. These notes were worked out by observing the timer's Bluetooth behaviour (scans, connections and captures) and the packet format the original Zeus app used. No code or files from that app are included in this repository.

Everything here was checked on **one cooker** (Stoves Richmond Deluxe 444444926, ST RICH DX S1100Ei). Items marked **untested** were not tried on a real cooker.

## Advertising

| Field | Observed |
|---|---|
| Device name | `Oven` |
| Advertised service | `0xCBBB` (16-bit UUID, full form `0000CBBB-0000-1000-8000-00805F9B34FB`) |
| Manufacturer data | `fe 00 fa` (meaning unknown, possibly a model identifier) |
| Radio | The Bluetooth address belongs to Cypress Semiconductor (Infineon), so the timer is probably built around a PSoC/CYBLE module |

The timer only accepts a connection when its Bluetooth is switched on. Hold **Menu** for 2 seconds (beep) to switch it on; the Bluetooth symbol then flashes. A **flashing** symbol means nothing is connected; a **solid** symbol means a device is connected.

## GATT layout

| Service | Characteristic | Properties |
|---|---|---|
| `0x1800` Generic Access | | |
| `0x1801` Generic Attribute | | |
| `0xCBBB` (custom) | `0xCBB1` | Read, Write, Notify |

Handles seen in a capture: service starts at `0x000C`, characteristic declaration `0x000D`, **value `0x000E`**, client configuration descriptor `0x0010`. These may differ on other models, so look the characteristic up by UUID rather than by handle.

Reading `0xCBB1` returns an empty value until a command has been sent.

## Command packet (12 bytes)

All commands are written to `0xCBB1` as a 12-byte packet:

| Byte | Meaning |
|---|---|
| 0 | `0xAD` (fixed header) |
| 1 | Request type |
| 2 | `0x00` |
| 3 | Status / action |
| 4 | Cooking time, hours |
| 5 | Cooking time, minutes |
| 6 | Delay time, hours |
| 7 | Delay time, minutes |
| 8 | Current hour (0 to 23, local time) |
| 9 | Current minute |
| 10 | Current second |
| 11 | `0x00` |

Bytes 8 to 10 are always the current local time. There is no date and no time-zone field, so the sender must apply UK daylight saving itself.

### Request types

| Request | Byte 1 | Byte 3 | Status |
|---|---|---|---|
| **Sync clock** | `0x58` | `0x00` | **Works** (this project) |
| Read state | `0x57` | `0x00` | Untested. The reply arrives as a notification on `0xCBB1`; its layout was not examined. |
| Set timer | `0x00` | `0x01` | Untested |
| Cancel timer | `0x00` | `0x04` | Untested |

Bytes 4 to 7 are zero for a clock sync.

### Example

Set the clock to 13:20:00:

```
AD 58 00 00 00 00 00 00 0D 14 00 00
```

## Pairing and security

This is the part that needs care.

- The timer answers ordinary Bluetooth lookups (service discovery, enabling notifications) **without** pairing.
- Until the central is **paired (bonded)** and the link is encrypted, the timer **ignores writes to `0xCBB1`**. It sends no error, so a write with response simply times out after 30 seconds (the host reports a timeout, then disconnects).
- Pairing requests were **ignored with no reply at all** (no pairing response, no failure) while the timer still held pairings from earlier. Pairing worked immediately after **all stored pairings were cleared on the timer** (hold **Menu** and **+** for 5 seconds) and pairing mode was started again (hold **Menu** for 2 seconds).
- After clearing, **legacy pairing** (LE Secure Connections off, bonding on) completed in about 0.4 seconds and **no passkey was requested**. The user manual describes a 6-digit code scrolling across the display, so other units or firmware may ask for one. The sketch handles both cases.
- After pairing, the timer acknowledged a write with a normal Write Response and the clock changed.
- The bond is stored by the ESP32 (NimBLE keeps it in flash) and re-used for later connections. Clearing the timer's pairings removes the ESP32's pairing as well.
- The timer accepts **one connection at a time**.

## Behaviour notes

- Immediately after a request times out, the timer can refuse new connections for a while (connection error `0x3e`). Waiting a minute or two cleared it.
- On an ESP32, Bluetooth and Wi-Fi share one radio. The Bluetooth connection was unreliable while Wi-Fi was active, so the sketch switches Wi-Fi off except for its brief NTP checks.
- Skipping the ATT MTU exchange when connecting is harmless; the packet is only 12 bytes.

## Reproducing the findings

1. Scan with a phone app such as nRF Connect, with the timer's symbol flashing.
2. Look for a device called `Oven` that advertises service `0xCBBB`.
3. After pairing, write the 12-byte packet above to characteristic `0xCBB1` with a write request.

If you find the layout of the notification replies, the timer commands, or differences on other models, please open an issue or pull request.
