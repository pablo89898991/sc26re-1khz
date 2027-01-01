/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "controller.h"
#include "sc26re_cfg.h"
#include "haptics.h"
#include "haptics_stock.h"
#include "valve_settings.h"
#include "ibex_settings_registry.h"
#include "sdl/controller_structs.h"
#include "hwtest.h"

LOG_MODULE_REGISTER(haptics);

#define HAPTICS_THREAD_STACK_SIZE 768
#define HAPTICS_THREAD_PRIORITY 9
#define HAPTICS_QUEUE_DEPTH 20
#define HAPTICS_PCM_QUEUE_DEPTH 32
#define HAPTICS_REPORT_LOG_LIMIT 128
#define HAPTICS_REPORT_HEXDUMP_BYTES 24
#define HAPTICS_REPORT_PAYLOAD_BYTES(report_bytes) ((report_bytes) - 1U)
#define HAPTICS_SCRIPT_CHANNEL_COUNT 4
#define HAPTICS_SCRIPT_DELAY_ZERO_MS 1
#define HAPTICS_LIZARD_MOVE_THRESHOLD 1500
#define HAPTICS_LIZARD_TICK_GAIN_DB 2
#define HAPTICS_LIZARD_CLICK_GAIN_DB 6

/* Keep host report fields in the representable range; the backend handles output limits. */
#define HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ 882
#define HAPTICS_CLICK_FREQUENCY_HZ 699
#define HAPTICS_RUMBLE_CARRIER_FREQUENCY_HZ 65
#define HAPTICS_RUMBLE_DURATION_MS 100
/*
 * Longest tone / sweep a host report may ask for. Steam's effects are short; apps that play
 * continuously (Haptics Singer, the RC car page: 32.7 s tones refreshed every 20 ms) keep
 * resending. A stop lost on the way, or an app that dies, then ends within this time instead
 * of the motors running for half a minute.
 */
#define HAPTICS_HOST_MAX_DURATION_MS 3000U
#define HAPTICS_RUMBLE_RIGHT_RANDOM_RATE_MIN_HZ 4.0f
#define HAPTICS_RUMBLE_RIGHT_RANDOM_RATE_RANGE_HZ 73.0f
#define HAPTICS_RUMBLE_LEFT_LFO_RATE_MIN_HZ 2.0f
#define HAPTICS_RUMBLE_LEFT_LFO_RATE_RANGE_HZ 15.0f
#define HAPTICS_RUMBLE_MAX_RATE_HZ 60.0f
#define HAPTICS_RUMBLE_LEFT_GAIN_OFFSET_DB 5
#define HAPTICS_RUMBLE_LFO_DEPTH 100
#define HAPTICS_SETTING_RUMBLE_GAIN_DB_OFFSET 27

/* OFW haptics table entries 0/1 are 70- and 93-sample fixed waveforms at 4 kHz. */
#define HAPTICS_TOUCHPAD_SAMPLE_RATE_HZ 4000U
#define HAPTICS_TICK_WAVEFORM_SAMPLES 70U
#define HAPTICS_CLICK_WAVEFORM_SAMPLES 93U
#define HAPTICS_WAVEFORM_DURATION_MS(samples) \
	DIV_ROUND_UP((samples) * 1000U, HAPTICS_TOUCHPAD_SAMPLE_RATE_HZ)
#define HAPTICS_TICK_DURATION_MS HAPTICS_WAVEFORM_DURATION_MS(HAPTICS_TICK_WAVEFORM_SAMPLES)
#define HAPTICS_CLICK_DURATION_MS HAPTICS_WAVEFORM_DURATION_MS(HAPTICS_CLICK_WAVEFORM_SAMPLES)
#define HAPTICS_PULSE_ONE_SHOT_GAIN_DB 2
#define HAPTICS_PULSE_CLICK_GAIN_DB 4
/* remapper / gyro mouse "strong": the click at twice its amplitude */
#define HAPTICS_STRONG_CLICK_GAIN_DB 6

#define VALVE_HAPTIC_REPORT_CLASS 0x86
#define VALVE_HAPTIC_REPORT_PCM_MONO 0x87
#define VALVE_HAPTIC_REPORT_PCM_STEREO 0x88
#define VALVE_HAPTIC_REPORT_PCM_MONO_WITH_LENGTH 0x89
#define VALVE_HAPTIC_REPORT_GYRO_BIAS 0x8A
#define VALVE_HAPTIC_PCM_STEREO_SAMPLES 31

enum haptics_script_step_type
{
	HAPTICS_SCRIPT_STEP_END,
	HAPTICS_SCRIPT_STEP_NOOP,
	HAPTICS_SCRIPT_STEP_PULSE,
	HAPTICS_SCRIPT_STEP_TONE,
	HAPTICS_SCRIPT_STEP_LFO_TONE,
	HAPTICS_SCRIPT_STEP_LOG_SWEEP,
	HAPTICS_SCRIPT_STEP_SCREAM,
	HAPTICS_SCRIPT_STEP_MEOW,
};

struct haptics_script_step
{
	uint16_t delay_ms;
	enum haptics_script_step_type type;
	uint8_t channels;
	int8_t gain_db;
	bool fixed_gain;
	uint16_t frequency_hz;
	uint16_t end_frequency_hz;
	uint16_t duration_ms;
	uint16_t lfo_frequency_hz;
	uint16_t on_us;
	uint16_t off_us;
	uint16_t repeat_count;
	uint8_t lfo_depth;
	uint8_t invert_channels;
};

struct haptics_script
{
	const struct haptics_script_step *steps;
};

struct haptics_script_state
{
	struct k_work_delayable work;
	const struct haptics_script *script;
	uint8_t channel;
	uint8_t index;
	int8_t gain_db;
	bool active;
	bool stock; /* from the PC with "Stock haptics": plays as in Valve's firmware */
};

struct haptics_touchpad_state
{
	int16_t x;
	int16_t y;
	uint32_t move_count;
	bool touched;
	bool pressure_active;
};

#define HAPTICS_SCRIPT_CURRENT_CHANNEL 0
#define HAPTICS_SCRIPT_END(delay) \
	{ .delay_ms = (delay), .type = HAPTICS_SCRIPT_STEP_END }
#define HAPTICS_SCRIPT_NOOP(delay) \
	{ .delay_ms = (delay), .type = HAPTICS_SCRIPT_STEP_NOOP }
#define HAPTICS_SCRIPT_PULSE(delay, on_us_, off_us_, repeat_count_) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_PULSE, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
		.on_us = (on_us_), \
		.off_us = (off_us_), \
		.repeat_count = (repeat_count_), \
	}
#define HAPTICS_SCRIPT_TONE(delay, freq, duration, gain_offset) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_TONE, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
		.gain_db = (gain_offset), \
		.frequency_hz = (freq), \
		.duration_ms = (duration), \
	}
#define HAPTICS_SCRIPT_LFO_TONE(delay, channels_, freq, duration, gain_offset, lfo_freq, depth) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_LFO_TONE, \
		.channels = (channels_), \
		.gain_db = (gain_offset), \
		.frequency_hz = (freq), \
		.duration_ms = (duration), \
		.lfo_frequency_hz = (lfo_freq), \
		.lfo_depth = (depth), \
	}
#define HAPTICS_SCRIPT_LOG_SWEEP(delay, duration, start_freq, end_freq, gain_offset, invert) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_LOG_SWEEP, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
		.gain_db = (gain_offset), \
		.frequency_hz = (start_freq), \
		.end_frequency_hz = (end_freq), \
		.duration_ms = (duration), \
		.invert_channels = (invert), \
	}
#define HAPTICS_SCRIPT_LOG_SWEEP_FIXED_GAIN(delay, duration, start_freq, end_freq, gain) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_LOG_SWEEP, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
		.gain_db = (gain), \
		.fixed_gain = true, \
		.frequency_hz = (start_freq), \
		.end_frequency_hz = (end_freq), \
		.duration_ms = (duration), \
	}
#define HAPTICS_SCRIPT_MEOW(delay) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_MEOW, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
	}
#define HAPTICS_SCRIPT_SCREAM(delay) \
	{ \
		.delay_ms = (delay), \
		.type = HAPTICS_SCRIPT_STEP_SCREAM, \
		.channels = HAPTICS_SCRIPT_CURRENT_CHANNEL, \
	}

