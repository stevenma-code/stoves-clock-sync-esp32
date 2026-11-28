# Stoves cooker clock sync (ESP32)

Keep the clock on a Stoves oven & hob correct, automatically, using an ESP32 and Bluetooth Low Energy.

The Stoves **Zeus** app used to set the cooker's clock over Bluetooth. It is no longer available, so after a power cut or a clock change (GMT/BST) the clock has to be set by hand and my clock did drift somewhat too. This project replaces the app for that one job: an ESP32 holds a Bluetooth connection to the cooker's timer, and writes the correct UK local (Internet) time to it every 12 hours.

> **Unofficial.** This project is not affiliated with, endorsed by or supported by Stoves or Glen Dimplex. "Stoves", "Zeus", "Okida" and any other product names are trademarks of their owners and are used here only to say which hardware this works with. Use it at your own risk (see [Safety](#safety-and-disclaimer)).

## What it does

- Connects to the cooker's timer over Bluetooth Low Energy and **sets its clock** (hours, minutes, seconds, UK local time with automatic GMT/BST).
- **Keeps the Bluetooth link open**, so the timer's Bluetooth symbol stays solid. It reconnects automatically if the link drops.
- Gets the accurate time from the internet (NTP) **twice a day, at 03:00 and 15:00**, then switches Wi-Fi off again (Wi-Fi and Bluetooth share one radio on the ESP32, and leaving Wi-Fi on made the Bluetooth link unreliable).
- Has a **first-time setup web page**: the ESP32 creates its own Wi-Fi network, you join it with a phone, pick your home Wi-Fi, enter its password and pair the cooker. No code editing and no passwords in the source.
- **Hold the BOOT button for 5 seconds** to forget the Wi-Fi settings and run setup again.

It only sets the **clock**. It does not start, stop or change any cooking timer, and nothing it does is meant to touch the oven's heating.

## Tested hardware

| Item | Details |
|---|---|
| Cooker | Stoves Richmond Deluxe, model number 444444926 (ST RICH DX S1100Ei) |
| Timer / clock | Okida OT-2000 (I think!) | 3 Capacitive Buttons
| ESP32 board | "ESP32S" 30-pin development board, ESP-WROOM-32 module, CP2102 USB chip |
| Software | Arduino IDE, ESP32 core 3.3.x, NimBLE-Arduino 2.5.2 |

Status: working on the author's cooker. Other Stoves, Belling or Glen Dimplex ovens that used the Zeus app and have an Okida Bluetooth / BLE clock may well use the same Bluetooth protocol, but that is **not confirmed**. If you try it, please [report what happens](#does-it-work-on-your-cooker) so the list above can grow.

## What you need

- An **ESP32 board with Bluetooth LE** (the classic ESP32S / ESP-WROOM-32 on a 30 pin development board is what was tested; the ESP32-S2 has no Bluetooth and will not work).
- A USB cable and a phone charger to power it permanently, within Bluetooth range of the cooker (a few metres).
- 2.4 GHz Wi-Fi at home (the ESP32 does not support 5 GHz Wi-Fi).
- [Arduino IDE](https://www.arduino.cc/en/software) with:
  - the **ESP32 board package** by Espressif (Boards Manager), and
  - the **NimBLE-Arduino** library by h2zero, **version 2.5.2**. Use Library Manager or pick a 2.3.x version. Version 3.x has a different API and the sketch will not compile with it.

## Install

1. Download this repository (green **Code** button, then **Download ZIP**) and unzip it.
2. Open `stoves-clock-sync/stoves-clock-sync.ino` in the Arduino IDE.
3. Choose **Tools, Board, ESP32 Arduino, ESP32 Dev Module** and your COM port.
4. Press **Upload**. There is nothing to edit first.

## First-time setup

1. Power the ESP32 & the red LED comes on & stays on. The on-board blue LED blinks quickly: it is in **setup mode**.
2. On your phone, join the Wi-Fi network **Stoves-Clock-Setup** (it is open, with no password). A setup page opens, or browse to `http://192.168.4.1`.
3. **Step 1, Wi-Fi:** choose your home network, enter the password and press **Save and test**. Your phone may drop off the setup network for a moment while the ESP32 connects to your router. If the page stops responding, rejoin Stoves-Clock-Setup and reload; the result is kept.
4. **Step 2, cooker pairing:**
   1. On the timer, **clear old pairings**: hold **Menu** and **+** for 5 seconds. I also power cycled my cooker but this probably isn't necessary.
   2. Start pairing mode: hold **Menu** for 2 seconds until the Bluetooth symbol flashes.
   3. Press **Pair with cooker** on the page. If, usually when, the timer shows a 6-digit code, type it into the box that appears.
   5. **Step 3:** press **Finish and restart**.

After that the ESP32 connects to your Wi-Fi, sets the clock, and the Bluetooth symbol on the timer goes **solid**.

> Only one device can be connected to the timer at a time. Close any Bluetooth app and / or forget pairing, such as the Zeus app on an older phone / OS that still worked, that is connected to the cooker before pairing the ESP32.

## Day to day

- Leave the ESP32 powered. After a power cut it starts up, fetches the time, reconnects and sets the clock by itself.  You could prove correct operation by un-powering the ESP32, manually mis-setting the clock then powering up the ESP32. The correct time should be set.
- The blue LED: fast blink = setup mode, slow blink = cooker link is down, off = connected.
- To change the Wi-Fi network: **hold BOOT button / switch on ESP32 for 5 seconds while it is **running** (the blue LED goes solid, then it restarts into setup mode). The cooker pairing is kept.
  - Holding BOOT while *powering up* does not work on an ESP32; that starts the programming mode instead.
- Serial Monitor (115200 baud, line ending "Newline") commands: `s` write the clock now, `o` test (sends a time 7 minutes ahead, then press `s` to correct it), `n` NTP resync now, `p` status, `d` delete the cooker pairing, `w` forget Wi-Fi and restart, `r` reboot.

## Settings in the sketch

Near the top of `stoves-clock-sync.ino`:

| Setting | Meaning |
|---|---|
| `AP_SSID`, `AP_PASSWORD` | Name and optional password (8+ characters) of the setup network. Empty password means open. |
| `TZ_UK` | Time zone rule. Change it for another country. |
| `NTP_HOURS` | Local hours for the NTP check (default 03:00 and 15:00). |
| `WRITE_EVERY_MS` | How often the clock is re-written over the open link (default 6 hours). |
| `USE_SECURE_CONNECTIONS` | 0 = legacy pairing (worked on the tested cooker), 1 = LE Secure Connections. |

## How it works

See [PROTOCOL.md](PROTOCOL.md). In short, the cooker's timer advertises as **"Oven"** with a custom Bluetooth service `0xCBBB`. After pairing, writing a 12-byte packet to characteristic `0xCBB1` sets the clock.

## Troubleshooting

| Symptom | What to try |
|---|---|
| The setup network does not appear | Wait 10 seconds. The LED should blink quickly. Hold BOOT for 5 seconds to reset to setup mode. |
| "Cooker not found" | The timer's Bluetooth symbol must be **flashing** (hold Menu for 2 seconds). Move the ESP32 closer. Make sure no phone is connected to the timer. |
| Pairing never completes, the timer shows no code and nothing happens | Clear all existing pairings on the timer first (**Menu and + for 5 seconds**), start pairing mode again, press **Forget pairing** on the setup page and retry. This was the key fix on the tested cooker. |
| "Connect failed" or Bluetooth error `0x3e` | The timer can get stuck after a request times out. Wait a couple of minutes and try again. If it persists, switch the cooker off at its isolator for a minute. |
| Clock write times out (error 13) | The link is not paired, so the timer ignores the write. Pair again. |
| Compile errors about NimBLE | You probably have NimBLE-Arduino 3.x. Install a 2.3.x version. |
| Clock is an hour out | Check `TZ_UK` and that the 03:00 or 15:00 NTP sync is completing (Serial Monitor, `p`). |

## Known limitations

- The ESP32 must stay powered. Long-term behaviour of a permanently open connection is still being observed.
- Only the clock is set. The timer's other functions (cooking timers, delay start) are not implemented.
- Tested on one cooker. Other models are untested.
- The setup network is open by default, so your Wi-Fi password is sent unencrypted over it during setup (short range, a few minutes). Set `AP_PASSWORD` to protect it.

## Does it work on your cooker?

Please open an **Issue** using the "Compatibility report" template and say which cooker, timer and ESP32 board you used and what happened. Failures are just as useful as successes.

## Safety and disclaimer

This software is provided **as is, without warranty of any kind**. It is an unofficial hobby project. Do not test it while a cooking timer is running, and do not rely on it for anything safety-related. The author is not responsible for any damage to your appliance or anything else. Writing unexpected data to an appliance's Bluetooth interface always carries some risk.

## Licence

[MIT](LICENSE).
