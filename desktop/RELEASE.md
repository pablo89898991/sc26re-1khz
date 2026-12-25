## SC26RE-1kHz Companion 1.7.3 for Windows and Linux

Special thanks to **Rhyn0_Rang3r**, our Discord tester, for making the Linux version and for testing, and to **Wolv** for all the testing behind a Brook Wingman on the Switch.

**New in 1.7.3: the pages as in firmware v51.25**
- **Stock haptics** (Stock settings): Steam's and games' haptics and rumble exactly as Valve's firmware plays them. STOCK CONTROLLER MODE includes it (needs firmware v51.25).
- **Even movement (trackball)** (Controller settings, Trackpads): the switch for the firmware's fix of Steam's trackball.
- **Touch sensitivity on the cable** (Controller settings, Trackpads) and **Breathing LED on USB** (Power and LED): the switches for two new firmware settings.
- **Report Meter:** "keep settings" is off by default when flashing.

**From 1.7.2: the pages as in firmware v51.23**
- **Finger haptics** in every remapper trackpad mode except "to Steam": off, weak, medium (default) or strong for each trackpad and profile. Steam layouts bring their trackpad haptic intensity along (needs firmware v51.23).
- **On a charger while off** (Controller settings, Power and LED): 1 = a charger only charges an "off" controller until Steam is pressed, for charging stands on a USB hub (needs firmware v51.23).
- **Firmware Patcher** (Valve's own firmware): "USB 1000 Hz only" keeps Valve's report thread priority 8, by zofrea1.
- **How it works** tab: sections on both. The firmware test page checks them too.
- The app comes in the firmware release from now on, and its update check looks there too.

**From 1.7.1: remapper fixes (no new firmware needed)**
- **Gyro & gyro mouse → Save now always stores.** It skipped every value that was the same as what the page had read from the controller. A value that was only applied (Apply, or set in an earlier connection) was then never stored, and it was gone after the next power-off. Gyro mouse settings set on the cable came back to the old ones after switching to the Puck.
- **360° calibration:** it no longer says only "saved" when other gyro changes are still only applied (it tells you to press Save). In the Profile scope it no longer copies the profile's values into the global settings.
- **Full calibration and Reset gyro calibration:** the Gyro tab shows the new dead bands afterwards, so a Save does not put the old ones back.
- **Gyro curve:** Apply says that the curve is stored at once.
- **Controller settings:** if the power-on chime cannot be written, the page says so instead of "saved".
- **Trackpad 3 × 3 grid:** a grid with the default lines showed them all in the centre (the controller uses thirds); the lines can no longer cross, so no column or row is left without a zone.
- **Mode shift on a stick or trackpad:** switching it on copies the whole mode, its scale, edge spin, radial slices, mouse region and flick haptics included (they started at their defaults).
- **Reload / Connect** with unsaved profile changes asks before loading the controller's profiles over them; kept, they are saved with their curves and accelerometer settings too.
- **Calibration tab:** after a full calibration or a gyro reset the Gyro tab shows the new dead bands.
- **Gyro tab, values the controller changed itself:** Save and Apply write only the boxes you changed. A 360° calibration with the controller's buttons, or one on the Calibration tab, is no longer undone by a later Save with the old counts per 360°.
- **Profile scope on the Gyro tab:** a read (after a calibration, or Set gyro as joystick) no longer puts the global values in the boxes while the profile's own are shown.
- **Clear profile, a preset and a Steam Input import** switch the profile's custom stick curves and accelerometer off too. The old curve stayed on for the new profile.
- **Copy this profile to** copies its custom curves and accelerometer settings too.
- **Clear input** also clears the input's timing and haptics when / where.
- **Xbox pad warning** also sees Xbox actions on gyro tilt, stick and D-pad diagonals.
- **Profile names with Polish (or other non-English) letters** are cut at a whole letter: a name filling all 13 bytes no longer ends in “�” (also for Steam Input imports), and the name box shows at once what fits.
- **Saving and loading profiles one at a time:** Save to controller clicked again, Reload or a Steam Input import during a save waits for it to finish (two uploads went to the controller at once, mixed).
- **Profile scope on the Gyro tab:** a profile without gyro settings of its own shows the global ones, not the previous profile's own (ticking “its own gyro settings” copies what is shown).
- **Gyro tab and Controller settings:** Apply and Save say “applying…” / “saving…” while they run (a few seconds over the Puck or Bluetooth).
- **Chord:** the list no longer offers LT / RT soft pull. The firmware takes only buttons as a chord, so a binding chorded with a soft pull never fired (a mode shift by soft pull works as before). A profile that has one shows it marked, to pick a button instead.
- **Cycle bindings** show every set in the list (A → B → C), not just the first one, and no more “hold” / “turbo” labels that do not apply with cycle.
- **Macro steps and accelerometer gestures** no longer offer the wheel, profile switches or starting a macro: the firmware holds their actions for a time and those fire only on a press, so they did nothing there. One a profile already has is shown, marked.
- **Dead zones shown as the firmware uses them:** a stick as a D-pad, its radial menu and Single button count at least 5 %, a trackpad radial menu's centre at least 20 % (a stick radial menu with 0 showed 30 %).
- **How it works:** the remapper works over Bluetooth too.

**From 1.7.0: gyro mouse densify and the remapper as in firmware v51.22**
- **Gyro mouse densify** (tray icon → Gyro mouse densify: Off, 1000, 2000 (recommended) or 4000 per second): while the app runs, the gyro mouse movement comes to the app instead of a mouse report, and the app moves the cursor in smaller steps at a steady rate. The total movement stays the same. It works over USB, the Puck and Bluetooth, for the remapper's gyro mouse and the Steam + View one; when the app is closed the controller sends mouse reports again (needs firmware v51.22).
- For a problem report, start the app with the environment variable `SC26RE_DENSIFY_DIAG=1`: it writes `sc26re-densify-diag.txt` to Downloads and shows the densify counters in the tray tooltip.
- Remapper: a new **Stock settings** tab. **STOCK CONTROLLER MODE** and single switches make the sticks, triggers, trackpads, grip sensors, stick touch, trackpad click and IMU work exactly as in Valve's firmware; there is also an optional **Stock report rate** (250/s). Stock IMU moved here from the Gyro tab (needs firmware v51.22).
- **How it works** tab: new sections on the Stock settings and the gyro mouse densify.
- Firmware test page: its rate checks over Bluetooth and the Puck follow what those links carry.

**From 1.6.2: the two sets of gyro dead bands explained, and copied with one button**
- Gyro page: the **Dead bands** under Gyro calibration now say they act only on the gyro Steam Input and games read, and the **Mouse dead bands** (Advanced) that they act only on the firmware's gyro mouse / joystick.
- **Copy to mouse dead bands** and **Copy to gyro dead bands** copy the values and soft / hard from one set to the other (then Apply or Save).
- **How it works** tab: a new paragraph on the two sets under Gyro. No new firmware needed.

**From 1.6.1: the remapper as in firmware v51.21**
- **How it works** tab: a new section **Gyro mouse over the Puck**, on how the gyro mouse and the pad share the Puck (the pad fills the gaps between mouse reports, up to 250 a second; needs firmware v51.21).

**From 1.6.0: SC2 Overlay is now SC26RE-1kHz Companion**
- **New name:** the app, its tray icon, notifications, windows and downloads are called **SC26RE-1kHz Companion**. It is the same app: your settings, overlay layout and remapper settings stay (the app keeps its old settings folder). Older versions see this release in their update check.
- Windows: download `SC26RE-1kHz-Companion.exe`; if "Start with Windows" was on, switch it off in the old `SC2-Overlay.exe` first, then delete the old file and switch it on in the new app.
- Linux: the `.deb` replaces the old package; the command stays `sc2-overlay` (hotkeys and start at login keep working).

**Also from 1.6.0: remapper texts for the Xbox pad on every link**
- **Steam Input import, triggers and the Xbox stick:** the texts now say that Xbox outputs go to the Xbox pad over the USB cable, a Puck with the XInput option and Bluetooth with the Xbox pad paired (they said USB only), and to the Steam pad where there is none.
- **Bluetooth pairing chords:** the How it works tab and the Pair Xbox pad button say to keep holding about 3 s, to the second chime, to pair (letting go at the first chime only connects).

**From 1.5.9: the remapper as in firmware v51.20**
- **Xbox pad over Bluetooth:** Pad output lists Bluetooth; a **Pair Xbox pad** button (over Bluetooth) opens the pairing of the slot's Xbox pad, "Xbox Wireless Controller" (needs firmware v51.20); the Output box says whether it runs, and the warnings know Bluetooth (a Pad output change works there at once).
- **How it works** tab: every button combination at power-on (Xbox pad pairing with X + RB / LB included) and new sections **Bluetooth** and **Factory reset**.

**From 1.5.8: the remapper as in firmware v51.19**
- **Xbox 360 pad over the Puck:** the remapper's Pad output also feeds an Xbox 360 pad on a Puck flashed with the patcher's XInput option (needs firmware v51.19); the Pad output setting and the Puck line say whether the Puck's Xbox pad is running.

**From 1.5.7: the remapper and the 3D controller as in firmware v51.18**
- **Exclusive diagonals** (D-pad, sticks, trackpads in 8-way): diagonals with bindings of their own that press neither direction, a delay (up to 255 ms) and, for sticks and trackpads, the diagonal width with a live dial of the zones. On the 3D controller: the diagonal bindings at their angles and a dial of the zones.
- **Haptics for every mode and binding:** a binding chooses when (pressed, let go, both) and where (trackpads, grips, everywhere) its haptics play and a level for the long and the double press; every stick, trackpad, trigger, D-pad and gyro mode has haptics of its own (needs firmware v51.18).
- **Bindings between the lines on the 3D controller:** radial menu slices, 3 × 3 grid cells and diagonals each in the middle of their own field; the trackpad grid and labels follow the pad's slant.

**From 1.5.6: adapters and firmware v51.17**
- **Stock IMU (as Valve's firmware)** on the "Gyro on from power-on" card (report meter and remapper): for adapters such as the Brook Wingman, the motion sensor runs as Valve's firmware runs it from the next power-on (needs firmware v51.17; the gyro mouse does not work in this mode).
- "Gyro on from power-on" also stores the gyro settings Steam uses (still threshold 0).
- Report meter: the status says **Bluetooth** for a Bluetooth connection, and the Puck radio line no longer shows over Bluetooth.

**From 1.5.5: bindings on the 3D controller, ratchet, remapper as in firmware v51.16**
- **Bindings on the 3D controller:** every button, trigger, stick and trackpad shows what it does in the remapper's active profile right now (mode shift and action layer included): several actions one under the other with a small word for their kind (hold, 2×, toggle, turbo…), D-pad directions where they are, radial slices at their angles, the stick / pad click in the centre, the outer / inner ring as a circle with arrows, soft / full trigger pulls, gyro tilt around the controller. Unbound inputs and the remapper off: the Steam button's name. Settings: on / off, text size, colour.
- **Ratchet:** the 3D controller turns only while the gyro is active (the gyro mouse, said by the controller with firmware v51.16 or worked out from its settings, or a button you pick for Steam Input) and is back at the default position at once when it stops.
- **Back to the default position** when the controller rests, **tilt from the accelerometer** (on by default), a **see-through body** opacity slider.
- Every setting slider has a box to type the value in; the settings are grouped and show only what applies.
- Remapper: the header follows Steam + Menu / Steam + View done on the controller; **live curve previews** for the gyro mouse, the gyro joystick and the sticks; stick and trigger curves down to 0.01; "Put in profile" no longer ticks the profile's own gyro settings by itself; "measure the game" is on the gyro tab.

**From 1.5.4: the remapper as in firmware v51.10**
- **Profile saves over the Puck are checked**: a lost piece is sent again until the controller has the profile exactly (before, it could keep a profile mixed with the old one).
- The Gyro mouse switch, stick touch thresholds and the boot chime level are checked too.
- The 3D controller window and the remapper no longer take each other's replies from the controller.
- Report meter: "Hard reset" says that it deletes the remapper profiles too, and asks you to back up first.

**From 1.5.3**
- **Fixed: gyro and controller settings could be lost over the Puck.** Saving a page of settings wrote each one to the controller's flash; while it writes, a setting arriving from the Puck could be dropped, and the page still said "saved" (for example the gyro sample rate stayed at 2000 Hz after a restart). Now each setting is read back and sent again if it did not arrive, and Save writes only what you changed, so it is also much faster.

**From 1.5.2**
- **A click beside an editor closes it like Done**: choose a binding, click on the dimmed remapper behind it and the choice is kept (send it with Save to controller, as before).

**From 1.5.1: the remapper as in firmware v51.9**
- **Laid out like Steam Input's controller page**: bumper, trigger, back buttons and View / Menu, grip, trackpad (with its Click and Touch) down the sides; left stick (with L3 click and stick touch), d-pad, gyro and accelerometer, right stick, face buttons along the bottom. Steam's names in brackets: LB (L1), View (Select), Menu (Start)…
- **Accelerometer "With the gyro"**: always works, off while the gyro aims, or off while it aims but working with activation "always" (needs firmware v51.9).
- **Keep controller on**: while the remapper is connected, the controller does not switch itself off.

**From 1.5**
- **Steam Input layouts straight from Steam.** In the remapper, paste a community layout's link (in Steam: right-click the layout → copy the link, `steam://controllerconfig/…`) or its number next to *Import Steam Input*. **Load from Steam** opens the import into your profiles, **Save .vdf** saves the layout as a file. Steam doesn't let a web page ask for the file, so the app does it: in the remapper opened from the tray icon, and in the remapper in your browser while the app is running (Chrome may ask once to allow access to devices on your local network). The app only fetches Steam controller layouts, only from Steam's own file server, and only for this project's pages.

**From 1.4**
- **Smoother 3D controller next to a game.** The 3D controller now has its own small window, apart from the full-screen layer for the radial and touch menus, so the game and the overlay no longer fight over a full-screen redraw.
- **Runs on the fast graphics card.** On laptops with two GPUs the app now uses the fast one. You can switch it off in the tray: *Use the fast graphics card* (the app restarts).

**From 1.3**
- **Battery in the tray.** Hover the tray icon: the controller's battery level, whether it is charging, voltage and temperature. The same line is at the top of the tray menu, and a notification comes once when the battery drops to 15 % while not charging. Needs firmware **v51.4** or newer (the first one that reports the battery); with older firmware the line is simply not there.
- **Lighter 3D controller.** It is drawn only when something changes (a still controller costs about one frame a second instead of the screen's full rate), with a smaller canvas, and the full-screen menu layer is left alone while nothing is on it.
- **Quality setting** (Remapper and overlay settings → Window → Quality): *light* turns edge smoothing off and draws at the window's own resolution, about half the GPU work. Pick it if the overlay stutters next to a game.

**From 1.2: update notifications.** At start and every 6 hours the app checks this project's releases and tells you when a new **SC26RE-1kHz Companion** or a new **firmware** is out (tray → *Updates*). Nothing is downloaded or installed by itself.

Firmware for this app: **[sc26re v51.20](https://github.com/pablo89898991/sc26re-1khz/releases/tag/v51.20)**.

A small Windows and Linux app for the **sc26re** firmware (Steam Controller 2026, v51.8 recommended):

- **See-through overlay over your game:** radial menus and touch menus (3 × 3 grids) with the name of each slice and the chosen one lit, the profile's name when it changes, and the 3D controller. It is always on top, and your clicks go through to the game.
- **Arrange it on screen:** Ctrl+Shift+F10 (or the tray icon) shows sample menus and the 3D controller's area. Drag them where you want them, use the mouse wheel to resize, and press Esc when done. Ctrl+Shift+F9 shows / hides the overlay.
- **Every tool inside, offline:** the remapper (its Overlay tab sets the overlay up live), the report meter with the flasher, the 3D overlay page, the Puck patcher. No browser and no internet needed.
- Tray menu: screen choice, start with Windows, update check, quit.

**Use:** download `SC26RE-1kHz-Companion.exe` and run it (no install). Windows SmartScreen may warn because the app is not signed: *More info → Run anyway*.

**Limits:** shows over games in a window or borderless full screen, not over exclusive full screen (Windows does not allow it). The on-screen menus need sc26re v51.

## Linux

The Linux version was made by **Rhyn0_Rang3r**. Thank you!

- **Ubuntu / Debian:** `SC26RE-1kHz-Companion-1.6.0.deb`. Install it with `sudo apt install ./SC26RE-1kHz-Companion-1.6.0.deb`, then unplug and replug the controller once. The package also installs the controller access rules (udev).
- **Other distributions:** `SC26RE-1kHz-Companion-1.6.0.AppImage`. Make it executable and run it. On Ubuntu 24.04+ it may need `--no-sandbox`.
- **Wayland:** global hotkeys don't reach apps, so bind these commands to keys (the installer script does it for GNOME): `sc2-overlay --arrange`, `sc2-overlay --toggle`, `sc2-overlay --recenter`, `sc2-overlay --settings`.
- **Arranging:** leave with the blue **Done arranging** button or a right-click.
- **Building from source:** use `install-linux.sh` in the repository. Details are in `desktop/LINUX.md`.