/* OFW script table at 0x5CC68. */
/* clang-format off */
static const struct haptics_script_step haptics_script_1[] = {
	HAPTICS_SCRIPT_PULSE(0, 4000, 0, 1),
	HAPTICS_SCRIPT_TONE(30, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(81, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 882, 80, -3),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_2[] = {
	HAPTICS_SCRIPT_PULSE(0, 4000, 0, 1),
	HAPTICS_SCRIPT_TONE(30, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(81, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 882, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 1176, 160, -22),
	HAPTICS_SCRIPT_END(160),
};

static const struct haptics_script_step haptics_script_3[] = {
	HAPTICS_SCRIPT_TONE(0, 900, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 985, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 900, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 985, 80, 0),
	HAPTICS_SCRIPT_END(120),
};

static const struct haptics_script_step haptics_script_4[] = {
	HAPTICS_SCRIPT_TONE(0, 985, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 900, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 985, 80, 0),
	HAPTICS_SCRIPT_TONE(120, 900, 80, 0),
	HAPTICS_SCRIPT_END(120),
};

static const struct haptics_script_step haptics_script_5[] = {
	HAPTICS_SCRIPT_TONE(0, 882, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 588, 80, 0),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_6[] = {
	HAPTICS_SCRIPT_TONE(0, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(81, 882, 80, -3),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_7[] = {
	HAPTICS_SCRIPT_TONE(0, 882, 80, -3),
	HAPTICS_SCRIPT_TONE(81, 588, 80, 0),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_8[] = {
	HAPTICS_SCRIPT_TONE(0, 588, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 785, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 882, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 935, 75, 0),
	HAPTICS_SCRIPT_END(150),
};

static const struct haptics_script_step haptics_script_9[] = {
	HAPTICS_SCRIPT_TONE(0, 588, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 935, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 882, 75, 0),
	HAPTICS_SCRIPT_TONE(150, 785, 75, 0),
	HAPTICS_SCRIPT_END(150),
};

static const struct haptics_script_step haptics_script_10[] = {
	HAPTICS_SCRIPT_LOG_SWEEP(0, 300, 400, 1000, 0, 0),
	HAPTICS_SCRIPT_LOG_SWEEP(300, 300, 400, 1000, 0, 0),
	HAPTICS_SCRIPT_LOG_SWEEP(300, 300, 400, 1000, 0, 0),
	HAPTICS_SCRIPT_END(300),
};

static const struct haptics_script_step haptics_script_11[] = {
	HAPTICS_SCRIPT_LOG_SWEEP_FIXED_GAIN(0, 250, 935, 588, -6),
	HAPTICS_SCRIPT_LFO_TONE(250, HAPTICS_SCRIPT_CURRENT_CHANNEL, 50, 500, 0, 100, 100),
	HAPTICS_SCRIPT_END(500),
};

static const struct haptics_script_step haptics_script_12[] = {
	HAPTICS_SCRIPT_TONE(0, 65, 200, -3),
	HAPTICS_SCRIPT_TONE(30, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 65, 200, -3),
	HAPTICS_SCRIPT_TONE(120, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 699, 80, -3),
	HAPTICS_SCRIPT_TONE(61, 588, 80, 0),
	HAPTICS_SCRIPT_TONE(61, 65, 200, -3),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_13[] = {
	HAPTICS_SCRIPT_TONE(0, 65, 200, -3),
	HAPTICS_SCRIPT_LFO_TONE(30, HAPTICS_CHANNEL_RIGHT_1, 440, 1600, -3, 32, 100),
	HAPTICS_SCRIPT_LFO_TONE(1800, HAPTICS_CHANNEL_RIGHT_1, 440, 1600, -3, 32, 100),
	HAPTICS_SCRIPT_END(1200),
};

static const struct haptics_script_step haptics_script_14[] = {
	HAPTICS_SCRIPT_TONE(0, 65, 200, -3),
	HAPTICS_SCRIPT_TONE(30, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 500, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 620, 700, -6),
	HAPTICS_SCRIPT_TONE(70, 65, 200, -3),
	HAPTICS_SCRIPT_END(81),
};

static const struct haptics_script_step haptics_script_15[] = {
	HAPTICS_SCRIPT_TONE(0, 65, 200, -3),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1200, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1200, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1200, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1200, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1200, 70, -8),
	HAPTICS_SCRIPT_TONE(70, 1000, 70, -8),
	HAPTICS_SCRIPT_END(70),
};

static const struct haptics_script_step haptics_script_16[] = {
	HAPTICS_SCRIPT_SCREAM(0),
	HAPTICS_SCRIPT_END(240),
};
/* OFW 6AE90BC5 script 17 (0x564b4): "meow" sample, played like the scream */
static const struct haptics_script_step haptics_script_17[] = {
	HAPTICS_SCRIPT_MEOW(0),
	HAPTICS_SCRIPT_END(240),
};

#define HAPTICS_SCRIPT_ENTRY(id) [((id)-1)] = { .steps = haptics_script_##id }
static const struct haptics_script haptics_scripts[] = {
	HAPTICS_SCRIPT_ENTRY(1),
	HAPTICS_SCRIPT_ENTRY(2),
	HAPTICS_SCRIPT_ENTRY(3),
	HAPTICS_SCRIPT_ENTRY(4),
	HAPTICS_SCRIPT_ENTRY(5),
	HAPTICS_SCRIPT_ENTRY(6),
	HAPTICS_SCRIPT_ENTRY(7),
	HAPTICS_SCRIPT_ENTRY(8),
	HAPTICS_SCRIPT_ENTRY(9),
	HAPTICS_SCRIPT_ENTRY(10),
	HAPTICS_SCRIPT_ENTRY(11),
	HAPTICS_SCRIPT_ENTRY(12),
	HAPTICS_SCRIPT_ENTRY(13),
	HAPTICS_SCRIPT_ENTRY(14),
	HAPTICS_SCRIPT_ENTRY(15),
	HAPTICS_SCRIPT_ENTRY(16),
	HAPTICS_SCRIPT_ENTRY(17),
};
/* clang-format on */

static struct k_thread haptics_thread;
static K_THREAD_STACK_DEFINE(haptics_stack, HAPTICS_THREAD_STACK_SIZE);
K_MSGQ_DEFINE(haptics_msgq, sizeof(struct haptics_effect), HAPTICS_QUEUE_DEPTH, 4);
static struct k_thread haptics_pcm_thread;
static K_THREAD_STACK_DEFINE(haptics_pcm_stack, HAPTICS_THREAD_STACK_SIZE);
K_MSGQ_DEFINE(haptics_pcm_msgq, sizeof(struct haptics_effect), HAPTICS_PCM_QUEUE_DEPTH, 4);
static atomic_t haptics_started;
static atomic_t haptics_ready;
static atomic_t haptics_report_log_count;
static atomic_t haptics_script_work_ready;
static atomic_t haptics_settings_callback_ready;
static atomic_t haptics_reports_seen;
static atomic_t haptics_effects_submitted;
static atomic_t haptics_effects_disabled;
static atomic_t haptics_effects_no_channel;
static atomic_t haptics_effects_queue_busy;
static atomic_t haptics_backend_calls;
static atomic_t haptics_backend_errors;
static atomic_t haptics_last_submit_err;
static atomic_t haptics_last_backend_err;
static atomic_t haptics_last_report_id;
static atomic_t haptics_last_effect_type;
static atomic_t haptics_last_effect_channels;
static K_MUTEX_DEFINE(haptics_script_mutex);
static struct haptics_script_state haptics_script_states[HAPTICS_SCRIPT_CHANNEL_COUNT] = {
	{ .channel = HAPTICS_CHANNEL_LEFT_0 },
	{ .channel = HAPTICS_CHANNEL_RIGHT_0 },
	{ .channel = HAPTICS_CHANNEL_LEFT_1 },
	{ .channel = HAPTICS_CHANNEL_RIGHT_1 },
};
static struct haptics_touchpad_state haptics_touchpad_states[2];

static void haptics_thread_main(void *arg1, void *arg2, void *arg3);
static void haptics_script_work_handler(struct k_work *work);

__weak int haptics_backend_init(void)
{
	return 0;
}

__weak int haptics_backend_pulse(void)
{
	return -ENOTSUP;
}

__weak int haptics_backend_tone(uint32_t frequency_hz, uint32_t duration_ms)
{
	ARG_UNUSED(frequency_hz);
	ARG_UNUSED(duration_ms);
	return -ENOTSUP;
}

__weak int haptics_backend_effect(const struct haptics_effect *effect)
{
	switch(effect->type)
	{
		case HAPTICS_EFFECT_STOP:
		case HAPTICS_EFFECT_STOP_PCM:
			return 0;
		case HAPTICS_EFFECT_BUTTON_PULSE:
			return haptics_backend_pulse();
		case HAPTICS_EFFECT_TICK:
			return haptics_backend_tone(HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ,
			                            HAPTICS_TICK_DURATION_MS);
		case HAPTICS_EFFECT_CLICK:
		case HAPTICS_EFFECT_STRONG_CLICK:
			return haptics_backend_tone(HAPTICS_CLICK_FREQUENCY_HZ, HAPTICS_CLICK_DURATION_MS);
		case HAPTICS_EFFECT_TONE:
		case HAPTICS_EFFECT_LFO_TONE:
		case HAPTICS_EFFECT_RANDOM_LFO:
			return haptics_backend_tone(effect->frequency_hz, effect->duration_ms);
		case HAPTICS_EFFECT_LOG_SWEEP:
			return haptics_backend_tone(effect->frequency_hz, effect->duration_ms);
		case HAPTICS_EFFECT_PCM_CONFIG:
		case HAPTICS_EFFECT_PCM_S8:
		case HAPTICS_EFFECT_PCM_STEREO:
		case HAPTICS_EFFECT_SCREAM:
		case HAPTICS_EFFECT_MEOW:
			return -ENOTSUP;
		case HAPTICS_EFFECT_PULSE_ONE_SHOT:
		case HAPTICS_EFFECT_PULSE_CLICK:
		case HAPTICS_EFFECT_PULSE_PERIODIC:
			return haptics_backend_tone(HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ, effect->duration_ms);
		default:
			return -EINVAL;
	}
}

__weak int haptics_backend_get_debug(struct haptics_backend_debug *debug)
{
	if(debug == NULL)
	{
		return -EINVAL;
	}
	memset(debug, 0, sizeof(*debug));
	return -ENOTSUP;
}

__weak int haptics_backend_set_master_gain_db(int16_t gain_db)
{
	ARG_UNUSED(gain_db);
	return 0;
}

__weak int haptics_backend_set_amplifier_mode(bool forced_on)
{
	ARG_UNUSED(forced_on);
	return 0;
}

static void haptics_setting_changed(uint8_t id, int16_t value)
{
	if(id == SETTING_HAPTIC_MASTER_GAIN_DB)
	{
		(void)haptics_backend_set_master_gain_db(value);
	}
	else if(id == SETTING_TEST_CONTROL)
	{
		(void)haptics_backend_set_amplifier_mode(value != 0);
	}
}

int haptics_init(void)
{
	int err;

	if(atomic_get(&haptics_ready) != 0)
	{
		return 0;
	}

	err = haptics_backend_init();
	if(err)
	{
		return err;
	}
	if(atomic_cas(&haptics_settings_callback_ready, 0, 1))
	{
		err = ibex_settings_register_callback(haptics_setting_changed);
		if(err)
		{
			atomic_set(&haptics_settings_callback_ready, 0);
			return err;
		}
		/* apply the values loaded before the callback existed (CFW or imported OFW settings) */
		{
			int16_t value;

			if(ibex_setting_get(SETTING_HAPTIC_MASTER_GAIN_DB, &value))
			{
				haptics_setting_changed(SETTING_HAPTIC_MASTER_GAIN_DB, value);
			}
			if(ibex_setting_get(SETTING_TEST_CONTROL, &value))
			{
				haptics_setting_changed(SETTING_TEST_CONTROL, value);
			}
		}
	}

	if(atomic_cas(&haptics_started, 0, 1))
	{
		k_thread_create(&haptics_thread, haptics_stack, K_THREAD_STACK_SIZEOF(haptics_stack),
		                haptics_thread_main, &haptics_msgq, NULL, NULL,
		                K_PRIO_PREEMPT(HAPTICS_THREAD_PRIORITY), K_FP_REGS, K_NO_WAIT);
		HWT_THREAD("hapt", &haptics_thread);
		k_thread_create(&haptics_pcm_thread, haptics_pcm_stack,
		                K_THREAD_STACK_SIZEOF(haptics_pcm_stack), haptics_thread_main,
		                &haptics_pcm_msgq, NULL, NULL, K_PRIO_PREEMPT(HAPTICS_THREAD_PRIORITY),
		                K_FP_REGS, K_NO_WAIT);
		HWT_THREAD("hapt_pcm", &haptics_pcm_thread);
	}
	if(atomic_cas(&haptics_script_work_ready, 0, 1))
	{
		for(size_t i = 0; i < ARRAY_SIZE(haptics_script_states); ++i)
		{
			k_work_init_delayable(&haptics_script_states[i].work, haptics_script_work_handler);
		}
	}

	atomic_set(&haptics_ready, 1);
	return 0;
}

static bool haptics_local_enabled(void)
{
	int16_t enabled = 1;

	if(ibex_setting_get(SETTING_HAPTICS_ENABLED, &enabled))
	{
		return enabled == 1;
	}
	return true;
}

static uint16_t safe_frequency(uint32_t frequency_hz)
{
	return MIN(frequency_hz, (uint32_t)UINT16_MAX);
}

static uint16_t safe_duration(uint32_t duration_ms)
{
	return CLAMP(duration_ms, 1U, (uint32_t)UINT16_MAX);
}

static uint16_t safe_pulse_duration(uint32_t on_us, uint32_t repeat_count)
{
	uint32_t duration_ms = DIV_ROUND_UP(on_us, 1000U) * repeat_count;

	return safe_duration(duration_ms);
}

static uint8_t haptics_command_channels(uint8_t side)
{
	switch(side & 0x7f)
	{
		case 0:
			return HAPTICS_CHANNEL_LEFT_0;
		case 1:
			return HAPTICS_CHANNEL_RIGHT_0;
		case 2:
		case 6:
			return HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0;
		case 3:
			return HAPTICS_CHANNEL_LEFT_1;
		case 4:
			return HAPTICS_CHANNEL_RIGHT_1;
		case 5:
		case 7:
			return HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1;
		default:
			return 0;
	}
}

#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS || CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
static atomic_t trackpad_touched[2];
#endif
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS
/* A trigger counts as "in use" while it moves (by 2 % of its travel) and for a short time after: Steam
 * sends its haptics when it crosses a point, pulling or letting go. Held still it does not (v51.26):
 * every other haptic Steam sends to that side, such as a stick's, went to the grip with the trigger
 * boost for as long as the trigger was held. */
#define TRIGGER_HAPTIC_MOVE (INT16_MAX / 50)
#define TRIGGER_HAPTIC_HOLD_MS 200
static atomic_t trigger_haptic_until_ms[2];
#endif

#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
/* Report units: 1 LSB = 0.061 dps. ~1 dps already counts as the controller being turned
 * (Steam's rotational bumps fire from 1 degree of slow rotation). */
#define GYRO_HAPTIC_ACTIVE_LSB 16
#define GYRO_HAPTIC_HOLD_MS 300
/* Finger resting on a pad (e.g. touch-to-enable gyro) = no movement for this long. */
#define PAD_STILL_MS 100
#define PAD_STILL_MOVE 600
/* a finger that moved within this long is using its trackpad (a slow drag moves 600 in ~200 ms) */
#define PAD_IN_USE_MS 300
static atomic_t gyro_haptic_until_ms;
static atomic_t pad_moved_ms[2];
static int16_t pad_last_x[2];
static int16_t pad_last_y[2];
#endif

void haptics_gyro_update(int16_t gx, int16_t gy, int16_t gz)
{
#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	if(MAX(MAX(abs(gx), abs(gy)), abs(gz)) > GYRO_HAPTIC_ACTIVE_LSB)
	{
		atomic_set(&gyro_haptic_until_ms, (int32_t)k_uptime_get_32() + GYRO_HAPTIC_HOLD_MS);
	}
#else
	ARG_UNUSED(gx);
	ARG_UNUSED(gy);
	ARG_UNUSED(gz);
#endif
}

void haptics_trigger_update(int16_t left, int16_t right)
{
	{
		/* trig_fw_haptic (v51.4): the firmware's own trigger haptics, without Steam: a tick /
		 * click / strong pulse when a trigger reaches trig_fw_point % (back below it - 8 %
		 * re-arms), where trig_haptic says */
		static bool past[2];
		int16_t lvl = sc26re_cfg_get(SC26RE_CFG_TRIG_FW_HAPTIC);
		int32_t pt = (int32_t)INT16_MAX * sc26re_cfg_get(SC26RE_CFG_TRIG_FW_POINT) / 100;
		int32_t rel = (int32_t)INT16_MAX * MAX(sc26re_cfg_get(SC26RE_CFG_TRIG_FW_POINT) - 8, 1) / 100;
		const int16_t v[2] = { left, right };
		static const uint8_t pad[2] = { HAPTICS_CHANNEL_LEFT_0, HAPTICS_CHANNEL_RIGHT_0 };

		for(int i = 0; i < 2; ++i)
		{
			if(!past[i] && v[i] >= pt)
			{
				past[i] = true;
				if(lvl > 0)
				{
					(void)haptics_play_feedback_at((uint8_t)lvl, sc26re_cfg_get(SC26RE_CFG_TRIG_HAPTIC), pad[i]);
				}
			}
			else if(past[i] && v[i] < rel)
			{
				past[i] = false;
			}
		}
	}
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS
	int32_t now = (int32_t)k_uptime_get_32();
	static int16_t at[2]; /* where it was at its last movement */
	const int16_t pos[2] = { left, right };

	for(int i = 0; i < 2; ++i)
	{
		if(abs((int32_t)pos[i] - at[i]) >= TRIGGER_HAPTIC_MOVE)
		{
			at[i] = pos[i];
			atomic_set(&trigger_haptic_until_ms[i], now + TRIGGER_HAPTIC_HOLD_MS);
		}
	}
#else
	ARG_UNUSED(left);
	ARG_UNUSED(right);
#endif
}

/*
 * Steam sends trigger effects to the trackpad (_0) actuators. When the trigger on a side is
 * in use and that side's trackpad is not being touched, move the effect to the grip (_1)
 * actuator of the same side.
 */
/* set when the last redirect moved an effect to a grip because a trigger was in use */
static bool trigger_redirect_pending;
/* set when the last redirect asked for "both" (grips and trackpads): see haptics_submit_effect() */
static bool split_both_pending;

/*
 * Steam's trigger haptics (soft/full pull) are PULSE reports (on 600 us) to the trackpad of the
 * trigger's side, one on press and one on release. Only those may move to the grip because of a
 * trigger; every other report type only follows the gyro rule.
 */
/* host haptic report log for sc26re/haplog (v51.4): the last reports, what the controller made of them */
#define HL_N 7
static struct { uint16_t seq; uint8_t id, side, d1, d2, flags, out; } hl[HL_N];
static uint16_t hl_seq;
static uint8_t hl_out;

int haptics_host_log(uint8_t *buf, size_t cap)
{
	size_t n = 0;

	for(size_t i = 0; i < HL_N && n + 8 <= cap; ++i)
	{
		size_t k = (hl_seq + i) % HL_N; /* oldest first */

		sys_put_le16(hl[k].seq, &buf[n]);
		buf[n + 2] = hl[k].id; buf[n + 3] = hl[k].side; buf[n + 4] = hl[k].d1; buf[n + 5] = hl[k].d2;
		buf[n + 6] = hl[k].flags; buf[n + 7] = hl[k].out;
		n += 8;
	}
	return (int)n;
}

/* the trackpads (LEFT_0 / RIGHT_0) a finger is moving on now: Steam's trackpad haptics (mouse,
 * joystick, scroll ticks) go there with the same gains as its rotational haptics, and while a trigger
 * is pulled; they stay on the trackpad (v51.23: they went to the grips while the controller turned,
 * i.e. almost always in the hand, or while the trigger of that side was pulled) */
static uint8_t pads_in_use(void)
{
	uint8_t m = 0;
#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	static const uint8_t pad[2] = { HAPTICS_CHANNEL_LEFT_0, HAPTICS_CHANNEL_RIGHT_0 };
	int32_t now = (int32_t)k_uptime_get_32();

	for(int i = 0; i < 2; ++i)
	{
		if(atomic_get(&trackpad_touched[i]) && now - (int32_t)atomic_get(&pad_moved_ms[i]) < PAD_IN_USE_MS)
		{
			m |= pad[i];
		}
	}
#endif
	return m;
}

static uint8_t haptics_redirect_channels(uint8_t channels, bool trigger_pulse, bool gyro_tick)
{
	const uint8_t keep = pads_in_use();

	trigger_redirect_pending = false;
	split_both_pending = false;
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS
	/* trig_haptic (v51.4): Steam's trigger haptics (pulses aimed at a trackpad while its trigger
	 * moves) on 0 the grips, 1 the trackpads (Valve's firmware), 2 both; whatever the grips
	 * or the trackpads are touched */
	if(trigger_pulse)
	{
		static const uint8_t pad[2] = { HAPTICS_CHANNEL_LEFT_0, HAPTICS_CHANNEL_RIGHT_0 };
		int16_t place = sc26re_cfg_get(SC26RE_CFG_TRIG_HAPTIC);
		int32_t now = (int32_t)k_uptime_get_32();
		uint8_t out = channels;

		for(int i = 0; i < 2; ++i)
		{
			if((channels & pad[i]) != 0 && (keep & pad[i]) == 0 &&
			   (int32_t)(atomic_get(&trigger_haptic_until_ms[i]) - now) > 0)
			{
				out = (uint8_t)((out & ~pad[i]) | haptics_place_channels(place, pad[i]));
				trigger_redirect_pending = place != 1;
				split_both_pending |= place == 2;
			}
		}
		channels = out;
	}
#endif
#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	/* gyro_haptic_at (v51.4): Steam's Rotational Haptics on 0 the grips, 1 the trackpads, 2 both,
	 * while the controller turns, whatever is touched */
	if(gyro_tick && (int32_t)(atomic_get(&gyro_haptic_until_ms) - (int32_t)k_uptime_get_32()) > 0)
	{
		uint8_t mv = channels & ~keep;

		channels = (uint8_t)((channels & keep) | haptics_place_channels(sc26re_cfg_get(SC26RE_CFG_GYRO_HAPTIC_AT), mv));
		split_both_pending |= sc26re_cfg_get(SC26RE_CFG_GYRO_HAPTIC_AT) == 2 && mv != 0;
	}
#endif
	hl_out = channels;
	return channels;
}

static uint8_t haptics_pulse_channels(uint8_t side)
{
	/* OFW handles raw pulse sides 0/1 before applying the shared side table. */
	if(side == 0)
	{
		return HAPTICS_CHANNEL_RIGHT_0;
	}
	if(side == 1)
	{
		return HAPTICS_CHANNEL_LEFT_0;
	}
	return haptics_command_channels(side);
}

static int8_t clamp_gain_db(int gain_db)
{
	return (int8_t)CLAMP(gain_db, INT8_MIN, INT8_MAX);
}

static int rumble_base_gain_db(uint16_t intensity)
{
	int16_t offset_db = 0;
	float gain_db = ((float)(0x8000 - (int32_t)intensity) * 32.0f / 32768.0f) - 40.0f;

	(void)ibex_setting_get(HAPTICS_SETTING_RUMBLE_GAIN_DB_OFFSET, &offset_db);
	return (int)gain_db + offset_db;
}

static float rumble_modulation_rate_hz(uint16_t speed, float base_hz, float range_hz)
{
	float rate = ((float)speed * range_hz / 64000.0f) + base_hz;

	return CLAMP(rate, 0.0f, HAPTICS_RUMBLE_MAX_RATE_HZ);
}

static const char *haptics_channels_name(uint8_t channels)
{
	switch(channels)
	{
		case HAPTICS_CHANNEL_LEFT_0:
			return "left0";
		case HAPTICS_CHANNEL_RIGHT_0:
			return "right0";
		case HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0:
			return "primary";
		case HAPTICS_CHANNEL_LEFT_1:
			return "left1";
		case HAPTICS_CHANNEL_RIGHT_1:
			return "right1";
		case HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1:
			return "secondary";
		case HAPTICS_CHANNELS_ALL:
			return "all";
		default:
			return channels == 0 ? "none" : "mixed";
	}
}

static const char *haptics_effect_name(enum haptics_effect_type type)
{
	switch(type)
	{
		case HAPTICS_EFFECT_STOP:
			return "stop";
		case HAPTICS_EFFECT_STOP_PCM:
			return "stop_pcm";
		case HAPTICS_EFFECT_BUTTON_PULSE:
			return "button_pulse";
		case HAPTICS_EFFECT_TICK:
			return "tick";
		case HAPTICS_EFFECT_CLICK:
			return "click";
		case HAPTICS_EFFECT_TONE:
			return "tone";
		case HAPTICS_EFFECT_PULSE_ONE_SHOT:
			return "pulse_one_shot";
		case HAPTICS_EFFECT_PULSE_CLICK:
			return "pulse_click";
		case HAPTICS_EFFECT_PULSE_PERIODIC:
			return "pulse_periodic";
		case HAPTICS_EFFECT_LFO_TONE:
			return "lfo_tone";
		case HAPTICS_EFFECT_RANDOM_LFO:
			return "random_lfo";
		case HAPTICS_EFFECT_LOG_SWEEP:
			return "log_sweep";
		case HAPTICS_EFFECT_PCM_CONFIG:
			return "pcm_config";
		case HAPTICS_EFFECT_PCM_S8:
			return "pcm_s8";
		case HAPTICS_EFFECT_PCM_STEREO:
			return "pcm_stereo";
		case HAPTICS_EFFECT_SCREAM:
			return "scream";
		case HAPTICS_EFFECT_MEOW:
			return "meow";
		case HAPTICS_EFFECT_STRONG_CLICK:
			return "strong_click";
		default:
			return "?";
	}
}

static int haptics_submit_effect_raw(const struct haptics_effect *effect);

static int haptics_submit_effect_raw(const struct haptics_effect *effect);
/* "both" from Steam's trigger / gyro haptics (v51.4 test 12): the grips now, the trackpads 80 ms
 * later; played together the grips are not felt */
static struct haptics_effect both_later;

static void both_later_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	(void)haptics_submit_effect_raw(&both_later);
}

static K_WORK_DELAYABLE_DEFINE(both_later_work, both_later_handler);

static int haptics_submit_effect(const struct haptics_effect *effect)
{
	const uint8_t grips = HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1;

	if(split_both_pending)
	{
		split_both_pending = false;
		if(effect->type != HAPTICS_EFFECT_STOP && effect->type != HAPTICS_EFFECT_STOP_PCM &&
		   (effect->channels & grips) != 0 && (effect->channels & HAPTICS_CHANNELS_PRIMARY) != 0)
		{
			struct haptics_effect now = *effect;

			both_later = *effect;
			both_later.channels &= HAPTICS_CHANNELS_PRIMARY;
			now.channels &= (uint8_t)~HAPTICS_CHANNELS_PRIMARY;
			(void)k_work_reschedule(&both_later_work, K_MSEC(80));
			return haptics_submit_effect(&now);
		}
	}
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS && CONFIG_IBEX_HAPTICS_TRIGGER_GRIP_BOOST_DB != 0
	if(trigger_redirect_pending &&
	   (effect->channels & (HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1)) != 0)
	{
		struct haptics_effect boosted = *effect;

		trigger_redirect_pending = false;
		boosted.gain_db = (int8_t)CLAMP((int)effect->gain_db + CONFIG_IBEX_HAPTICS_TRIGGER_GRIP_BOOST_DB,
		                                -24, 24);
		return haptics_submit_effect_raw(&boosted);
	}
#endif
	return haptics_submit_effect_raw(effect);
}

static int haptics_submit_effect_raw(const struct haptics_effect *effect)
{
	struct k_msgq *msgq = &haptics_msgq;
	int err;

	LOG_DBG("haptics effect=%s channels=%s gain_db=%d duration_ms=%u",
	        haptics_effect_name(effect->type), haptics_channels_name(effect->channels),
	        effect->gain_db, effect->duration_ms);
	atomic_set(&haptics_last_effect_type, effect->type);
	atomic_set(&haptics_last_effect_channels, effect->channels);
	if(atomic_get(&haptics_ready) == 0)
	{
		atomic_set(&haptics_last_submit_err, -ENODEV);
		return -ENODEV;
	}
	if(effect->channels == 0)
	{
		atomic_inc(&haptics_effects_no_channel);
		atomic_set(&haptics_last_submit_err, 0);
		return 0;
	}

	if(effect->type == HAPTICS_EFFECT_STOP_PCM ||
	   effect->type == HAPTICS_EFFECT_PCM_CONFIG ||
	   effect->type == HAPTICS_EFFECT_PCM_S8 ||
	   effect->type == HAPTICS_EFFECT_PCM_STEREO)
	{
		msgq = &haptics_pcm_msgq;
	}

	err = k_msgq_put(msgq, effect, K_NO_WAIT);
	if(err && (effect->type == HAPTICS_EFFECT_STOP || effect->type == HAPTICS_EFFECT_STOP_PCM))
	{
		/* A stop is never dropped: the effects still waiting are older than it, so
		 * make room by discarding the oldest one. */
		struct haptics_effect old;

		(void)k_msgq_get(msgq, &old, K_NO_WAIT);
		err = k_msgq_put(msgq, effect, K_NO_WAIT);
	}
	if(err)
	{
		atomic_inc(&haptics_effects_queue_busy);
		atomic_set(&haptics_last_submit_err, err);
		return -EBUSY;
	}
	atomic_inc(&haptics_effects_submitted);
	atomic_set(&haptics_last_submit_err, 0);
	return 0;
}

static int haptics_submit_tone(uint32_t frequency_hz, uint32_t duration_ms)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_TONE,
		.channels = HAPTICS_CHANNELS_PRIMARY,
		.frequency_hz = safe_frequency(frequency_hz),
		.duration_ms = safe_duration(duration_ms),
	};

	if(frequency_hz == 0 || duration_ms == 0)
	{
		return 0;
	}
	return haptics_submit_effect(&command);
}

static int haptics_submit_pulse(void)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_BUTTON_PULSE,
		.channels = HAPTICS_CHANNELS_PRIMARY,
	};

	return haptics_submit_effect(&command);
}

static uint32_t haptics_approx_hypot(int32_t x, int32_t y)
{
	uint32_t ax = abs(x);
	uint32_t ay = abs(y);
	uint32_t high = MAX(ax, ay);
	uint32_t low = MIN(ax, ay);
	uint32_t value = 441U * low + 1007U * high;

	if(high < 16U * low)
	{
		value -= 40U * high;
	}
	return (value + 512U) >> 10;
}

static bool pad_move_is_owned(int i);

void haptics_touchpad_update(bool right, bool pressure_active, bool touch_active, int16_t x,
                             int16_t y)
{
	struct haptics_touchpad_state *state = &haptics_touchpad_states[right ? 1 : 0];
	uint8_t channel = right ? HAPTICS_CHANNEL_RIGHT_0 : HAPTICS_CHANNEL_LEFT_0;
	int16_t enabled = 1;
	int16_t lizard_mode = 1;
	int16_t increment = 5500;
	int16_t click_pressure = 40;

#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS || CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	{
		int i = right ? 1 : 0;
		bool was = atomic_get(&trackpad_touched[i]) != 0;

		atomic_set(&trackpad_touched[i], touch_active ? 1 : 0);
#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
		if(touch_active && (!was || abs((int32_t)x - pad_last_x[i]) > PAD_STILL_MOVE ||
		                    abs((int32_t)y - pad_last_y[i]) > PAD_STILL_MOVE))
		{
			pad_last_x[i] = x;
			pad_last_y[i] = y;
			atomic_set(&pad_moved_ms[i], (int32_t)k_uptime_get_32());
		}
#else
		ARG_UNUSED(was);
#endif
	}
#endif
	(void)ibex_setting_get(SETTING_HAPTICS_ENABLED, &enabled);
	(void)ibex_setting_get(SETTING_LIZARD_MODE, &lizard_mode);
	if(enabled != 1 || lizard_mode == 0)
	{
		state->touched = false;
		return;
	}

	(void)ibex_setting_get(SETTING_HAPTIC_INCREMENT, &increment);
	if(touch_active && pad_move_is_owned(right ? 1 : 0))
	{
		/* v51.23: the remapper plays this trackpad's movement haptics (its own setting) */
		state->x = x;
		state->y = y;
		state->move_count = 0;
	}
	else if(touch_active)
	{
		if(state->touched)
		{
			if(haptics_approx_hypot((int32_t)x - state->x, (int32_t)y - state->y) >
			   HAPTICS_LIZARD_MOVE_THRESHOLD)
			{
				state->x = x;
				state->y = y;
				state->move_count++;
			}
			/* stock 0x1cbd0: signed compare with Steam's haptic_increment (14) */
			if((int32_t)(HAPTICS_LIZARD_MOVE_THRESHOLD * state->move_count) > (int32_t)increment)
			{
				struct haptics_effect effect = {
					.type = HAPTICS_EFFECT_TICK,
					.channels = channel,
					.stock = sc26re_cfg_get(SC26RE_CFG_HAPTIC_STOCK) != 0,
					.gain_db = HAPTICS_LIZARD_TICK_GAIN_DB,
					.duration_ms = HAPTICS_TICK_DURATION_MS,
				};

				state->move_count = 0;
				(void)haptics_submit_effect(&effect);
			}
		}
		else
		{
			state->x = x;
			state->y = y;
			state->move_count = 0;
		}
	}
	state->touched = touch_active;

	(void)ibex_setting_get(right ? SETTING_RIGHT_TRACKPAD_CLICK_PRESSURE
	                             : SETTING_LEFT_TRACKPAD_CLICK_PRESSURE,
	                       &click_pressure);
	if(click_pressure != -1 && pressure_active != state->pressure_active)
	{
		struct haptics_effect effect = {
			.type = HAPTICS_EFFECT_CLICK,
			.channels = channel,
			.stock = sc26re_cfg_get(SC26RE_CFG_HAPTIC_STOCK) != 0,
			.gain_db = HAPTICS_LIZARD_CLICK_GAIN_DB,
			.duration_ms = HAPTICS_CLICK_DURATION_MS,
		};

		(void)haptics_submit_effect(&effect);
	}
	state->pressure_active = pressure_active;
}

static int haptics_call_backend_effect(const struct haptics_effect *effect)
{
	int err = haptics_backend_effect(effect);

	atomic_inc(&haptics_backend_calls);
	atomic_set(&haptics_last_backend_err, err);
	if(err && err != -ENOTSUP)
	{
		atomic_inc(&haptics_backend_errors);
		LOG_DBG("haptics backend command failed: %d", err);
	}
	return err;
}

static int haptics_submit_pcm_config(uint8_t channels, uint8_t pcm_format)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_PCM_CONFIG,
		.channels = channels,
		.pcm_format = pcm_format,
	};

	return haptics_submit_effect(&command);
}

