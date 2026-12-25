# sc26re 1 kHz

> Custom firmware for the Steam Controller (2026) with 1 kHz reports, a 1 kHz gyro and a remapper that runs inside the controller, plus browser tools and a desktop Companion app (Windows, Linux).

This is a fork of [mwdmwd/sc26re](https://github.com/mwdmwd/sc26re), the open-source reimplementation of the controller's firmware. It is unofficial and is not affiliated with, endorsed by, or supported by Valve Corporation. This repository does not contain Valve firmware images.

**[Download the latest firmware and Companion app](https://github.com/pablo89898991/sc26re-1khz/releases/latest)** · **[Tools in the browser](https://pablo89898991.github.io/sc26re-1khz/)**

## What this fork adds

**Faster reports**
- **About 1000 reports per second over USB**, against 250 with the original firmware.
- **Up to about 1000 per second over the Puck** from the controller. The official Puck firmware caps the link at about 240; the [Firmware Patcher](https://pablo89898991.github.io/sc26re-1khz/patcher.html) patches it to about 810–840 per second with the gyro on and about 990 with it off.
- **Full rate while the gyro mouse moves** (v51.22+): about 1000 reports per second over the Puck and about 340 over Bluetooth (about 450 with the Companion's densify), where earlier versions dropped to about 200–400. **Bluetooth** carries about 540 pad reports a second.
- **Gyro mouse and pad together over the Puck:** the gyro mouse goes first at its Mouse rate (up to 500), and the pad state fills the gaps, up to 250 times a second, without the Puck dropping a mouse report (v51.21+).
- **Gyro at 1000 Hz** (accelerometer 500 Hz), with fresh motion data in almost every report.
- **Trackpads polled every 1 ms** instead of every 4 ms (about 300 frames per second while touched, up from 250).
- **Even trackpad movement** (v51.25+): Steam gets the finger's movement spread evenly over the 1000 reports per second, so its trackball keeps the right speed when you let go. Costs about 4 ms on trackpad movement in Steam only; it can be switched off.
- **Trackpad touch sensitivity on the cable** (v51.25+): five levels; the default, 3, felt closest to a controller on Valve's firmware.
- **Breathing green LED while charging on USB** (v51.25+), as Valve's; it can be switched off.

**A remapper inside the controller**
- Four profiles stored in the controller. Every input can become keyboard keys, mouse buttons and movement, or Steam / Xbox pad buttons: back buttons, stick touch, grip touch, trackpads, triggers (soft and full pull), the gyro and the accelerometer.
- It works **without Steam** and on any computer. Switch profiles on the controller with Steam + D-pad.
- **Xbox pad (XInput)** for games that read it, with rumble back to the controller: over the USB cable, over the Puck once the Puck is patched with the [Firmware Patcher](https://pablo89898991.github.io/sc26re-1khz/patcher.html)'s XInput option, and **over Bluetooth** as a second device, "Xbox Wireless Controller", next to the Steam pad (v51.20+). Windows' own Xbox drivers take it. **Pad output** chooses Steam Controller only, Xbox only, or Steam + Xbox (both pads; the Xbox pad gets only the "Xbox …" actions you bind).
- Button modes (hold, double tap, turbo, toggle), shifts, layers, macros, response curves for the sticks and the gyro.
- **Trackpad haptics as in Steam Input** (v51.23+): in every remapper trackpad mode the finger gets ticks as it moves, a stronger one at the edge of the pad and one when it leaves the centre dead zone. Off / weak / medium / strong per trackpad and profile, medium by default.
- **Charge only on a stand** (v51.23+; with a Puck use v51.24 or newer): for charging stands on a USB hub that answers like a PC and so keeps the controller switched on. Set **On a charger while off** to 1 and a charger only charges it until you press Steam. Off by default.
- **Gyro mouse / joystick**: activation by a button or by touching a stick, real-world sensitivity with a 360° calibration, flick stick.
- **Two sets of gyro dead bands**: the ones under Gyro calibration (set by the full calibration) act only on the gyro Steam Input and games read; the Mouse dead bands (Advanced) act only on the firmware's gyro mouse / joystick. The remapper copies one set to the other with one button.
- **Accelerometer**: tilt as a stick or as buttons, and motion gestures (jabs, jolts, shake).
- **Stock settings**: any part of the controller (sticks, triggers, trackpads, grip sensors, stick touch, trackpad click, Steam's haptics (v51.25+), IMU), or all at once with **STOCK CONTROLLER MODE**, works exactly as in Valve's firmware, checked against Valve's code in an ARM emulator; the remapper and 1 kHz stay available. An optional **Stock report rate** gives Valve's 250 reports/s.
- **Gyro mouse densify** in the Companion app (Windows, Linux): the cursor moves in smaller steps at up to 4000 per second while the gyro mouse is on. Works over USB, the Puck and Bluetooth. For a problem report, start the Companion with the environment variable `SC26RE_DENSIFY_DIAG=1`: it writes `sc26re-densify-diag.txt` to Downloads.
- **Steam Input layouts**: import a `.vdf` file or a community layout straight from its `steam://controllerconfig/...` link, and export your profiles back to Steam Input.

![The remapper with a Steam Input layout imported](docs/img/remapper.png)

<table><tr>
<td width="50%"><img src="docs/img/remapper_gyro.png" alt="Gyro and gyro mouse settings"><br><sub>Gyro and gyro mouse settings</sub></td>
<td width="50%"><img src="docs/img/remapper_accel.png" alt="Accelerometer: tilt and motion gestures"><br><sub>Accelerometer: tilt and motion gestures</sub></td>
</tr></table>

## On the controller

| Combination | What it does |
|---|---|
| **Steam + D-pad** ↑ → ↓ ← | profile 1–4 |
| **Steam + Menu** | remapper on / off |
| **Steam + View** | gyro mouse on / off |
| **Steam + A** | 360° calibration (gyro mouse, flick stick) |
| **Steam + X** (3 s) | gyro calibration |
| **Steam + Y**, or **Steam** alone 7 s | power off |

While Steam is held these buttons never reach the game. At power-on, hold the buttons and press **Steam**:

| At power-on | What it does |
|---|---|
| **RB + A** | Puck mode |
| **B + RB** / **B + LB** | Bluetooth on the right / left slot: let go at the first chime to connect; keep holding about 3 s, to the second chime, to pair the Steam pad (LED double-flashes blue) |
| **X + RB** / **X + LB** | Bluetooth on the right / left slot: let go at the first chime to connect; keep holding about 3 s, to the second chime, to pair that slot's Xbox pad, "Xbox Wireless Controller" (LED double-flashes green, 60 s; v51.20+) |
| **Menu + View + LB + RB** (about 3 s) | factory reset: profiles, settings, calibrations, Puck and every Bluetooth pairing |

**Bluetooth** keeps two slots (two computers). Pair the Steam pad first; with Pad output set to an Xbox mode, pair the slot's Xbox pad once (the chord above or **Pair Xbox pad** in the [Remapper](https://pablo89898991.github.io/sc26re-1khz/remap.html)). Pairing it sets Pad output to Steam + Xbox if it was Steam Controller only. From then on it connects together with the Steam pad. Pairing a computer that is already on the other slot moves it to the new slot. Every feature is explained in the Remapper's **How it works** tab.

## Download and flash

1. Download **`SC26RE_1k.fw`** from the [latest release](https://github.com/pablo89898991/sc26re-1khz/releases/latest). Every release lists what changed.
2. Press **Export** for each profile in the [Remapper](https://pablo89898991.github.io/sc26re-1khz/remap.html). Then open the [Report Meter](https://pablo89898991.github.io/sc26re-1khz/meter.html) in Chrome or Edge, close Steam, connect the controller with a USB cable, leave **keep settings** unticked and flash the file with its flasher. Afterwards import your profiles again and pair the Puck and Bluetooth hosts again; the release notes list every step.
3. Other flashers, such as the [Ibex Web Utilities](https://opensteamcontroller.github.io/Ibex-Web-Utilities/), erase the custom firmware's storage: settings, calibrations, pairings and remapper profiles. Before using one, press **Export** for each profile in the [Remapper](https://pablo89898991.github.io/sc26re-1khz/remap.html) and **Import** them afterwards. The Ibex Web Utilities also flash Valve's original firmware if you want to go back.

If the controller does not start, put it in Valve's bootloader by hand: hold **View + Menu + A**, then press **Steam** to power it on, and flash again.

> [!CAUTION]
> This is experimental firmware. Flashing can break your controller, temporarily or permanently. Use it at your own risk; there is no warranty of any kind. Do not flash it if you cannot afford to lose this controller.

## Tools

All the tools run in Chrome or Edge (WebHID) and open offline once you have visited them:

- **[Remapper](https://pablo89898991.github.io/sc26re-1khz/remap.html)**: profiles, bindings, gyro mouse and accelerometer settings, Pad output and Xbox pad pairing, calibrations and controller settings, Stock settings (as Valve's firmware), laid out like Steam Input's controller page. Its **How it works** tab explains every feature and button combination.
- **[Report Meter](https://pablo89898991.github.io/sc26re-1khz/meter.html)**: report rate, jitter and fresh gyro samples, calibration, the firmware flasher and a hard reset to factory settings.
- **[3D Overlay](https://pablo89898991.github.io/sc26re-1khz/overlay.html)**: a 3D controller that follows your hands, for recordings and streams (capture it in OBS with a chroma key).

  <img src="docs/img/overlay.png" alt="The 3D overlay: the right trackpad touched, A pressed" width="560">
- **[Firmware Patcher](https://pablo89898991.github.io/sc26re-1khz/patcher.html)**: patches Valve's controller and Puck firmware in the browser (USB 1 kHz, 1 kHz gyro, faster Puck polling, an Xbox 360 pad on the Puck).

**[SC26RE-1kHz Companion](https://github.com/pablo89898991/sc26re-1khz/releases/latest)** is the desktop app for **Windows and Linux** (in the files of every firmware release; a new Companion without new firmware gets [a release of its own](https://github.com/pablo89898991/sc26re-1khz/releases?q=overlay)): the 3D overlay next to your game, every tool above in its tray icon (no browser or internet needed), the controller's battery, Steam layout downloads, the **gyro mouse densify** (smoother cursor at up to 4000 steps a second, over USB, the Puck and Bluetooth), and a notice when new firmware is out.

## Building

```sh
make app-ibex
```

The firmware is a [Zephyr](https://zephyrproject.org/) application in [`app/`](app/) (upstream Zephyr with its free Bluetooth controller, no Nordic binary libraries). The web tools are plain pages in [`web/`](web/), the desktop app is in [`desktop/`](desktop/), and the simulator and tests of the remapper are in [`tools/sim/`](tools/sim/). Measurements and the changes against upstream are in [`docs/1KHZ.md`](docs/1KHZ.md). Read [`app/README.md`](app/README.md) before changing anything about flash layout or storage.

## Thanks

- **[mwdmwd](https://github.com/mwdmwd)** and the contributors of [sc26re](https://github.com/mwdmwd/sc26re), which this firmware is built on.
- **Rhyn0_Rang3r**, our Discord tester, for testing the releases and for the Linux version of SC26RE-1kHz Companion.
- **Wolv**, for all the testing behind a Brook Wingman on the Switch.
- Everyone on the project's Discord who tested builds and reported bugs.

## License

This program is free software: you can redistribute it and/or modify it under the terms of the GNU Affero General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See [LICENSE](LICENSE) and https://www.gnu.org/licenses/.

Files under [app/src/sdl/](app/src/sdl/) are derived from SDL and retain SDL's zlib-style license; see [app/src/sdl/LICENSE.txt](app/src/sdl/LICENSE.txt).
