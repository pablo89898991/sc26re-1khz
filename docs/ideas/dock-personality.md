# Feature request: dock personality (charge-only on third-party cradles)

Filed as a PR because the repo has issues disabled — please feel free to convert/close once tracked elsewhere.

## Situation

My controller lives on a third-party charging cradle overnight, powered from a bus-powered USB hub / charging strip whose chip answers the USB data lines. Sequence every night:

1. Charger chip wakes the "off" controller (wake source = charge chip, indistinguishable by design).
2. `charge_mode_run_if_needed()` takes the USB path → `wait_for_usb_or_steam()`.
3. The hub's data-line activity → `transport_usb_configured()` → normal boot.
4. Player LED white, all night.

This is the ported OFW "continue wireless (USB/PUCK)" semantics working as designed (retained magic `0xd5cee019 @ 0x2001ffd4`, docs/1KHZ.md): a reboot while the radio was the active link goes straight back to wireless on a cradle — and "if a PC enumerates USB the controller still switches to USB" is exactly what a charging hub accidentally triggers. The "woken on the Puck, untouched → restart into charge-only" rescue requires a Puck interface frame within 1000 ms, which third-party cradles/hubs never provide.

## Ask

A persistent personality setting (Report Meter card + settings-registry entry):

**On a powered cradle: `continue wireless` (current, OFW parity) / `charge only` (never boot)**

In charge-only mode, when the boot source is contact/charger and Steam is not held, prefer the existing `power_take_charge_only` path over `wait_for_usb_or_steam()` — reusing the existing LED sequence (amber breathe → 10 s steady at full → off). A Steam press while on the cradle could still arm the continue-wireless magic for one session, keeping OFW parity as the default rather than a lock-in.

Side question while here: the "not yet known" settings-registry **entry 86** (default 0, range 0..1, from Valve 6AE90BC5) — could it be exactly this kind of dock/charging personality switch? I kept getting amber-when-full behaviour on older firmware and white-boot after the late-November updates, so a Valve-side default flip around then would match.

## Hardware

sc26re v51.18, controller hw_id 0x48, official Puck (patched poll), third-party cradle on a powered hub port with no PC host running. Happy to test TEST_ONLY builds and verify via the `sc26re/dock` boot-trace bytes on real hardware.