#if CONFIG_IBEX_HAPTICS_PCM_DEBUG_IN_QUAT
extern atomic_t haptics_pcm_overflow_bytes;
extern atomic_t haptics_pcm_underruns;
static atomic_t pcm_dbg_rx_bytes;
static atomic_t pcm_dbg_drops;
#define PCM_DBG_RX(n) atomic_add(&pcm_dbg_rx_bytes, (atomic_val_t)(n))
#define PCM_DBG_DROP(err) do { if((err) == -EBUSY) atomic_inc(&pcm_dbg_drops); } while(0)

void haptics_debug_quat(struct controller_report *report)
{
	static int64_t window_start;
	static int16_t out[4];
	static atomic_val_t base[4];
	int64_t now = k_uptime_get();
	atomic_val_t cur[4] = { atomic_get(&pcm_dbg_rx_bytes), atomic_get(&pcm_dbg_drops),
	                        atomic_get(&haptics_pcm_overflow_bytes),
	                        atomic_get(&haptics_pcm_underruns) };

	if(now - window_start >= 1000)
	{
		for(int i = 0; i < 4; ++i)
		{
			out[i] = (int16_t)CLAMP(cur[i] - base[i], 0, INT16_MAX);
			base[i] = cur[i];
		}
		window_start = now;
	}
	{
		int16_t gain = 0, amp = 0;

		(void)ibex_setting_get(SETTING_HAPTIC_MASTER_GAIN_DB, &gain);
		(void)ibex_setting_get(SETTING_TEST_CONTROL, &amp);
		report->gyro_quat_w = out[0];
		report->gyro_quat_x = (int16_t)((out[1] + out[2]) & 0x7fff); /* drops + overflow bytes */
		report->gyro_quat_y = (int16_t)(gain * 16 + (amp & 1)); /* master gain dB, amp mode */
		report->gyro_quat_z = out[3];
	}
}
#else
#define PCM_DBG_RX(n) do { } while(0)
#define PCM_DBG_DROP(err) do { } while(0)
#endif

