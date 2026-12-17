/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "controller.h"

int analog_init(void);
int analog_puck_pilot_present(bool *present);
int analog_battery_voltage_samples_mv(uint16_t *samples, size_t sample_count);
int analog_read_report(struct controller_report *report);

/* OFW 6AE90BC5 ID_CALIBRATE_ANALOG_TRIGGERS (0xC0) step calibration:
 * 0 = cancel, 1 = start (triggers released), 2 = triggers fully pressed, 3 = save. */
int analog_trigger_step_cal(uint8_t stage);
/* report meter: re-centre both sticks from their current resting position */
int analog_zero_sticks(void);
/* full stick calibration: "start" (hands off, then turn both sticks round), "finish" (save), "cancel" */
int analog_stick_cal(const char *op);
/* its state, 32 bytes (sc26re/stick_cal) */
void analog_stick_cal_state(uint8_t *out);
/* a trigger is pressed beyond 5 % (processed value, any trigger_mode) */
bool analog_triggers_active(void);
struct controller_report;
void analog_trigger_debug_quat(struct controller_report *report);
/* the last stick outputs (side 0 left, 1 right), as stock keeps them for the trackpads */
void analog_stick_last(int side, int16_t *x, int16_t *y);
