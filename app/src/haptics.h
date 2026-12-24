/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HAPTICS_PCM_MAX_SAMPLES 62
#define HAPTICS_PCM_STEREO_MAX_SAMPLES (HAPTICS_PCM_MAX_SAMPLES / 2)

#define HAPTICS_CHANNEL_LEFT_0 (1U << 0)
#define HAPTICS_CHANNEL_RIGHT_0 (1U << 1)
#define HAPTICS_CHANNEL_LEFT_1 (1U << 2)
#define HAPTICS_CHANNEL_RIGHT_1 (1U << 3)
#define HAPTICS_CHANNELS_PRIMARY (HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0)
#define HAPTICS_CHANNELS_ALL \
	(HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0 | HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1)

enum haptics_effect_type
{
	HAPTICS_EFFECT_STOP,
	HAPTICS_EFFECT_STOP_PCM,
	HAPTICS_EFFECT_BUTTON_PULSE,
	HAPTICS_EFFECT_TICK,
	HAPTICS_EFFECT_CLICK,
	HAPTICS_EFFECT_TONE,
	HAPTICS_EFFECT_PULSE_ONE_SHOT,
	HAPTICS_EFFECT_PULSE_CLICK,
	HAPTICS_EFFECT_PULSE_PERIODIC,
	HAPTICS_EFFECT_LFO_TONE,
	HAPTICS_EFFECT_RANDOM_LFO,
	HAPTICS_EFFECT_LOG_SWEEP,
	HAPTICS_EFFECT_PCM_CONFIG,
	HAPTICS_EFFECT_PCM_S8,
	HAPTICS_EFFECT_PCM_STEREO,
	HAPTICS_EFFECT_SCREAM,
	HAPTICS_EFFECT_MEOW,
	HAPTICS_EFFECT_STRONG_CLICK, /* sc26re "strong" feedback: the click waveform with its gain_db applied */
};

struct haptics_effect
{
	enum haptics_effect_type type;
	uint8_t channels;
	bool stock; /* played exactly as Valve's firmware does (haptics_stock.h) */
	int8_t gain_db;
	uint16_t frequency_hz;
	uint16_t end_frequency_hz;
	uint16_t duration_ms;
	uint16_t on_us;
	uint16_t off_us;
	uint16_t repeat_count;
	float lfo_frequency_hz;
	uint8_t lfo_depth;
	uint8_t invert_channels;
	uint8_t pcm_format;
	uint8_t sample_count;
	uint8_t samples[HAPTICS_PCM_MAX_SAMPLES];
};

struct haptics_debug
{
	uint8_t ready;
	uint8_t enabled;
	uint8_t last_report_id;
	uint8_t last_effect_type;
	uint8_t last_effect_channels;
	uint32_t reports_seen;
	uint32_t effects_submitted;
	uint32_t effects_disabled;
	uint32_t effects_no_channel;
	uint32_t effects_queue_busy;
	uint32_t backend_calls;
	uint32_t backend_errors;
	int last_submit_err;
	int last_backend_err;
};

struct haptics_backend_debug
{
	uint32_t play_requests;
	uint32_t play_started;
	uint32_t play_suppressed;
	uint8_t last_requested_channels;
	uint8_t last_physical_channels;
	uint8_t last_play_channels;
	uint32_t last_sample_count;
	int last_play_err;
};

int haptics_init(void);
int haptics_handle_output_report(uint8_t report_id, const uint8_t *data, size_t len);
void haptics_get_debug(struct haptics_debug *debug);
int haptics_debug_play_tick(uint8_t channels);
int haptics_debug_play_click(uint8_t channels);
int haptics_debug_play_pulse(uint8_t channels);
int haptics_debug_play_strong(uint8_t channels);
void haptics_touchpad_update(bool right, bool pressure_active, bool touch_active, int16_t x,
                             int16_t y);

int haptics_backend_init(void);
int haptics_backend_effect(const struct haptics_effect *effect);
int haptics_backend_get_debug(struct haptics_backend_debug *debug);
/* grip output: I2S starts, blocks with sound, write errors, grip starts skipped (still sounding) */
void haptics_backend_grip_counters(uint32_t out[4]);
int haptics_backend_set_master_gain_db(int16_t gain_db);
int haptics_backend_set_amplifier_mode(bool forced_on);
int haptics_backend_pulse(void);
int haptics_backend_tone(uint32_t frequency_hz, uint32_t duration_ms);

/* Route trigger-driven haptics (Steam trigger effects) to the grip actuators. */
void haptics_trigger_update(int16_t left, int16_t right);
void haptics_gyro_update(int16_t gx, int16_t gy, int16_t gz);
struct controller_report;
void haptics_debug_quat(struct controller_report *report);
#include <stddef.h>
void haptics_debug_note_feature(const uint8_t *request, size_t len);
enum haptics_system_sound
{
	HAPTICS_SOUND_POWER_ON,
	HAPTICS_SOUND_POWER_OFF,
	HAPTICS_SOUND_PAIRING,
	HAPTICS_SOUND_PAIRED,
};
int haptics_play_system_sound(enum haptics_system_sound sound);
int haptics_play_power_sound(bool on);
int haptics_play_drop_sound(void);
/* short audible beep on both grips (progress feedback) */
int haptics_play_beep(uint16_t frequency_hz, uint16_t duration_ms);
/* remapper / gyro feedback on the trackpad actuators: 1 tick, 2 click, 3 strong pulse */
int haptics_play_feedback(uint8_t level, uint8_t channels);
/* v51.23 remapper trackpad movement haptics: strength 1 weak .. 3 strong; kind 0 a tick of finger
 * travel, 1 out of the centre dead zone, 2 the edge of the pad. Also tells the firmware's own
 * (lizard mode) movement ticks of that side to stay quiet for a while. */
int haptics_play_pad_move(uint8_t strength, uint8_t kind, bool right);
void haptics_pad_move_owned(bool right);
/* where a haptic goes by a place setting (0 grips, 1 trackpads, 2 both): channels on the trackpads
 * (LEFT_0 / RIGHT_0) are moved or copied to the grips of the same side */
uint8_t haptics_place_channels(int16_t place, uint8_t pad_channels);
/* feedback (1 tick, 2 click, 3 strong) on trackpad channels moved by a place setting; "both" plays
 * the grip a level stronger and the trackpad a level lighter */
int haptics_play_feedback_at(uint8_t level, int16_t place, uint8_t pad_channels);
/* the last host haptic reports, 8 bytes each, oldest first: seq le16, id, side, d1, d2, flags
 * (1/2 trigger L/R pulled, 4/8 trackpad L/R touched, 16 turning, 128 refused), channels played
 * (0xFF: none decided) */
int haptics_host_log(uint8_t *buf, size_t cap);
/* firmware test (test builds only): where a command would play, -1 = dropped */
int haptics_hwtest_route(uint8_t state, uint8_t side, bool gyro_tick);
/* Xbox 360 output: rumble motors from the game, 0..255 */
void haptics_xinput_rumble(uint8_t big, uint8_t small);