static int haptics_submit_pcm(uint8_t channels, const uint8_t *samples, size_t sample_count)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_PCM_S8,
		.channels = channels,
	};

	if(sample_count == 0)
	{
		return 0;
	}

	command.sample_count = MIN(sample_count, (size_t)HAPTICS_PCM_MAX_SAMPLES);
	memcpy(command.samples, samples, command.sample_count);
	PCM_DBG_RX(command.sample_count);
	{
		int err = haptics_submit_effect(&command);

		PCM_DBG_DROP(err);
		return err;
	}
}

static int haptics_submit_pcm_stereo(const uint8_t *left, const uint8_t *right, size_t sample_count)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_PCM_STEREO,
		.channels = HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1,
	};

	if(sample_count == 0)
	{
		return 0;
	}

	/*
	 * Keep both sides in one queue entry. The I2S renderer has a higher priority than the
	 * PCM worker, so separate entries can wake it after only one side crosses its start
	 * threshold and leave the streams permanently offset.
	 */
	command.sample_count = sample_count;
	memcpy(command.samples, left, command.sample_count);
	memcpy(&command.samples[HAPTICS_PCM_STEREO_MAX_SAMPLES], right, command.sample_count);
	PCM_DBG_RX(2U * command.sample_count);
	{
		int err = haptics_submit_effect(&command);

		PCM_DBG_DROP(err);
		return err;
	}
}

static k_timeout_t haptics_script_timeout(uint16_t delay_ms)
{
	return K_MSEC(delay_ms == 0 ? HAPTICS_SCRIPT_DELAY_ZERO_MS : delay_ms);
}

static int8_t haptics_script_gain(int8_t base_gain_db, const struct haptics_script_step *step)
{
	int gain_db = step->fixed_gain ? step->gain_db : base_gain_db + step->gain_db;

	return (int8_t)CLAMP(gain_db, INT8_MIN, INT8_MAX);
}

static int haptics_script_submit(struct haptics_effect *effect, bool stock)
{
	effect->stock = stock;
	return stock ? haptics_submit_effect_raw(effect) : haptics_submit_effect(effect);
}

static void haptics_script_run_step(uint8_t channel, int8_t gain_db,
                                    const struct haptics_script_step *step, bool stock)
{
	struct haptics_effect effect;
	uint8_t channels = step->channels == HAPTICS_SCRIPT_CURRENT_CHANNEL ? channel : step->channels;

	switch(step->type)
	{
		case HAPTICS_SCRIPT_STEP_NOOP:
			return;
		case HAPTICS_SCRIPT_STEP_PULSE:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_PULSE_PERIODIC,
				.channels = channels,
				.duration_ms = safe_pulse_duration(step->on_us, step->repeat_count),
				.on_us = step->on_us,
				.off_us = step->off_us,
				.repeat_count = step->repeat_count,
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_TONE:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_TONE,
				.channels = channels,
				.gain_db = haptics_script_gain(gain_db, step),
				.frequency_hz = safe_frequency(step->frequency_hz),
				.duration_ms = safe_duration(step->duration_ms),
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_LFO_TONE:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_LFO_TONE,
				.channels = channels,
				.gain_db = haptics_script_gain(gain_db, step),
				.frequency_hz = safe_frequency(step->frequency_hz),
				.duration_ms = safe_duration(step->duration_ms),
				.lfo_frequency_hz = step->lfo_frequency_hz,
				.lfo_depth = step->lfo_depth,
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_LOG_SWEEP:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_LOG_SWEEP,
				.channels = channels,
				.gain_db = haptics_script_gain(gain_db, step),
				.frequency_hz = safe_frequency(step->frequency_hz),
				.end_frequency_hz = safe_frequency(step->end_frequency_hz),
				.duration_ms = safe_duration(step->duration_ms),
				.invert_channels = step->invert_channels,
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_SCREAM:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_SCREAM,
				.channels = channels,
				.gain_db = haptics_script_gain(gain_db, step),
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_MEOW:
			effect = (struct haptics_effect){
				.type = HAPTICS_EFFECT_MEOW,
				.channels = channels,
				.gain_db = haptics_script_gain(gain_db, step),
			};
			(void)haptics_script_submit(&effect, stock);
			return;
		case HAPTICS_SCRIPT_STEP_END:
		default:
			return;
	}
}

