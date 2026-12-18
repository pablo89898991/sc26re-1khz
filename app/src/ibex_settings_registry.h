/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdl/controller_constants.h"

#define IBEX_SETTING_SDL_COUNT SETTING_COUNT
#define IBEX_SETTING_COUNT (IBEX_SETTING_SDL_COUNT + 5) /* 87 entries, as Valve 6B19C043 */

enum ibex_setting_id
{
	IBEX_SETTING_OLYMPUS_CLICK_PRESS = SETTING_TRACKPAD_OUTER_SPIN_VEL,
	IBEX_SETTING_OLYMPUS_CLICK_RELEASE = SETTING_TRACKPAD_OUTER_SPIN_RADIUS,
	IBEX_SETTING_IMU_MODE = SETTING_IMU_MODE,
	IBEX_SETTING_TRACKPAD_NOISE_THRESHOLD = SETTING_TRACKPAD_NOISE_THRESHOLD,
	IBEX_SETTING_OLYMPUS_GRIP_TOUCH_PERCENT = SETTING_TRACKPAD_RELATIVE_MODE_MAX_VEL,
	IBEX_SETTING_OLYMPUS_GRIP_RELEASE_PERCENT = SETTING_TRACKPAD_RELATIVE_MODE_INVERT_Y,
	IBEX_SETTING_LEFT_TRACKPAD_CLICK_PRESSURE = SETTING_LEFT_TRACKPAD_CLICK_PRESSURE,
	IBEX_SETTING_RIGHT_TRACKPAD_CLICK_PRESSURE = SETTING_RIGHT_TRACKPAD_CLICK_PRESSURE,
	IBEX_SETTING_TIMP_TOUCH_THRESHOLD_ON = SETTING_TIMP_TOUCH_THRESHOLD_ON,
	IBEX_SETTING_TIMP_TOUCH_THRESHOLD_OFF = SETTING_TIMP_TOUCH_THRESHOLD_OFF,
	IBEX_SETTING_OLYMPUS_CLICK_SUPPRESS_MASK = IBEX_SETTING_SDL_COUNT,
	IBEX_SETTING_UNKNOWN_83 = 83,
	IBEX_SETTING_IMU_USE_BIAS = 84,
	IBEX_SETTING_IMU_GYRO_THRESHOLD = 85,
	IBEX_SETTING_UNKNOWN_86 = 86, /* new in OFW 6AE90BC5 */
};

enum ibex_setting_kind
{
	IBEX_SETTING_CURRENT,
	IBEX_SETTING_DEFAULT,
	IBEX_SETTING_MIN,
	IBEX_SETTING_MAX,
};

typedef void (*ibex_setting_changed_cb_t)(uint8_t id, int16_t value);

void ibex_settings_registry_init(void);
void ibex_settings_registry_reset_defaults(void);

/* the values (ibex_settings_registry.c) and, per id, whether an sc26re setting may override it
 * (sc26re_cfg.c): ibex_setting_get is read thousands of times a second by the report loop, the
 * IMU and the trackpad threads, so it is inline (v51.22) */
extern int16_t ibex_setting_values[];
extern const int8_t sc26re_cfg_registry_map[]; /* registry id -> sc26re entry + 1, 0 = none */
bool sc26re_cfg_registry_override(uint8_t registry_id, int16_t *value);

static inline bool ibex_setting_get(uint8_t id, int16_t *value)
{
	if(id >= IBEX_SETTING_COUNT)
	{
		return false;
	}
	/* one aligned int16_t: a single load, no lock needed (writes take the registry's mutex) */
	*value = ((volatile const int16_t *)ibex_setting_values)[id];
	if(sc26re_cfg_registry_map[id] != 0)
	{
		(void)sc26re_cfg_registry_override(id, value);
	}
	return true;
}
bool ibex_setting_get_meta(uint8_t id, enum ibex_setting_kind kind, int16_t *value);
const char *ibex_setting_name(uint8_t id);
const char *ibex_setting_name_source(uint8_t id);
const char *ibex_setting_persist_path(uint8_t id);
int ibex_setting_set(uint8_t id, int16_t value);
int ibex_settings_register_callback(ibex_setting_changed_cb_t callback);
/* value as Steam set it, ignoring report meter overrides */
bool ibex_setting_get_raw(uint8_t id, int16_t *value);
/* re-run the change callbacks for id with its effective value */
void ibex_settings_notify(uint8_t id);
int ibex_settings_register_set_callback(ibex_setting_changed_cb_t callback);

bool ibex_settings_feature_response(const uint8_t *request, size_t request_len, uint8_t *response,
                                    size_t response_capacity, size_t *response_len);
bool ibex_settings_feature_write(const uint8_t *request, size_t request_len);
