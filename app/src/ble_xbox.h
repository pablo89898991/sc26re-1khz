/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The Xbox pad over Bluetooth (v51.20): an Xbox Wireless Controller, model 1914, as it shows
 * itself over Bluetooth LE. Windows binds its xinputhid driver to it by VID / PID, so the game
 * sees a plain Xbox pad next to the Steam Controller, as over USB and the Puck.
 */
#ifndef BLE_XBOX_H
#define BLE_XBOX_H

#include <stddef.h>
#include <stdint.h>

#define BLE_XBOX_VID 0x045EU
#define BLE_XBOX_PID 0x0B13U
#define BLE_XBOX_VER 0x0509U
#define BLE_XBOX_IN_ID 0x01U   /* input report: sticks, triggers, hat, buttons (16 B) */
#define BLE_XBOX_OUT_ID 0x03U  /* output report: rumble (8 B) */
#define BLE_XBOX_IN_SIZE 16U
#define BLE_XBOX_OUT_SIZE 8U

extern const uint8_t ble_xbox_report_map[];
extern const size_t ble_xbox_report_map_size;

/* the USB Xbox 360 report (20 B, xinput.c) as the Bluetooth input report */
void ble_xbox_from_xinput(const uint8_t x360[20], uint8_t out[BLE_XBOX_IN_SIZE]);
/* the output report: the game's rumble, big and small motor 0..255 */
void ble_xbox_rumble(const uint8_t out[BLE_XBOX_OUT_SIZE], uint8_t *big, uint8_t *small);

#endif