static int haptics_start_script_on_channel(uint8_t channel, uint8_t script_id, int8_t gain_db,
                                           bool stock)
{
	struct haptics_script_state *state = NULL;
	const struct haptics_script *script;
	uint16_t delay_ms;
	int err;

	if(script_id == 0 || script_id > ARRAY_SIZE(haptics_scripts))
	{
		LOG_DBG("unknown haptics script %u", script_id);
		return -EINVAL;
	}

	script = &haptics_scripts[script_id - 1];
	if(script->steps == NULL)
	{
		LOG_DBG("unknown haptics script %u", script_id);
		return -EINVAL;
	}

	for(size_t i = 0; i < ARRAY_SIZE(haptics_script_states); ++i)
	{
		if(haptics_script_states[i].channel == channel)
		{
			state = &haptics_script_states[i];
			break;
		}
	}
	if(state == NULL)
	{
		return 0;
	}

	k_mutex_lock(&haptics_script_mutex, K_FOREVER);
	if(state->active)
	{
		k_mutex_unlock(&haptics_script_mutex);
		LOG_DBG("haptics script already active on channel 0x%02x", channel);
		return 0;
	}

	state->script = script;
	state->index = 0;
	state->gain_db = gain_db;
	state->stock = stock;
	state->active = true;
	delay_ms = script->steps[0].delay_ms;
	k_mutex_unlock(&haptics_script_mutex);

	err = k_work_reschedule(&state->work, haptics_script_timeout(delay_ms));
	if(err < 0)
	{
		k_mutex_lock(&haptics_script_mutex, K_FOREVER);
		state->active = false;
		state->script = NULL;
		k_mutex_unlock(&haptics_script_mutex);
	}
	return err < 0 ? err : 0;
}

static int haptics_start_script(uint8_t channels, uint8_t script_id, int8_t gain_db, bool stock)
{
	int first_err = 0;

	if(atomic_get(&haptics_ready) == 0 || atomic_get(&haptics_script_work_ready) == 0)
	{
		return -ENODEV;
	}

	for(size_t i = 0; i < ARRAY_SIZE(haptics_script_states); ++i)
	{
		int err;

		if((channels & haptics_script_states[i].channel) == 0)
		{
			continue;
		}

		err = haptics_start_script_on_channel(haptics_script_states[i].channel, script_id, gain_db,
		                                      stock);
		if(first_err == 0 && err)
		{
			first_err = err;
		}
	}

	return first_err;
}

static void haptics_script_work_handler(struct k_work *work)
{
	struct haptics_script_state *state = CONTAINER_OF(work, struct haptics_script_state, work.work);
	const struct haptics_script_step *step;
	uint8_t channel;
	int8_t gain_db;
	bool stock;
	uint16_t delay_ms;

	k_mutex_lock(&haptics_script_mutex, K_FOREVER);
	if(!state->active || state->script == NULL)
	{
		k_mutex_unlock(&haptics_script_mutex);
		return;
	}

	step = &state->script->steps[state->index];
	if(step->type == HAPTICS_SCRIPT_STEP_END)
	{
		state->active = false;
		state->script = NULL;
		k_mutex_unlock(&haptics_script_mutex);
		return;
	}

	channel = state->channel;
	gain_db = state->gain_db;
	stock = state->stock;
	++state->index;
	delay_ms = state->script->steps[state->index].delay_ms;
	k_mutex_unlock(&haptics_script_mutex);

	haptics_script_run_step(channel, gain_db, step, stock);
	(void)k_work_reschedule(&state->work, haptics_script_timeout(delay_ms));
}

static void haptics_thread_main(void *arg1, void *arg2, void *arg3)
{
	struct k_msgq *msgq = arg1;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for(;;)
	{
		struct haptics_effect command;

		k_msgq_get(msgq, &command, K_FOREVER);
		(void)haptics_call_backend_effect(&command);
	}
}

static int handle_haptic_rumble(const uint8_t *data, size_t len, bool log);

/* Xbox 360 output: the game's rumble (0..255 per motor) on the controller's
 * rumble actuators, refreshed while it lasts (each rumble burst is 100 ms) */
static uint8_t xi_rumble[2];
static void xi_rumble_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(xi_rumble_work, xi_rumble_work_fn);

static void xi_rumble_play(void)
{
	uint8_t d[HID_RUMBLE_OUTPUT_REPORT_BYTES] = { 0 };

	sys_put_le16(0x8000, &d[1]);                              /* intensity: base gain */
	sys_put_le16((uint16_t)(xi_rumble[0] * 257U), &d[3]);    /* left = big motor */
	sys_put_le16((uint16_t)(xi_rumble[1] * 257U), &d[6]);    /* right = small motor */
	(void)handle_haptic_rumble(d, sizeof(d) - 1U, false);
}

static void xi_rumble_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if(xi_rumble[0] || xi_rumble[1])
	{
		xi_rumble_play();
		(void)k_work_reschedule(&xi_rumble_work, K_MSEC(80));
	}
}

void haptics_xinput_rumble(uint8_t big, uint8_t small)
{
	bool was = xi_rumble[0] || xi_rumble[1];

	xi_rumble[0] = big;
	xi_rumble[1] = small;
	xi_rumble_play();
	if(big || small)
	{
		(void)k_work_reschedule(&xi_rumble_work, K_MSEC(80));
	}
	else if(was)
	{
		(void)k_work_cancel_delayable(&xi_rumble_work);
	}
}

static const char *haptics_report_name(uint8_t report_id)
{
	switch(report_id)
	{
		case ID_OUT_REPORT_HAPTIC_RUMBLE:
			return "rumble";
		case ID_OUT_REPORT_HAPTIC_PULSE:
			return "pulse";
		case ID_OUT_REPORT_HAPTIC_COMMAND:
			return "command";
		case ID_OUT_REPORT_HAPTIC_LFO_TONE:
			return "lfo_tone";
		case ID_OUT_REPORT_HAPTIC_LOG_SWEEP:
			return "log_sweep";
		case ID_OUT_REPORT_HAPTIC_SCRIPT:
			return "script";
		case VALVE_HAPTIC_REPORT_CLASS:
			return "class";
		case VALVE_HAPTIC_REPORT_PCM_MONO:
			return "pcm_mono";
		case VALVE_HAPTIC_REPORT_PCM_STEREO:
			return "pcm_stereo";
		case VALVE_HAPTIC_REPORT_PCM_MONO_WITH_LENGTH:
			return "pcm_mono_len";
		case VALVE_HAPTIC_REPORT_GYRO_BIAS:
			return "gyro_bias";
		default:
			return "?";
	}
}

static const char *haptics_command_name(uint8_t command)
{
	switch(command)
	{
		case HAPTIC_TYPE_OFF:
			return "off";
		case HAPTIC_TYPE_TICK:
			return "tick";
		case HAPTIC_TYPE_CLICK:
			return "click";
		case HAPTIC_TYPE_TONE:
			return "tone";
		case HAPTIC_TYPE_RUMBLE:
			return "rumble";
		case HAPTIC_TYPE_NOISE:
			return "noise";
		case HAPTIC_TYPE_SCRIPT:
			return "script";
		case HAPTIC_TYPE_LOG_SWEEP:
			return "log_sweep";
		default:
			return "?";
	}
}

static bool haptics_take_report_log_slot(void)
{
	atomic_val_t old = atomic_inc(&haptics_report_log_count);

	if(old == HAPTICS_REPORT_LOG_LIMIT)
	{
		LOG_INF("haptics output logging suppressed after %u reports", HAPTICS_REPORT_LOG_LIMIT);
	}
	return old < HAPTICS_REPORT_LOG_LIMIT;
}

static void haptics_log_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	LOG_INF("haptics output 0x%02x %s len=%u", report_id, haptics_report_name(report_id), len);
	if(len > 0)
	{
		LOG_HEXDUMP_INF(data, MIN(len, (size_t)HAPTICS_REPORT_HEXDUMP_BYTES), "haptics payload");
	}
}

static int handle_haptic_rumble(const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;
	uint16_t intensity;
	uint16_t left_speed;
	uint16_t right_speed;
	int base_gain_db;
	int first_err = 0;
	int err;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_RUMBLE_OUTPUT_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	intensity = sys_get_le16(&data[1]);
	left_speed = sys_get_le16(&data[3]);
	right_speed = sys_get_le16(&data[6]);
	base_gain_db = rumble_base_gain_db(intensity);
	if(log)
	{
		LOG_INF("haptics rumble type=%u intensity=%u left_speed=%u left_gain=%d "
		        "right_speed=%u right_gain=%d",
		        data[0], intensity, left_speed, (int8_t)data[5], right_speed, (int8_t)data[8]);
	}

	if(right_speed == 0)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_STOP,
			.channels = HAPTICS_CHANNEL_RIGHT_1,
		};
	}
	else
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_RANDOM_LFO,
			.channels = HAPTICS_CHANNEL_RIGHT_1,
			.gain_db = clamp_gain_db((int8_t)data[8] + base_gain_db),
			.frequency_hz = HAPTICS_RUMBLE_CARRIER_FREQUENCY_HZ,
			.duration_ms = HAPTICS_RUMBLE_DURATION_MS,
			.lfo_frequency_hz =
			    rumble_modulation_rate_hz(right_speed, HAPTICS_RUMBLE_RIGHT_RANDOM_RATE_MIN_HZ,
			                              HAPTICS_RUMBLE_RIGHT_RANDOM_RATE_RANGE_HZ),
		};
	}
	err = haptics_submit_effect(&command);
	if(err)
	{
		first_err = err;
	}

	if(left_speed == 0)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_STOP,
			.channels = HAPTICS_CHANNEL_LEFT_1,
		};
	}
	else
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_LFO_TONE,
			.channels = HAPTICS_CHANNEL_LEFT_1,
			.gain_db =
			    clamp_gain_db((int8_t)data[5] + HAPTICS_RUMBLE_LEFT_GAIN_OFFSET_DB + base_gain_db),
			.frequency_hz = HAPTICS_RUMBLE_CARRIER_FREQUENCY_HZ,
			.duration_ms = HAPTICS_RUMBLE_DURATION_MS,
			.lfo_frequency_hz =
			    rumble_modulation_rate_hz(left_speed, HAPTICS_RUMBLE_LEFT_LFO_RATE_MIN_HZ,
			                              HAPTICS_RUMBLE_LEFT_LFO_RATE_RANGE_HZ),
			.lfo_depth = HAPTICS_RUMBLE_LFO_DEPTH,
		};
	}
	err = haptics_submit_effect(&command);
	if(first_err == 0 && err)
	{
		first_err = err;
	}

	return first_err;
}

static int handle_haptic_pulse(const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;
	uint8_t channels;
	uint32_t on_us;
	uint32_t off_us;
	uint32_t repeat_count;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_HAPTIC_PULSE_OUTPUT_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	channels = haptics_redirect_channels(haptics_pulse_channels(data[0]),
	                                     (data[1] | data[2]) != 0, false);
	on_us = sys_get_le16(&data[1]);
	off_us = sys_get_le16(&data[3]);
	repeat_count = sys_get_le16(&data[5]);
	if(log)
	{
		LOG_INF("haptics pulse side=0x%02x channels=%s on_us=%u off_us=%u repeats=%u", data[0],
		        haptics_channels_name(channels), on_us, off_us, repeat_count);
	}
	if(on_us == 0)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_STOP,
			.channels = channels,
		};
		return haptics_submit_effect(&command);
	}
	if(off_us == 0)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_PULSE_ONE_SHOT,
			.channels = channels,
			.gain_db = HAPTICS_PULSE_ONE_SHOT_GAIN_DB,
			.frequency_hz = HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ,
			.duration_ms = HAPTICS_TICK_DURATION_MS,
			.on_us = on_us,
			.repeat_count = repeat_count,
		};
		return haptics_submit_effect(&command);
	}
	if(repeat_count == 3 || repeat_count == 4)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_PULSE_CLICK,
			.channels = channels,
			.gain_db = HAPTICS_PULSE_CLICK_GAIN_DB,
			.frequency_hz = HAPTICS_CLICK_FREQUENCY_HZ,
			.duration_ms = HAPTICS_CLICK_DURATION_MS,
			.on_us = on_us,
			.off_us = off_us,
			.repeat_count = repeat_count,
		};
		return haptics_submit_effect(&command);
	}
	if(repeat_count == 0)
	{
		return 0;
	}

	command = (struct haptics_effect){
		.type = HAPTICS_EFFECT_PULSE_PERIODIC,
		.channels = channels,
		.duration_ms = safe_pulse_duration(on_us, repeat_count),
		.on_us = on_us,
		.off_us = off_us,
		.repeat_count = repeat_count,
	};
	return haptics_submit_effect(&command);
}

#if CONFIG_IBEX_HAPTICS_GYRO_GRIP_LEVELS
/* Steam's Rotational Haptics Low/Medium/High -> fixed grip levels (dB re full scale). */
static int8_t gyro_grip_level_db(int8_t steam_db)
{
	static const int8_t src[3] = { CONFIG_IBEX_HAPTICS_GYRO_STEAM_LOW_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_STEAM_MEDIUM_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_STEAM_HIGH_DB };
	static const int8_t dst[3] = { CONFIG_IBEX_HAPTICS_GYRO_GRIP_LOW_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_GRIP_MEDIUM_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_GRIP_HIGH_DB };
	int best = 0;

	for(int i = 1; i < 3; ++i)
	{
		if(abs(steam_db - src[i]) < abs(steam_db - src[best]))
		{
			best = i;
		}
	}
	/* the grip tick waveform is baked at CONFIG_IBEX_HAPTICS_GRIP_TICK_GAIN_DB */
	return (int8_t)CLAMP(dst[best] - CONFIG_IBEX_HAPTICS_GRIP_TICK_GAIN_DB, -24, 24);
}
#endif

static bool is_gyro_level(int8_t steam_db)
{
	return steam_db == CONFIG_IBEX_HAPTICS_GYRO_STEAM_LOW_DB ||
	       steam_db == CONFIG_IBEX_HAPTICS_GYRO_STEAM_MEDIUM_DB ||
	       steam_db == CONFIG_IBEX_HAPTICS_GYRO_STEAM_HIGH_DB;
}

#if CONFIG_IBEX_HAPTICS_GYRO_GRIP_LEVELS
static bool is_gyro_bump(int8_t steam_db)
{
	static const int8_t src[3] = { CONFIG_IBEX_HAPTICS_GYRO_STEAM_LOW_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_STEAM_MEDIUM_DB,
	                               CONFIG_IBEX_HAPTICS_GYRO_STEAM_HIGH_DB };
	bool level = false;

#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	if((int32_t)(atomic_get(&gyro_haptic_until_ms) - (int32_t)k_uptime_get_32()) <= 0)
	{
		return false;
	}
#endif
	for(int i = 0; i < 3; ++i)
	{
		level |= steam_db == src[i];
	}
	return level;
}
#endif

/* where a haptic command from the PC plays: channels, -1 = dropped */
static int haptic_command_route(uint8_t side, bool gyro_tick)
{
	uint8_t channels;

	channels = haptics_command_channels(side);
	/* the firmware plays its own rotational haptics (gm_rot_haptic): Steam's are dropped, but
	 * not on a trackpad the finger is moving on (Steam's trackpad haptics have the same gains) */
	if(gyro_tick && sc26re_cfg_get(SC26RE_CFG_GM_ROT_HAPTIC) > 0 &&
	   (int32_t)(atomic_get(&gyro_haptic_until_ms) - (int32_t)k_uptime_get_32()) > 0)
	{
		channels &= pads_in_use();
		if(channels == 0)
		{
			return -1;
		}
	}
	/* v51.4 test 7: a command aimed at a trackpad while its trigger moves counts as a
	 * trigger haptic too (Steam sends trigger feedback as commands, not only as pulses) */
	return haptics_redirect_channels(channels, !gyro_tick, gyro_tick);
}

#ifdef CONFIG_IBEX_HWTEST
/* firmware test: where a command would play with the given state, without playing it. state: 1 a
 * finger moving on the right trackpad, 2 resting there, 4 the controller turning, 8 the right
 * trigger pulled. Nothing else runs meanwhile, and the real state is put back. */
int haptics_hwtest_route(uint8_t state, uint8_t side, bool gyro_tick)
{
	k_sched_lock();
	int32_t now = (int32_t)k_uptime_get_32();
	atomic_val_t t = atomic_get(&trackpad_touched[1]), m = atomic_get(&pad_moved_ms[1]);
	atomic_val_t g = atomic_get(&gyro_haptic_until_ms), r = atomic_get(&trigger_haptic_until_ms[1]);
	bool pend = trigger_redirect_pending, both = split_both_pending;
	uint8_t hl_was = hl_out;
	int c;

	atomic_set(&trackpad_touched[1], (state & 3U) != 0U ? 1 : 0);
	atomic_set(&pad_moved_ms[1], (state & 1U) != 0U ? now : now - 2000);
	atomic_set(&gyro_haptic_until_ms, (state & 4U) != 0U ? now + 100 : now - 1);
	atomic_set(&trigger_haptic_until_ms[1], (state & 8U) != 0U ? now + 100 : now - 1);
	c = haptic_command_route(side, gyro_tick);
	atomic_set(&trackpad_touched[1], t);
	atomic_set(&pad_moved_ms[1], m);
	atomic_set(&gyro_haptic_until_ms, g);
	atomic_set(&trigger_haptic_until_ms[1], r);
	trigger_redirect_pending = pend;
	split_both_pending = both;
	hl_out = hl_was;
	k_sched_unlock();
	return c;
}
#endif

static int handle_haptic_command(const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;
	uint8_t channels;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_HAPTIC_COMMAND_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	{
		bool gyro_tick = data[1] == HAPTIC_TYPE_TICK && is_gyro_level((int8_t)data[2]);

		int c = haptic_command_route(data[0], gyro_tick);

		if(c < 0)
		{
			return 0;
		}
		channels = (uint8_t)c;
	}
	if(log)
	{
		LOG_INF("haptics command side=0x%02x channels=%s command=%u %s gain_db=%d", data[0],
		        haptics_channels_name(channels), data[1], haptics_command_name(data[1]),
		        (int8_t)data[2]);
	}
	switch(data[1])
	{
		case HAPTIC_TYPE_OFF:
			command = (struct haptics_effect){
				.type = HAPTICS_EFFECT_STOP,
				.channels = channels,
			};
			return haptics_submit_effect(&command);
		case HAPTIC_TYPE_TICK:
			command = (struct haptics_effect){
				.type = HAPTICS_EFFECT_TICK,
				.channels = channels,
				.gain_db = (int8_t)data[2],
				.frequency_hz = HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ,
				.duration_ms = HAPTICS_TICK_DURATION_MS,
			};
#if CONFIG_IBEX_HAPTICS_GYRO_GRIP_LEVELS
			/*
			 * Steam's rotational bumps are TICK commands at -9/-6/-3 dB (Low/Medium/High)
			 * while the controller turns. Every tick on a grip gets one of the fixed levels;
			 * only ticks that are not gyro bumps get the trigger boost on top.
			 */
			if((channels & (HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1)) != 0 &&
			   (channels & (HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0)) == 0)
			{
				command.gain_db = gyro_grip_level_db((int8_t)data[2]);
				if(is_gyro_bump((int8_t)data[2]))
				{
					trigger_redirect_pending = false; /* gyro bump: no trigger boost */
				}
			}
#endif
			return haptics_submit_effect(&command);
		case HAPTIC_TYPE_CLICK:
			command = (struct haptics_effect){
				.type = HAPTICS_EFFECT_CLICK,
				.channels = channels,
				.gain_db = (int8_t)data[2],
				.frequency_hz = HAPTICS_CLICK_FREQUENCY_HZ,
				.duration_ms = HAPTICS_CLICK_DURATION_MS,
			};
			return haptics_submit_effect(&command);
		default:
			return -EINVAL;
	}
}

static int handle_haptic_lfo_tone(const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;
	uint8_t channels;
	uint16_t frequency_hz;
	uint16_t duration_ms;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_HAPTIC_LFO_TONE_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	channels = haptics_redirect_channels(haptics_command_channels(data[0]), true, false);
	frequency_hz = sys_get_le16(&data[2]);
	duration_ms = MIN(sys_get_le16(&data[4]), HAPTICS_HOST_MAX_DURATION_MS);
	if(log)
	{
		LOG_INF("haptics lfo_tone side=0x%02x channels=%s gain_db=%d freq=%u duration_ms=%u "
		        "lfo_freq=%u lfo_depth=%u",
		        data[0], haptics_channels_name(channels), (int8_t)data[1], frequency_hz,
		        duration_ms, sys_get_le16(&data[6]), data[8]);
	}
	command = (struct haptics_effect){
		.type = HAPTICS_EFFECT_LFO_TONE,
		.channels = channels,
		.gain_db = (int8_t)data[1],
		.frequency_hz = safe_frequency(frequency_hz),
		.duration_ms = duration_ms,
		.lfo_frequency_hz = sys_get_le16(&data[6]),
		.lfo_depth = data[8],
	};
	return haptics_submit_effect(&command);
}

static int handle_haptic_log_sweep(const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;
	uint8_t channels;
	uint16_t duration_ms;
	uint16_t start_frequency_hz;
	uint16_t end_frequency_hz;
	uint8_t invert_channels = 0;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_HAPTIC_LOG_SWEEP_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	channels = haptics_redirect_channels(haptics_command_channels(data[0]), true, false);
	duration_ms = MIN(sys_get_le16(&data[2]), HAPTICS_HOST_MAX_DURATION_MS);
	start_frequency_hz = sys_get_le16(&data[4]);
	end_frequency_hz = sys_get_le16(&data[6]);
	if((data[0] & 0x7f) == 6)
	{
		invert_channels = HAPTICS_CHANNEL_RIGHT_0;
	}
	else if((data[0] & 0x7f) == 7)
	{
		invert_channels = HAPTICS_CHANNEL_RIGHT_1;
	}
	if(log)
	{
		LOG_INF("haptics log_sweep side=0x%02x channels=%s gain_db=%d duration_ms=%u "
		        "start_freq=%u end_freq=%u",
		        data[0], haptics_channels_name(channels), (int8_t)data[1], duration_ms,
		        start_frequency_hz, end_frequency_hz);
	}
	command = (struct haptics_effect){
		.type = HAPTICS_EFFECT_LOG_SWEEP,
		.channels = channels,
		.gain_db = (int8_t)data[1],
		.frequency_hz = safe_frequency(start_frequency_hz),
		.end_frequency_hz = safe_frequency(end_frequency_hz),
		.duration_ms = duration_ms,
		.invert_channels = invert_channels,
	};
	return haptics_submit_effect(&command);
}

static int handle_haptic_script(const uint8_t *data, size_t len, bool log)
{
	uint8_t channels;

	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(HID_HAPTIC_SCRIPT_REPORT_BYTES))
	{
		return -EMSGSIZE;
	}

	channels = haptics_redirect_channels(haptics_command_channels(data[0]), true, false);
	if(log)
	{
		LOG_INF("haptics script side=0x%02x channels=%s script_id=%u gain_db=%d", data[0],
		        haptics_channels_name(channels), data[1], (int8_t)data[2]);
	}
	(void)haptics_start_script(channels, data[1], (int8_t)data[2], false);
	return 0;
}

static const char *haptics_stream_channel_name(uint8_t channel)
{
	switch(channel)
	{
		case 0:
			return "left0";
		case 1:
			return "right0";
		case 2:
			return "left1";
		case 3:
			return "right1";
		default:
			return "?";
	}
}

static uint8_t haptics_stream_channel_mask(uint8_t channel)
{
	switch(channel)
	{
		case 0:
			return HAPTICS_CHANNEL_LEFT_0;
		case 1:
			return HAPTICS_CHANNEL_RIGHT_0;
		case 2:
			return HAPTICS_CHANNEL_LEFT_1;
		case 3:
			return HAPTICS_CHANNEL_RIGHT_1;
		default:
			return 0;
	}
}

static const char *haptics_pcm_route_name(uint8_t selector)
{
	switch(selector)
	{
		case 0:
			return "left1";
		case 2:
		case 0x80:
			return "secondary";
		case 3:
			return "left0";
		case 4:
			return "right1";
		case 5:
			return "primary";
		default:
			return "none";
	}
}

static uint8_t haptics_pcm_route_channels(uint8_t selector)
{
	switch(selector)
	{
		case 0:
			return HAPTICS_CHANNEL_LEFT_1;
		case 2:
		case 0x80:
			return HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1;
		case 3:
			return HAPTICS_CHANNEL_LEFT_0;
		case 4:
			return HAPTICS_CHANNEL_RIGHT_1;
		case 5:
			return HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0;
		default:
			return 0;
	}
}

static int handle_haptic_stream_op(uint8_t channel, const uint8_t *data, size_t len, bool log)
{
	struct haptics_effect command;

	if(len == 0)
	{
		return -EINVAL;
	}
	if(data[0] == 2 && len < 3)
	{
		return -EINVAL;
	}
	if(log)
	{
		LOG_INF("haptics stream channel=%s op=%u arg=%u", haptics_stream_channel_name(channel),
		        data[0], len > 2 ? data[2] : 0);
	}
	if(data[0] == 1)
	{
		command = (struct haptics_effect){
			.type = HAPTICS_EFFECT_STOP_PCM,
			.channels = haptics_stream_channel_mask(channel),
		};
		return haptics_submit_effect(&command);
	}
	if(data[0] == 2)
	{
		return haptics_submit_pcm_config(haptics_stream_channel_mask(channel), data[2]);
	}
	return 0;
}

static int handle_haptic_class(const uint8_t *data, size_t len, bool log)
{
	if(len < 2)
	{
		return -EMSGSIZE;
	}

	switch(data[1])
	{
		case 1:
		case 0x40:
			return handle_haptic_stream_op(3, data, len, log);
		case 2:
		case 0x80:
			(void)handle_haptic_stream_op(3, data, len, log);
			return handle_haptic_stream_op(2, data, len, log);
		case 3:
			return handle_haptic_stream_op(0, data, len, log);
		case 4:
			return handle_haptic_stream_op(1, data, len, log);
		case 5:
			(void)handle_haptic_stream_op(1, data, len, log);
			return handle_haptic_stream_op(0, data, len, log);
		default:
			return data[1] == 0 ? handle_haptic_stream_op(2, data, len, log) : 0;
	}
}

static int handle_haptic_pcm_route(const uint8_t *data, size_t len, bool log)
{
	uint8_t channels;

	if(len == 0)
	{
		return -EMSGSIZE;
	}
	channels = haptics_pcm_route_channels(data[0]);
	if(log)
	{
		LOG_INF("haptics pcm_route selector=0x%02x channels=%s samples=%u", data[0],
		        haptics_pcm_route_name(data[0]), len - 1);
	}
	if(len == 1 || channels == 0)
	{
		return 0;
	}
	return haptics_submit_pcm(channels, &data[1], len - 1);
}

static int handle_haptic_pcm_mono_with_length(const uint8_t *data, size_t len, bool log)
{
	uint8_t payload_len;

	if(len == 0)
	{
		return -EINVAL;
	}

	payload_len = data[0];
	if(payload_len + 2U > len)
	{
		return -EINVAL;
	}
	return handle_haptic_pcm_route(&data[1], payload_len + 1U, log);
}

static int handle_haptic_pcm_stereo(const uint8_t *data, size_t len, bool log)
{
	uint8_t sample_count;

	if(len == 0)
	{
		return -EMSGSIZE;
	}
	sample_count = data[0];
	if(log)
	{
		LOG_INF("haptics pcm_stereo samples=%u", sample_count);
	}
	if(sample_count > VALVE_HAPTIC_PCM_STEREO_SAMPLES)
	{
		return -EINVAL;
	}

	if((size_t)sample_count + 32U > len)
	{
		return -EMSGSIZE;
	}

	return haptics_submit_pcm_stereo(&data[1], &data[32], sample_count);
}

#if CONFIG_IBEX_HAPTICS_DEBUG_IN_QUAT
#define HDBG_RING 16
struct hdbg_entry { uint16_t seq; uint8_t id, side, d1, d2, d3, flags; };
static struct hdbg_entry hdbg_ring[HDBG_RING];
static uint16_t hdbg_seq;
static uint32_t hdbg_out;
static struct k_spinlock hdbg_lock;

static uint8_t hdbg_flags(void)
{
	uint8_t f = 0;
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS || CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	int32_t now = (int32_t)k_uptime_get_32();

	f |= atomic_get(&trackpad_touched[0]) ? BIT(2) : 0;
	f |= atomic_get(&trackpad_touched[1]) ? BIT(3) : 0;
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS
	f |= (int32_t)(atomic_get(&trigger_haptic_until_ms[0]) - now) > 0 ? BIT(0) : 0;
	f |= (int32_t)(atomic_get(&trigger_haptic_until_ms[1]) - now) > 0 ? BIT(1) : 0;
#endif
#if CONFIG_IBEX_HAPTICS_GYRO_ON_GRIPS
	f |= (int32_t)(atomic_get(&gyro_haptic_until_ms) - now) > 0 ? BIT(4) : 0;
#endif
#endif
	return f;
}

static void hdbg_record(uint8_t id, const uint8_t *data, size_t len)
{
	k_spinlock_key_t key = k_spin_lock(&hdbg_lock);
	struct hdbg_entry *e = &hdbg_ring[hdbg_seq % HDBG_RING];

	e->seq = ++hdbg_seq;
	e->id = id;
	e->side = len > 0 ? data[0] : 0xff;
	e->d1 = len > 1 ? data[1] : 0;
	e->d2 = len > 2 ? data[2] : 0;
	e->d3 = len > 3 ? data[3] : 0;
	e->flags = hdbg_flags();
	k_spin_unlock(&hdbg_lock, key);
}

/* feature reports (Steam -> controller commands) share the ring, flagged with bit 7 */
void haptics_debug_note_feature(const uint8_t *request, size_t len)
{
	if(len == 0)
	{
		return;
	}
	/* SET_SETTINGS carries several (reg, lo, hi) triplets: log each one */
	if(request[0] == 0x87 && len >= 5)
	{
		size_t body = MIN((size_t)request[1], len - 2);

		for(size_t off = 0; off + 3 <= body; off += 3)
		{
			uint8_t tmp[4] = { request[1], request[2 + off], request[3 + off],
			                   request[4 + off] };

			hdbg_record(0x87, tmp, sizeof(tmp));
			k_spinlock_key_t key = k_spin_lock(&hdbg_lock);
			hdbg_ring[(hdbg_seq - 1) % HDBG_RING].flags |= 0x80;
			k_spin_unlock(&hdbg_lock, key);
		}
		return;
	}
	hdbg_record(request[0], &request[1], len - 1);
	k_spinlock_key_t key = k_spin_lock(&hdbg_lock);
	hdbg_ring[(hdbg_seq - 1) % HDBG_RING].flags |= 0x80;
	k_spin_unlock(&hdbg_lock, key);
}

void haptics_debug_quat(struct controller_report *report)
{
	k_spinlock_key_t key = k_spin_lock(&hdbg_lock);
	const struct hdbg_entry *e = &hdbg_ring[hdbg_out++ % HDBG_RING];

	report->gyro_quat_w = (int16_t)e->seq;
	report->gyro_quat_x = (int16_t)(e->id | (e->side << 8));
	report->gyro_quat_y = (int16_t)(e->d1 | (e->d2 << 8));
	report->gyro_quat_z = (int16_t)(e->d3 | (e->flags << 8));
	k_spin_unlock(&hdbg_lock, key);
}
#endif

static int haptics_dispatch(uint8_t report_id, const uint8_t *data, size_t len, bool log);

int haptics_handle_output_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	bool log;

	if(data == NULL)
	{
		return -EINVAL;
	}

	if(report_id == 0 && len > 0)
	{
		report_id = *data++;
		len--;
	}
	atomic_inc(&haptics_reports_seen);
	atomic_set(&haptics_last_report_id, report_id);
#if CONFIG_IBEX_HAPTICS_DEBUG_IN_QUAT
	hdbg_record(report_id, data, len);
#endif
	log = haptics_take_report_log_slot();
	if(log)
	{
		haptics_log_report(report_id, data, len);
	}

	{
		int r;
		int32_t now = (int32_t)k_uptime_get_32();
		size_t k = hl_seq % HL_N;

		hl_out = 0xFF;
		r = haptics_dispatch(report_id, data, len, log);
		hl[k].seq = ++hl_seq; hl[k].id = report_id;
		hl[k].side = len > 0 ? data[0] : 0; hl[k].d1 = len > 1 ? data[1] : 0; hl[k].d2 = len > 2 ? data[2] : 0;
#if CONFIG_IBEX_HAPTICS_TRIGGERS_ON_GRIPS
		hl[k].flags = ((int32_t)(atomic_get(&trigger_haptic_until_ms[0]) - now) > 0 ? 1 : 0) |
		              ((int32_t)(atomic_get(&trigger_haptic_until_ms[1]) - now) > 0 ? 2 : 0) |
		              (atomic_get(&trackpad_touched[0]) ? 4 : 0) | (atomic_get(&trackpad_touched[1]) ? 8 : 0) |
		              ((int32_t)(atomic_get(&gyro_haptic_until_ms) - now) > 0 ? 16 : 0) | (r ? 128 : 0);
#else
		ARG_UNUSED(now);
		hl[k].flags = r ? 128 : 0;
#endif
		hl[k].out = hl_out;
		return r;
	}
}

/* "Stock haptics": the PC's haptics exactly as Valve's firmware (OFW 6B19C043) plays them: where
 * Steam sends them, at its strength, with nothing moved, boosted, replaced or shortened. Our own
 * haptics (remapper, gyro mouse, sounds) do not come this way. */
static bool haptics_stock_on(void)
{
	return sc26re_cfg_get(SC26RE_CFG_HAPTIC_STOCK) != 0;
}

static int stock_submit(struct haptics_effect *effect)
{
	effect->stock = true;
	hl_out = effect->channels;
	return haptics_submit_effect_raw(effect);
}

static int stock_rumble(const uint8_t *data)
{
	uint16_t left = sys_get_le16(&data[3]);
	uint16_t right = sys_get_le16(&data[6]);
	int16_t offset_db = 0;
	struct hstock_rumble r;
	struct haptics_effect command;

	(void)ibex_setting_get(HAPTICS_SETTING_RUMBLE_GAIN_DB_OFFSET, &offset_db);
	r = hstock_rumble(sys_get_le16(&data[1]), left, right, offset_db);
	command = (struct haptics_effect){
		.type = right ? HAPTICS_EFFECT_RANDOM_LFO : HAPTICS_EFFECT_STOP,
		.channels = HAPTICS_CHANNEL_RIGHT_1,
		.gain_db = r.right_gain_db,
		.frequency_hz = 50,
		.duration_ms = 500,
		.lfo_frequency_hz = r.right_rate_hz,
	};
	(void)stock_submit(&command);
	command = (struct haptics_effect){
		.type = left ? HAPTICS_EFFECT_LFO_TONE : HAPTICS_EFFECT_STOP,
		.channels = HAPTICS_CHANNEL_LEFT_1,
		.gain_db = r.left_gain_db,
		.frequency_hz = 50,
		.duration_ms = 500,
		.lfo_frequency_hz = r.left_rate_hz,
		.lfo_depth = 100,
	};
	(void)stock_submit(&command);
	return 0;
}

static int stock_pulse(const uint8_t *data)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_PULSE_PERIODIC,
		.channels = haptics_pulse_channels(data[0]),
		.on_us = sys_get_le16(&data[1]),
		.off_us = sys_get_le16(&data[3]),
		.repeat_count = sys_get_le16(&data[5]),
	};

	if(command.on_us == 0)
	{
		command.type = HAPTICS_EFFECT_STOP;
	}
	else if(command.off_us == 0)
	{
		command.type = HAPTICS_EFFECT_TICK;
		command.gain_db = 2;
	}
	else if(command.repeat_count == 3 || command.repeat_count == 4)
	{
		command.type = HAPTICS_EFFECT_CLICK;
		command.gain_db = 4;
	}
	else if(command.repeat_count == 0)
	{
		return 0;
	}
	(void)stock_submit(&command);
	return 0;
}

/* -ENOTSUP = not one of these: PCM streams go the usual way, which is Valve's already */
static int stock_dispatch(uint8_t report_id, const uint8_t *data, size_t len)
{
	struct haptics_effect command = { 0 };
	size_t need = report_id == ID_OUT_REPORT_HAPTIC_RUMBLE      ? HID_RUMBLE_OUTPUT_REPORT_BYTES
	              : report_id == ID_OUT_REPORT_HAPTIC_PULSE     ? HID_HAPTIC_PULSE_OUTPUT_REPORT_BYTES
	              : report_id == ID_OUT_REPORT_HAPTIC_COMMAND   ? HID_HAPTIC_COMMAND_REPORT_BYTES
	              : report_id == ID_OUT_REPORT_HAPTIC_LFO_TONE  ? HID_HAPTIC_LFO_TONE_REPORT_BYTES
	              : report_id == ID_OUT_REPORT_HAPTIC_LOG_SWEEP ? HID_HAPTIC_LOG_SWEEP_REPORT_BYTES
	              : report_id == ID_OUT_REPORT_HAPTIC_SCRIPT    ? HID_HAPTIC_SCRIPT_REPORT_BYTES
	                                                            : 0;

	if(need == 0)
	{
		return -ENOTSUP;
	}
	if(len < HAPTICS_REPORT_PAYLOAD_BYTES(need))
	{
		return -EMSGSIZE;
	}
	command.channels = haptics_command_channels(data[0]);
	switch(report_id)
	{
		case ID_OUT_REPORT_HAPTIC_RUMBLE:
			return stock_rumble(data);
		case ID_OUT_REPORT_HAPTIC_PULSE:
			return stock_pulse(data);
		case ID_OUT_REPORT_HAPTIC_COMMAND:
			if(command.channels == 0)
			{
				return 0;
			}
			if(data[1] > HAPTIC_TYPE_CLICK)
			{
				return -EINVAL;
			}
			command.type = data[1] == HAPTIC_TYPE_OFF    ? HAPTICS_EFFECT_STOP
			               : data[1] == HAPTIC_TYPE_TICK ? HAPTICS_EFFECT_TICK
			                                             : HAPTICS_EFFECT_CLICK;
			command.gain_db = (int8_t)data[2];
			break;
		case ID_OUT_REPORT_HAPTIC_LFO_TONE:
			command.type = HAPTICS_EFFECT_LFO_TONE;
			command.gain_db = (int8_t)data[1];
			command.frequency_hz = sys_get_le16(&data[2]);
			command.duration_ms = sys_get_le16(&data[4]);
			command.lfo_frequency_hz = sys_get_le16(&data[6]);
			command.lfo_depth = data[8];
			break;
		case ID_OUT_REPORT_HAPTIC_LOG_SWEEP:
			command.type = HAPTICS_EFFECT_LOG_SWEEP;
			command.gain_db = (int8_t)data[1];
			command.duration_ms = sys_get_le16(&data[2]);
			command.frequency_hz = sys_get_le16(&data[4]);
			command.end_frequency_hz = sys_get_le16(&data[6]);
			command.invert_channels = (data[0] & 0x7f) == 6   ? HAPTICS_CHANNEL_RIGHT_0
			                          : (data[0] & 0x7f) == 7 ? HAPTICS_CHANNEL_RIGHT_1
			                                                  : 0;
			break;
		default:
			(void)haptics_start_script(command.channels, data[1], (int8_t)data[2], true);
			return 0;
	}
	(void)stock_submit(&command);
	return 0;
}

static int haptics_dispatch(uint8_t report_id, const uint8_t *data, size_t len, bool log)
{
	if(haptics_stock_on())
	{
		int r = stock_dispatch(report_id, data, len);

		if(r != -ENOTSUP)
		{
			return r;
		}
	}
	switch(report_id)
	{
		case ID_OUT_REPORT_HAPTIC_RUMBLE:
			return handle_haptic_rumble(data, len, log);
		case ID_OUT_REPORT_HAPTIC_PULSE:
			return handle_haptic_pulse(data, len, log);
		case ID_OUT_REPORT_HAPTIC_COMMAND:
			return handle_haptic_command(data, len, log);
		case ID_OUT_REPORT_HAPTIC_LFO_TONE:
			return handle_haptic_lfo_tone(data, len, log);
		case ID_OUT_REPORT_HAPTIC_LOG_SWEEP:
			return handle_haptic_log_sweep(data, len, log);
		case ID_OUT_REPORT_HAPTIC_SCRIPT:
			return handle_haptic_script(data, len, log);
		case VALVE_HAPTIC_REPORT_CLASS:
			return handle_haptic_class(data, len, log);
		case VALVE_HAPTIC_REPORT_PCM_MONO:
			return handle_haptic_pcm_route(data, len, log);
		case VALVE_HAPTIC_REPORT_PCM_STEREO:
			return handle_haptic_pcm_stereo(data, len, log);
		case VALVE_HAPTIC_REPORT_PCM_MONO_WITH_LENGTH:
			return handle_haptic_pcm_mono_with_length(data, len, log);
		case VALVE_HAPTIC_REPORT_GYRO_BIAS:
			return 0;
		default:
			return -ENOTSUP;
	}
}

void hardware_haptic_pulse(void)
{
	if(IS_ENABLED(CONFIG_IBEX_HAPTICS_PWM))
	{
		return;
	}
	(void)haptics_submit_pulse();
}

int hardware_haptic_tone(uint32_t frequency_hz, uint32_t duration_ms)
{
	return haptics_submit_tone(frequency_hz, duration_ms);
}

void haptics_get_debug(struct haptics_debug *debug)
{
	if(debug == NULL)
	{
		return;
	}

	*debug = (struct haptics_debug){
		.ready = atomic_get(&haptics_ready) != 0,
		.enabled = haptics_local_enabled(),
		.last_report_id = (uint8_t)atomic_get(&haptics_last_report_id),
		.last_effect_type = (uint8_t)atomic_get(&haptics_last_effect_type),
		.last_effect_channels = (uint8_t)atomic_get(&haptics_last_effect_channels),
		.reports_seen = (uint32_t)atomic_get(&haptics_reports_seen),
		.effects_submitted = (uint32_t)atomic_get(&haptics_effects_submitted),
		.effects_disabled = (uint32_t)atomic_get(&haptics_effects_disabled),
		.effects_no_channel = (uint32_t)atomic_get(&haptics_effects_no_channel),
		.effects_queue_busy = (uint32_t)atomic_get(&haptics_effects_queue_busy),
		.backend_calls = (uint32_t)atomic_get(&haptics_backend_calls),
		.backend_errors = (uint32_t)atomic_get(&haptics_backend_errors),
		.last_submit_err = (int)atomic_get(&haptics_last_submit_err),
		.last_backend_err = (int)atomic_get(&haptics_last_backend_err),
	};
}

int haptics_play_beep(uint16_t frequency_hz, uint16_t duration_ms)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_TONE,
		.channels = HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1,
		.gain_db = -6,
		.frequency_hz = safe_frequency(frequency_hz),
		.duration_ms = safe_duration(duration_ms),
	};

	return haptics_submit_effect(&command);
}

uint8_t haptics_place_channels(int16_t place, uint8_t channels)
{
	uint8_t grips = ((channels & HAPTICS_CHANNEL_LEFT_0) ? HAPTICS_CHANNEL_LEFT_1 : 0) |
	                ((channels & HAPTICS_CHANNEL_RIGHT_0) ? HAPTICS_CHANNEL_RIGHT_1 : 0);
	uint8_t pads = channels & HAPTICS_CHANNELS_PRIMARY;

	switch(place)
	{
		case 1: return channels;
		case 2: return channels | grips;
		default: return (uint8_t)((channels & ~pads) | grips);
	}
}

/* a feedback where a place setting says. "Both" (v51.4 test 11): the grip now, the trackpad 80 ms
 * later. Measured on the controller: the grip output plays, but while the trackpads' amplifier
 * plays too the grip is not felt (its signal ends up on the trackpads); one after the other both
 * are felt. */
static uint8_t both_level, both_channels;

static void both_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	(void)haptics_play_feedback(both_level, both_channels);
}

static K_WORK_DELAYABLE_DEFINE(both_work, both_work_handler);

int haptics_play_feedback_at(uint8_t level, int16_t place, uint8_t pad_channels)
{
	uint8_t grips = (uint8_t)(haptics_place_channels(0, pad_channels) & ~HAPTICS_CHANNELS_PRIMARY);

	if(level == 0U)
	{
		return 0;
	}
	if(place == 2 && grips != 0U)
	{
		both_level = level;
		both_channels = pad_channels & HAPTICS_CHANNELS_PRIMARY;
		(void)k_work_reschedule(&both_work, K_MSEC(80));
		return haptics_play_feedback(level, grips);
	}
	return haptics_play_feedback(level, haptics_place_channels(place, pad_channels));
}

static atomic_t pad_move_owned_ms[2];

void haptics_pad_move_owned(bool right)
{
	atomic_set(&pad_move_owned_ms[right ? 1 : 0], (int32_t)k_uptime_get_32() | 1);
}

static bool pad_move_is_owned(int i)
{
	int32_t t = (int32_t)atomic_get(&pad_move_owned_ms[i]);

	return t != 0 && (int32_t)k_uptime_get_32() - t < 100;
}

int haptics_play_pad_move(uint8_t strength, uint8_t kind, bool right)
{
	/* weak / medium / strong; the stock lizard mode tick is +2 dB */
	static const int8_t tick_db[3] = { -6, -2, 2 };
	static const int8_t edge_db[3] = { -6, -3, 0 };
	struct haptics_effect effect = {
		.type = kind == 2U ? HAPTICS_EFFECT_CLICK : HAPTICS_EFFECT_TICK,
		.channels = right ? HAPTICS_CHANNEL_RIGHT_0 : HAPTICS_CHANNEL_LEFT_0,
		.duration_ms = kind == 2U ? HAPTICS_CLICK_DURATION_MS : HAPTICS_TICK_DURATION_MS,
	};

	if(strength < 1U || strength > 3U)
	{
		return 0;
	}
	effect.gain_db = kind == 2U ? edge_db[strength - 1U]
	                            : (int8_t)(tick_db[strength - 1U] + (kind == 1U ? 4 : 0));
	haptics_pad_move_owned(right);
	return haptics_submit_effect(&effect);
}

/* remapper / gyro feedback: 1 tick, 2 click, 3 strong pulse */
int haptics_play_feedback(uint8_t level, uint8_t channels)
{
	switch(level)
	{
		case 1: return haptics_debug_play_tick(channels);
		case 2: return haptics_debug_play_click(channels);
		/* the button pulse played the tick waveform on the Ibex: "strong" was a tick, weaker than
		 * "click" (up to v51 test 46) */
		case 3: return haptics_debug_play_strong(channels);
		default: return 0;
	}
}

int haptics_debug_play_tick(uint8_t channels)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_TICK,
		.channels = channels,
		.frequency_hz = HAPTICS_DEFAULT_PULSE_FREQUENCY_HZ,
		.duration_ms = HAPTICS_TICK_DURATION_MS,
	};

	return haptics_submit_effect(&command);
}

int haptics_debug_play_click(uint8_t channels)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_CLICK,
		.channels = channels,
		.frequency_hz = HAPTICS_CLICK_FREQUENCY_HZ,
		.duration_ms = HAPTICS_CLICK_DURATION_MS,
	};

	return haptics_submit_effect(&command);
}

int haptics_debug_play_strong(uint8_t channels)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_STRONG_CLICK,
		.channels = channels,
		.gain_db = HAPTICS_STRONG_CLICK_GAIN_DB,
		.frequency_hz = HAPTICS_CLICK_FREQUENCY_HZ,
		.duration_ms = HAPTICS_CLICK_DURATION_MS,
	};

	return haptics_submit_effect(&command);
}

int haptics_debug_play_pulse(uint8_t channels)
{
	struct haptics_effect command = {
		.type = HAPTICS_EFFECT_BUTTON_PULSE,
		.channels = channels,
	};

	return haptics_submit_effect(&command);
}

/* OFW 6AE90BC5 system sounds (0x1e7a8 / 0x452f6), played on the grip actuators with the gain
 * from user/haptic_boot_level (1 = -18 dB, 2 = -12 dB; pairing sounds 1 dB quieter):
 *   power on  USB -> script 1; wireless -> transport 0/2 script 1, transport 1/3 script 2
 *   power off -> script 5, pairing started -> script 8, paired -> script 9 */
int haptics_play_system_sound(enum haptics_system_sound sound)
{
	uint8_t level = valve_settings_haptic_boot_level();
	int8_t gain_db;
	uint8_t script;

	if(!IS_ENABLED(CONFIG_IBEX_HAPTICS_POWER_SOUNDS) || level == 0U)
	{
		return 0;
	}
	gain_db = level == 1U ? -18 : -12;
	switch(sound)
	{
		case HAPTICS_SOUND_POWER_ON:
		{
			uint8_t transport;

			script = 1U;
			if(!transport_usb_attached() && valve_settings_active_wireless_transport(&transport) &&
			   (transport & 1U) != 0U)
			{
				script = 2U;
			}
			break;
		}
		case HAPTICS_SOUND_POWER_OFF:
			script = 5U;
			break;
		case HAPTICS_SOUND_PAIRING:
			script = 8U;
			gain_db -= 1;
			break;
		case HAPTICS_SOUND_PAIRED:
			script = 9U;
			gain_db -= 1;
			break;
		default:
			return -EINVAL;
	}
	return haptics_start_script(HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1, script, gain_db, false);
}

int haptics_play_power_sound(bool on)
{
	return haptics_play_system_sound(on ? HAPTICS_SOUND_POWER_ON : HAPTICS_SOUND_POWER_OFF);
}

/* OFW 6AE90BC5 0x45468: drop easter egg at 0 dB (stock plays it on the left grip only;
 * here on both grips).
 * Stock odds are 48/256 scream and 80/256 meow; here they come from Kconfig. */
int haptics_play_drop_sound(void)
{
	uint32_t roll = sys_rand32_get() % 100U;

	int scream = MAX(sc26re_cfg_get(SC26RE_CFG_DROP_SCREAM), 0);
	int meow = MAX(sc26re_cfg_get(SC26RE_CFG_DROP_MEOW), 0);

	if((int)roll < scream)
	{
		return haptics_start_script(HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1, 16U, 0, false);
	}
	if((int)roll < scream + meow)
	{
		return haptics_start_script(HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1, 17U, 0, false);
	}
	return 0;
}
