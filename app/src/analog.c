/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/voltage_divider.h>
#include <zephyr/drivers/gpio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>

#include "controller.h"

#include "sc26re_cfg.h"
#include "analog.h"
#include "calibration.h"
#include "haptics.h"
#include "ibex_settings_registry.h"
#include "charge_mode.h"
#include "hwtest.h"
#include <math.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(analog);

#define ANALOG_NODE DT_PATH(ibex_analog_inputs)
#define ANALOG_CHANNEL_COUNT 6
#define ANALOG_SAMPLE_COUNT 4
#define ANALOG_POWER_SETTLE_US 200
#define STICK_CENTER_MV 1650
#define STICK_ENDPOINT_MARGIN_PERCENT 2
#define TRIGGER_FULL_SCALE_MV 1650
#define TRIGGER_ENDPOINT_TRIM_PERCENT 2
#define TRIGGER_RANGE_MARGIN_PERCENT 15
#define TRIGGER_CLICK_THRESHOLD_SETTING SETTING_TRIGGER_THRESHOLD_PERCENT
#define TRIGGER_MODE_SETTING 62
static uint8_t trigger_mode_dbg;
#define TRIGGER_CLICK_RELEASE_HYSTERESIS_PERCENT 5

#if CONFIG_IBEX_BATTERY
#define BATTERY_METER_NODE DT_NODELABEL(battery_meter)
#define BATTERY_METER_POWER_SETTLE_US DT_PROP(BATTERY_METER_NODE, power_on_sample_delay_us)
#define BATTERY_METER_MAX_SAMPLES 40
#endif

enum analog_channel
{
	ANALOG_STICK_LEFT_X,
	ANALOG_STICK_LEFT_Y,
	ANALOG_STICK_RIGHT_X,
	ANALOG_PUCK_PILOT = ANALOG_STICK_RIGHT_X,
	ANALOG_STICK_RIGHT_Y,
	ANALOG_TRIGGER_LEFT,
	ANALOG_TRIGGER_RIGHT,
};

static const struct adc_dt_spec analog_channels[] = {
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, stick_left_x),
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, stick_left_y),
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, stick_right_x),
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, stick_right_y),
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, trigger_left),
	ADC_DT_SPEC_GET_BY_NAME(ANALOG_NODE, trigger_right),
};
static const struct gpio_dt_spec analog_enable = GPIO_DT_SPEC_GET(ANALOG_NODE, enable_gpios);
#if CONFIG_IBEX_BATTERY
static const struct voltage_divider_dt_spec battery_meter =
    VOLTAGE_DIVIDER_DT_SPEC_GET(BATTERY_METER_NODE);
static const struct gpio_dt_spec battery_meter_enable =
    GPIO_DT_SPEC_GET(BATTERY_METER_NODE, power_gpios);
#endif
static bool trigger_left_click_latched;
static bool trigger_right_click_latched;

static int16_t trigger_to_report(int32_t sample, const struct trigger_calibration *cal);

/*
 * Direction of a trigger, decided at power-on from where it rests.
 * Valve's factory records are not consistent about the "inverted" byte (seen: left 1, right 0
 * on a controller whose two triggers both read ~1400 mV released and ~570 mV pressed), so a
 * factory record could make a released trigger read 100 %. At boot the triggers are released:
 * the endpoint the trigger sits at during the first 300 ms is taken as "released".
 * A calibration the user makes later (validated at save time) is used as is.
 */
#define TRIGGER_DIR_WARMUP_SAMPLES 500 /* ignore ADC/filter start-up */
#define TRIGGER_DIR_BOOT_SAMPLES (TRIGGER_DIR_WARMUP_SAMPLES + 300)
static int8_t trigger_dir_inverted[2] = { -1, -1 };
static uint16_t trigger_dir_hits[2][2];
static struct trigger_calibration trigger_dir_for[2];
static uint32_t trigger_dir_samples[2];
static bool trigger_dir_decided[2];

static void trigger_apply_direction(int i, int32_t raw, struct trigger_calibration *cal)
{
	if(!calibration_trigger_valid(cal))
	{
		return;
	}
	/*
	 * The physical direction never changes, so once decided it stays for this power cycle,
	 * whatever "inverted" byte a later calibration write carries (Steam's controller settings
	 * re-send calibration records whose flag does not match the hardware).
	 */
	trigger_dir_for[i] = *cal;
	if(trigger_dir_samples[i] < TRIGGER_DIR_BOOT_SAMPLES)
	{
		int32_t lo = MIN(cal->pressed, cal->idle), hi = MAX(cal->pressed, cal->idle);
		int32_t band = (hi - lo) / 8;

		trigger_dir_samples[i]++;
		if(trigger_dir_samples[i] > TRIGGER_DIR_WARMUP_SAMPLES)
		{
			if(raw >= hi - band)
			{
				trigger_dir_hits[i][1]++;
			}
			else if(raw <= lo + band)
			{
				trigger_dir_hits[i][0]++;
			}
		}
		if(trigger_dir_samples[i] == TRIGGER_DIR_BOOT_SAMPLES)
		{
			const uint32_t window = TRIGGER_DIR_BOOT_SAMPLES - TRIGGER_DIR_WARMUP_SAMPLES;

			if(trigger_dir_hits[i][1] > window * 9 / 10)
			{
				trigger_dir_inverted[i] = 1; /* rests high: pressing lowers the voltage */
				trigger_dir_decided[i] = true;
			}
			else if(trigger_dir_hits[i][0] > window * 9 / 10)
			{
				trigger_dir_inverted[i] = 0;
				trigger_dir_decided[i] = true;
			}
			if(trigger_dir_inverted[i] >= 0 && trigger_dir_inverted[i] != (cal->inverted != 0))
			{
				LOG_WRN("%s trigger: calibration direction disagrees with rest position, "
				        "using inverted=%d", i ? "right" : "left", trigger_dir_inverted[i]);
			}
		}
	}
	if(trigger_dir_inverted[i] >= 0)
	{
		cal->inverted = (uint8_t)trigger_dir_inverted[i];
	}
	else
	{
		/* not decided yet (start-up, or trigger held at power-on): the SC2 triggers rest at
		 * the high-voltage end (~1.4 V released, ~0.57 V pressed on both sides) */
		cal->inverted = 1;
	}
}

#if CONFIG_IBEX_TRIGGER_DEBUG_IN_QUAT
static int32_t trg_dbg_raw[2];
static struct trigger_calibration trg_dbg_cal[2];

/* alternates left/right: w = raw mV, x = cal pressed, y = cal idle, z = side<<8 | inverted<<4 | type */
void analog_trigger_debug_quat(struct controller_report *report)
{
	static uint8_t side;

	side ^= 1U;
	report->gyro_quat_w = (int16_t)CLAMP(trg_dbg_raw[side], INT16_MIN, INT16_MAX);
	report->gyro_quat_x = (int16_t)trg_dbg_cal[side].pressed;
	report->gyro_quat_y = (int16_t)trg_dbg_cal[side].idle;
	report->gyro_quat_z = (int16_t)(((trigger_mode_dbg & 3) << 12) | (side << 8) | ((trg_dbg_cal[side].inverted & 0xf) << 4) |
	                                (trigger_dir_decided[side] ? 8 : 0) | (trg_dbg_cal[side].type & 7));
}
#endif

/* Trigger step calibration (port of OFW 6AE90BC5 get_id_set_trigger_step_cal). */
#define TRIGGER_CAL_MIN_SPAN_MV 100

/*
 * Rest auto-zero. Each unit's released trigger sits at a slightly different
 * voltage, and on some units it is far enough from the factory "idle" point
 * that a released trigger reads as partly pressed (in our own scaling and in
 * Steam's, which uses the same records in trigger_mode 1/2). At power-on the
 * resting voltage is learned; afterwards the travel from that rest to the
 * pressed endpoint is stretched onto idle..pressed, so a released trigger
 * always lands exactly on the calibration's idle point (= 0 %).
 */
#define TRIGGER_REST_STABLE_MV 60
static atomic_t triggers_active;

bool analog_triggers_active(void)
{
	return atomic_get(&triggers_active) != 0;
}

static int32_t trigger_rest_sum[2];
static int32_t trigger_rest_min[2] = { INT32_MAX, INT32_MAX };
static int32_t trigger_rest_max[2] = { INT32_MIN, INT32_MIN };
static uint32_t trigger_rest_samples[2];
static int32_t trigger_rest_mv[2];
static bool trigger_rest_valid[2];

static void trigger_learn_rest(int i, int32_t raw)
{
	if(trigger_rest_samples[i] >= TRIGGER_DIR_BOOT_SAMPLES)
	{
		return;
	}
	trigger_rest_samples[i]++;
	if(trigger_rest_samples[i] <= TRIGGER_DIR_WARMUP_SAMPLES)
	{
		return;
	}
	trigger_rest_sum[i] += raw;
	trigger_rest_min[i] = MIN(trigger_rest_min[i], raw);
	trigger_rest_max[i] = MAX(trigger_rest_max[i], raw);
	if(trigger_rest_samples[i] == TRIGGER_DIR_BOOT_SAMPLES)
	{
		int32_t n = TRIGGER_DIR_BOOT_SAMPLES - TRIGGER_DIR_WARMUP_SAMPLES;

		trigger_rest_mv[i] = trigger_rest_sum[i] / n;
		/* A trigger that moved during the window was being touched: do not learn. */
		trigger_rest_valid[i] = trigger_rest_max[i] - trigger_rest_min[i] <= TRIGGER_REST_STABLE_MV;
		LOG_INF("%s trigger rest %d mV (%d..%d) %s", i ? "right" : "left", trigger_rest_mv[i],
		        trigger_rest_min[i], trigger_rest_max[i],
		        trigger_rest_valid[i] ? "learned" : "unstable, not used");
	}
}

/*
 * Released-trigger dead zone, in permille of the idle..pressed travel. ADC
 * noise at 1 kHz made a released trigger wander up to ~6 % (~2000) on some units,
 * which Steam's desktop layout (RT = left click) can see as a press. The
 * travel beyond the dead zone is stretched so full press still reaches 100 %.
 */
#define TRIGGER_REST_DEADZONE_PERMILLE 80
/* Light low-pass on the trigger voltage: y += (x - y) / 4 per 1 ms sample (~4 ms). */
#define TRIGGER_FILTER_SHIFT 2
static int32_t trigger_filt_q8[2];
static bool trigger_filt_init[2];

static int32_t trigger_filter(int i, int32_t raw)
{
	if(!trigger_filt_init[i])
	{
		trigger_filt_q8[i] = raw << 8;
		trigger_filt_init[i] = true;
	}
	{
		int16_t shift = sc26re_cfg_get(SC26RE_CFG_TRIG_FILTER);

		if(shift <= 0)
		{
			trigger_filt_q8[i] = raw << 8;
			return raw;
		}
		trigger_filt_q8[i] += ((raw << 8) - trigger_filt_q8[i]) >> MIN(shift, 4);
	}
	return trigger_filt_q8[i] >> 8;
}

/* Physical released / pressed ends of a calibration record (in mV). */
static bool trigger_endpoints(int i, const struct trigger_calibration *cal, int32_t *e_idle,
                              int32_t *e_press)
{
	int32_t lo = MIN(cal->idle, cal->pressed);
	int32_t hi = MAX(cal->idle, cal->pressed);

	if(!calibration_trigger_valid(cal))
	{
		return false;
	}
	if(trigger_rest_valid[i])
	{
		bool idle_near = abs(trigger_rest_mv[i] - (int32_t)cal->idle) <=
		                 abs(trigger_rest_mv[i] - (int32_t)cal->pressed);

		*e_idle = idle_near ? cal->idle : cal->pressed;
		*e_press = idle_near ? cal->pressed : cal->idle;
	}
	else
	{
		*e_idle = cal->inverted ? hi : lo;
		*e_press = cal->inverted ? lo : hi;
	}
	return true;
}

/*
 * Map a measured trigger voltage so the learned rest equals the calibration
 * idle point, then apply the released-trigger dead zone.
 */
static int32_t trigger_rest_remap(int i, int32_t raw, const struct trigger_calibration *cal)
{
	int32_t rest = trigger_rest_mv[i];
	int32_t e_idle;
	int32_t e_press;
	int32_t out = raw;
	int32_t span;
	int32_t permille;

	if(!calibration_trigger_valid(cal))
	{
		return raw;
	}
	if(trigger_rest_valid[i])
	{
		/* The physical released end is the endpoint nearer to where the trigger rests. */
		if(abs(rest - (int32_t)cal->idle) <= abs(rest - (int32_t)cal->pressed))
		{
			e_idle = cal->idle;
			e_press = cal->pressed;
		}
		else
		{
			e_idle = cal->pressed;
			e_press = cal->idle;
		}
	}
	else
	{
		/* Direction as decided by trigger_apply_direction (inverted = rests high). */
		int32_t lo = MIN(cal->idle, cal->pressed);
		int32_t hi = MAX(cal->idle, cal->pressed);

		e_idle = cal->inverted ? hi : lo;
		e_press = cal->inverted ? lo : hi;
	}
	span = e_press - e_idle;

	if(trigger_rest_valid[i])
	{
		int32_t travel = e_press - rest;

		/* Rest must lie on the released side of the pressed end with real travel left. */
		if(abs(travel) >= TRIGGER_CAL_MIN_SPAN_MV / 2 && (travel > 0) == (span > 0))
		{
			out = e_idle + (int32_t)(((int64_t)(raw - rest) * span) / travel);
		}
	}

	{
		int32_t dz = (int32_t)sc26re_cfg_get(SC26RE_CFG_TRIG_DEADZONE) * 10;

		dz = dz < 0 ? TRIGGER_REST_DEADZONE_PERMILLE : MIN(dz, 900);
		permille = (int32_t)(((int64_t)(out - e_idle) * 1000) / span);
		if(permille <= dz)
		{
			return e_idle;
		}
		permille = MIN(permille, 1000);
		permille = ((permille - dz) * 1000) / (1000 - dz);
	}
	return e_idle + (int32_t)(((int64_t)permille * span) / 1000);
}
static struct k_spinlock trigger_cal_lock;
static uint8_t trigger_cal_stage;
static bool trigger_cal_seen[2][2]; /* [trigger][stage 1/2] */
/* [trigger][0] = normal record, [trigger][1] = inverted record, as in OFW */
static struct trigger_calibration trigger_cal_candidate[2][2];
/* sum of stage-1 (released) samples, used to reject a calibration that would read pressed at rest */
static int64_t trigger_cal_rest_sum[2];
static uint32_t trigger_cal_rest_n[2];

/*
 * Stage 4 = "zero triggers": with both triggers released, average their
 * voltage for TRIGGER_ZERO_SAMPLES samples and store it as the released end of
 * the existing calibration (the record field nearer to it), keeping the
 * pressed end. Saved like any calibration, so Steam reads it too.
 */
#define TRIGGER_ZERO_SAMPLES 300
static int64_t trigger_zero_sum[2];
static uint32_t trigger_zero_n;
static void trigger_zero_work_handler(struct k_work *work);
static K_WORK_DEFINE(trigger_zero_work, trigger_zero_work_handler);

static void trigger_zero_work_handler(struct k_work *work)
{
	struct analog_calibration_snapshot snap;

	ARG_UNUSED(work);
	calibration_analog_snapshot(&snap);
	for(int i = 0; i < 2; ++i)
	{
		enum calibration_side side = i ? CALIBRATION_RIGHT : CALIBRATION_LEFT;
		struct trigger_calibration cal = i ? snap.trigger_right : snap.trigger_left;
		int32_t rest = (int32_t)(trigger_zero_sum[i] / TRIGGER_ZERO_SAMPLES);
		int err;

		if(!calibration_trigger_valid(&cal))
		{
			LOG_WRN("zero triggers: %s trigger has no valid calibration, skipped",
			        i ? "right" : "left");
			continue;
		}
		if(abs(rest - (int32_t)cal.idle) <= abs(rest - (int32_t)cal.pressed))
		{
			cal.idle = (uint16_t)CLAMP(rest, 0, INT16_MAX);
		}
		else
		{
			cal.pressed = (uint16_t)CLAMP(rest, 0, INT16_MAX);
		}
		if(!calibration_trigger_valid(&cal))
		{
			LOG_WRN("zero triggers: %s trigger rest %d mV leaves no travel, skipped",
			        i ? "right" : "left", rest);
			continue;
		}
		err = calibration_stage_trigger(side, (const uint8_t *)&cal, sizeof(cal));
		if(!err)
		{
			err = calibration_commit_trigger(side);
		}
		/* the boot-learned rest now equals the stored released end */
		trigger_rest_mv[i] = rest;
		trigger_rest_valid[i] = true;
		LOG_INF("zero triggers %s: rest=%d mV -> pressed=%u idle=%u inverted=%u err=%d",
		        i ? "right" : "left", rest, cal.pressed, cal.idle, cal.inverted, err);
	}
}

/*
 * "Zero sticks" (report meter): with both sticks untouched, average their
 * position and move each stick's centre band there, keeping its width and the
 * outer endpoints. Saved as the stick calibration.
 */
#define STICK_ZERO_SAMPLES 300
static atomic_t stick_zero_active;
static int64_t stick_zero_sum[4];
static uint32_t stick_zero_n;
static void stick_zero_work_handler(struct k_work *work);
static K_WORK_DEFINE(stick_zero_work, stick_zero_work_handler);

static void stick_zero_axis(int32_t c, uint16_t mn, uint16_t mx, uint16_t *cmin, uint16_t *cmax)
{
	int32_t half = MAX(((int32_t)*cmax - (int32_t)*cmin) / 2, 1);
	int32_t lo = c - half;
	int32_t hi = c + half;

	/* keep real travel on both sides */
	if(lo <= (int32_t)mn + 50 || hi >= (int32_t)mx - 50)
	{
		return;
	}
	*cmin = (uint16_t)lo;
	*cmax = (uint16_t)hi;
}

static void stick_zero_work_handler(struct k_work *work)
{
	struct analog_calibration_snapshot snap;
	struct stick_calibration *cals[2];
	int32_t c[4];

	ARG_UNUSED(work);
	for(int i = 0; i < 4; ++i)
	{
		c[i] = (int32_t)(stick_zero_sum[i] / STICK_ZERO_SAMPLES);
	}
	calibration_analog_snapshot(&snap);
	cals[0] = &snap.stick_left;
	cals[1] = &snap.stick_right;
	for(int s = 0; s < 2; ++s)
	{
		struct stick_calibration *cal = cals[s];
		int err;

		if(!calibration_stick_valid(cal) || (cal->x_min == 0 && cal->x_max == 0))
		{
			LOG_WRN("zero sticks: %s stick has no calibration, skipped", s ? "right" : "left");
			continue;
		}
		{
			uint16_t xc0 = cal->x_center_min, xc1 = cal->x_center_max;
			uint16_t yc0 = cal->y_center_min, yc1 = cal->y_center_max;

			stick_zero_axis(c[s * 2], cal->x_min, cal->x_max, &xc0, &xc1);
			stick_zero_axis(c[s * 2 + 1], cal->y_min, cal->y_max, &yc0, &yc1);
			cal->x_center_min = xc0;
			cal->x_center_max = xc1;
			cal->y_center_min = yc0;
			cal->y_center_max = yc1;
		}
		err = calibration_set_stick(s ? CALIBRATION_RIGHT : CALIBRATION_LEFT, cal);
		LOG_INF("zero sticks %s: centre x %u..%u y %u..%u err=%d", s ? "right" : "left",
		        cal->x_center_min, cal->x_center_max, cal->y_center_min, cal->y_center_max, err);
	}
}

int analog_zero_sticks(void)
{
	memset(stick_zero_sum, 0, sizeof(stick_zero_sum));
	stick_zero_n = 0;
	atomic_set(&stick_zero_active, 1);
	LOG_INF("zero sticks: sampling centre");
	return 0;
}

static void stick_zero_sample(const int32_t *averaged)
{
	if(!atomic_get(&stick_zero_active))
	{
		return;
	}
	stick_zero_sum[0] += averaged[ANALOG_STICK_LEFT_X];
	stick_zero_sum[1] += averaged[ANALOG_STICK_LEFT_Y];
	stick_zero_sum[2] += averaged[ANALOG_STICK_RIGHT_X];
	stick_zero_sum[3] += averaged[ANALOG_STICK_RIGHT_Y];
	if(++stick_zero_n >= STICK_ZERO_SAMPLES)
	{
		atomic_set(&stick_zero_active, 0);
		k_work_submit(&stick_zero_work);
	}
}

/*
 * Full stick calibration (remapper / report meter): 1 = hands off, the centre and its noise
 * are measured (STICK_ZERO_SAMPLES samples); 2 = the sticks are turned round their whole
 * range while the lowest and highest reading of every axis is kept; "finish" writes, per stick,
 * the range and a centre band (the noise plus a margin, at least the old band) and saves it.
 * Values are the averaged millivolts the calibration itself uses.
 */
static atomic_t scal_stage;
static int32_t scal_lo[4], scal_hi[4], scal_now[4], scal_nlo[4], scal_nhi[4];
static int64_t scal_sum[4];
static uint32_t scal_n;
static int8_t scal_result = -1; /* -1 none yet, else bit s set = stick s saved, 0x40 = refused */

int analog_stick_cal(const char *op)
{
	if(strcmp(op, "start") == 0)
	{
		memset(scal_sum, 0, sizeof(scal_sum));
		scal_n = 0;
		scal_result = -1;
		for(int i = 0; i < 4; ++i)
		{
			scal_lo[i] = scal_nlo[i] = INT32_MAX;
			scal_hi[i] = scal_nhi[i] = INT32_MIN;
		}
		atomic_set(&scal_stage, 1);
		return 0;
	}
	if(strcmp(op, "cancel") == 0)
	{
		atomic_set(&scal_stage, 0);
		return 0;
	}
	if(strcmp(op, "finish") != 0 || atomic_get(&scal_stage) != 2)
	{
		return -EINVAL;
	}
	atomic_set(&scal_stage, 0);
	{
		struct analog_calibration_snapshot snap;
		uint8_t saved = 0;

		calibration_analog_snapshot(&snap);
		for(int s = 0; s < 2; ++s)
		{
			struct stick_calibration *old = s ? &snap.stick_right : &snap.stick_left, cal = *old;
			bool had = calibration_stick_valid(old) && !(old->x_min == 0 && old->x_max == 0);
			uint16_t v[2][4]; /* per axis: min, max, centre band low, high */
			bool ok = true;

			for(int a = 0; a < 2 && ok; ++a)
			{
				int i = s * 2 + a;
				int32_t c = (int32_t)(scal_sum[i] / MAX(scal_n, 1U));
				int32_t half = MAX((scal_nhi[i] - scal_nlo[i]) + 8, 12); /* twice the noise, at least 12 mV */

				if(had)
				{
					half = MAX(half, ((int32_t)(a ? old->y_center_max - old->y_center_min : old->x_center_max - old->x_center_min)) / 2);
				}
				/* real travel both ways (about a third of a typical swing) */
				ok = c - scal_lo[i] >= 250 && scal_hi[i] - c >= 250;
				v[a][0] = (uint16_t)CLAMP(scal_lo[i], 0, UINT16_MAX);
				v[a][1] = (uint16_t)CLAMP(scal_hi[i], 0, UINT16_MAX);
				v[a][2] = (uint16_t)CLAMP(c - half, 0, UINT16_MAX);
				v[a][3] = (uint16_t)CLAMP(c + half, 0, UINT16_MAX);
			}
			cal.x_min = v[0][0]; cal.x_max = v[0][1]; cal.x_center_min = v[0][2]; cal.x_center_max = v[0][3];
			cal.y_min = v[1][0]; cal.y_max = v[1][1]; cal.y_center_min = v[1][2]; cal.y_center_max = v[1][3];
			if(ok && calibration_stick_valid(&cal) && calibration_set_stick(s ? CALIBRATION_RIGHT : CALIBRATION_LEFT, &cal) == 0)
			{
				saved |= (uint8_t)BIT(s);
			}
			LOG_INF("stick cal %s: x %u [%u..%u] %u  y %u [%u..%u] %u ok=%d", s ? "right" : "left", cal.x_min,
			        cal.x_center_min, cal.x_center_max, cal.x_max, cal.y_min, cal.y_center_min, cal.y_center_max,
			        cal.y_max, ok);
		}
		scal_result = (int8_t)(saved ? saved : 0x40);
		return saved ? 0 : -EINVAL;
	}
}

/* 32 bytes: stage, result, samples (u16), then per axis (LX LY RX RY) now, low, high (u16 mV) */
void analog_stick_cal_state(uint8_t *out)
{
	out[0] = (uint8_t)atomic_get(&scal_stage);
	out[1] = (uint8_t)scal_result;
	sys_put_le16((uint16_t)MIN(scal_n, UINT16_MAX), &out[2]);
	for(int i = 0; i < 4; ++i)
	{
		bool seen = scal_hi[i] >= scal_lo[i];

		sys_put_le16((uint16_t)CLAMP(scal_now[i], 0, UINT16_MAX), &out[4 + i * 2]);
		sys_put_le16(seen ? (uint16_t)CLAMP(scal_lo[i], 0, UINT16_MAX) : 0U, &out[12 + i * 2]);
		sys_put_le16(seen ? (uint16_t)CLAMP(scal_hi[i], 0, UINT16_MAX) : 0U, &out[20 + i * 2]);
	}
	memset(&out[28], 0, 4);
}

static void stick_cal_sample(const int32_t *averaged)
{
	static const uint8_t ch[4] = { ANALOG_STICK_LEFT_X, ANALOG_STICK_LEFT_Y, ANALOG_STICK_RIGHT_X,
	                               ANALOG_STICK_RIGHT_Y };
	int st = atomic_get(&scal_stage);

	for(int i = 0; i < 4; ++i)
	{
		int32_t v = averaged[ch[i]];

		scal_now[i] = v;
		if(st == 1)
		{
			scal_sum[i] += v;
			scal_nlo[i] = MIN(scal_nlo[i], v);
			scal_nhi[i] = MAX(scal_nhi[i], v);
		}
		if(st >= 1)
		{
			scal_lo[i] = MIN(scal_lo[i], v);
			scal_hi[i] = MAX(scal_hi[i], v);
		}
	}
	if(st == 1 && ++scal_n >= STICK_ZERO_SAMPLES)
	{
		atomic_set(&scal_stage, 2);
	}
}

static void trigger_cal_sample(const int32_t value[2])
{
	k_spinlock_key_t key = k_spin_lock(&trigger_cal_lock);
	uint8_t stage = trigger_cal_stage;

	if(stage == 4)
	{
		trigger_zero_sum[0] += value[0];
		trigger_zero_sum[1] += value[1];
		if(++trigger_zero_n >= TRIGGER_ZERO_SAMPLES)
		{
			trigger_cal_stage = 0;
			k_work_submit(&trigger_zero_work);
		}
		k_spin_unlock(&trigger_cal_lock, key);
		return;
	}

	for(int i = 0; i < 2 && (stage == 1 || stage == 2); ++i)
	{
		struct trigger_calibration *a = &trigger_cal_candidate[i][0];
		struct trigger_calibration *b = &trigger_cal_candidate[i][1];
		uint16_t v = (uint16_t)CLAMP(value[i], 0, INT16_MAX);

		if(stage == 1)
		{
			trigger_cal_rest_sum[i] += v;
			trigger_cal_rest_n[i]++;
			a->idle = MIN(a->idle, v);
			b->pressed = MAX(b->pressed, v);
		}
		else
		{
			a->pressed = MAX(a->pressed, v);
			b->idle = MIN(b->idle, v);
		}
		trigger_cal_seen[i][stage - 1] = true;
	}
	k_spin_unlock(&trigger_cal_lock, key);
}

int analog_trigger_step_cal(uint8_t stage)
{
	struct trigger_calibration chosen[2];
	bool ok[2];
	k_spinlock_key_t key;

	if(stage > 4)
	{
		return 0;
	}

	key = k_spin_lock(&trigger_cal_lock);
	if(stage == 4)
	{
		trigger_zero_sum[0] = 0;
		trigger_zero_sum[1] = 0;
		trigger_zero_n = 0;
		trigger_cal_stage = 4;
		k_spin_unlock(&trigger_cal_lock, key);
		LOG_INF("zero triggers: sampling released position");
		return 0;
	}
	if(stage == 1)
	{
		for(int i = 0; i < 2; ++i)
		{
			trigger_cal_candidate[i][0] = (struct trigger_calibration){
			    .type = 2, .pressed = 0, .idle = 0x7fff, .inverted = 0};
			trigger_cal_candidate[i][1] = (struct trigger_calibration){
			    .type = 2, .pressed = 0, .idle = 0x7fff, .inverted = 1};
			trigger_cal_seen[i][0] = false;
			trigger_cal_seen[i][1] = false;
			trigger_cal_rest_sum[i] = 0;
			trigger_cal_rest_n[i] = 0;
		}
	}
	if(stage != 3)
	{
		trigger_cal_stage = stage;
		k_spin_unlock(&trigger_cal_lock, key);
		LOG_INF("trigger step calibration stage %u", stage);
		return 0;
	}

	for(int i = 0; i < 2; ++i)
	{
		const struct trigger_calibration *a = &trigger_cal_candidate[i][0];
		const struct trigger_calibration *b = &trigger_cal_candidate[i][1];
		int span_a = abs((int)a->pressed - (int)a->idle);
		int span_b = abs((int)b->pressed - (int)b->idle);

		chosen[i] = span_a < span_b ? *b : *a;
		ok[i] = trigger_cal_seen[i][0] && trigger_cal_seen[i][1] &&
		        MAX(span_a, span_b) >= TRIGGER_CAL_MIN_SPAN_MV;
		if(ok[i] && trigger_cal_rest_n[i] > 0)
		{
			/* sanity: the released position must read (almost) zero with the new values */
			int32_t rest = (int32_t)(trigger_cal_rest_sum[i] / trigger_cal_rest_n[i]);

			ok[i] = trigger_to_report(rest, &chosen[i]) < INT16_MAX / 10;
		}
	}
	trigger_cal_stage = 0;
	k_spin_unlock(&trigger_cal_lock, key);

	for(int i = 0; i < 2; ++i)
	{
		enum calibration_side side = i ? CALIBRATION_RIGHT : CALIBRATION_LEFT;
		int err;

		if(!ok[i])
		{
			LOG_WRN("trigger step calibration: %s trigger range too small, keeping old",
			        i ? "right" : "left");
			continue;
		}
		err = calibration_stage_trigger(side, (const uint8_t *)&chosen[i], sizeof(chosen[i]));
		if(!err)
		{
			err = calibration_commit_trigger(side);
		}
		LOG_INF("trigger step calibration %s: pressed=%u idle=%u inverted=%u err=%d",
		        i ? "right" : "left", chosen[i].pressed, chosen[i].idle, chosen[i].inverted, err);
	}
	return 0;
}
static bool analog_ready;
K_MUTEX_DEFINE(analog_lock);

BUILD_ASSERT(ARRAY_SIZE(analog_channels) == ANALOG_CHANNEL_COUNT);

/*
 * v51.22 stock sticks / triggers: Valve's 6AE90BC5 code, ported 1:1 and checked against it in the
 * ARM emulator (tools/ofw_emu/analog_test.py).
 *
 * ofw_norm is Valve's range normaliser (init 0x3c54c, step 0x3c590), laid out byte for byte as
 * theirs: the stick halves, the triggers and the trackpad pressure all use it.
 */
struct ofw_norm
{
	float alpha;     /* [0]  low-pass for range tracking */
	float filt;      /* [4]  */
	float min;       /* [8]  */
	float max;       /* [12] */
	uint8_t invert;  /* [16] */
	uint8_t clamp;   /* [17] */
	uint8_t pad0[2];
	float trim;      /* [20] % of the range cut off */
	float act;       /* [24] click point 0..1 */
	float hyst;      /* [28] */
	uint8_t click;   /* [32] */
	uint8_t pad1[3];
	float last;      /* [36] */
	uint8_t one_side;/* [40] trim only at one end */
	uint8_t track;   /* [41] widen the range with the reading */
	uint8_t pad2[2];
};
BUILD_ASSERT(sizeof(struct ofw_norm) == 44);

struct ofw_axis /* 0x1c924: the half above the centre, the half below, the centre */
{
	struct ofw_norm pos;
	struct ofw_norm neg;
	int32_t center;
};
BUILD_ASSERT(sizeof(struct ofw_axis) == 92);

struct ofw_trigger /* 0x1c9c8 */
{
	struct ofw_norm n;
	uint8_t on;
};

__attribute__((noinline)) void ofw_norm_init(struct ofw_norm *n, float trim, float alpha, int32_t min,
                                             int32_t max, uint8_t one_side)
{
	n->one_side = one_side;
	n->hyst = 10.0f;
	n->min = (float)min;
	n->max = (float)max;
	n->trim = trim;
	n->alpha = alpha;
	n->filt = 0.0f;
	n->clamp = 1;
	n->act = 0.0f;
	n->click = 0;
	n->track = 1;
}

__attribute__((noinline)) float ofw_norm_step(struct ofw_norm *n, int32_t iv)
{
	float v = (float)iv;
	float f = n->filt;
	float mn, mx, range, t, span, base, out, a;
	uint8_t inv = n->invert, click;

	/* stock: the first reading starts the low-pass (the "it eq" there still sees filt == 0) */
	f = f != 0.0f ? fmaf(n->alpha, v - f, f) : v;
	n->last = v;
	mx = n->max;
	n->filt = f;
	if(mx == 0.0f)
	{
		n->min = n->max = mx = f;
	}
	if(n->track)
	{
		if(mx < f && !inv)
		{
			n->max = f;
		}
		if(n->min > f && inv)
		{
			n->min = f;
		}
	}
	mn = n->min;
	mx = n->max;
	range = mx - mn;
	if(range == 0.0f)
	{
		return 0.0f;
	}
	t = (n->trim * 0.01f) * range;
	if(n->one_side)
	{
		span = range - t;
		base = inv ? mn + t : mn;
	}
	else
	{
		span = fmaf(-t, 2.0f, range);
		base = mn + t;
	}
	out = (v - base) / span;
	if(n->clamp)
	{
		if(out > 1.0f)
		{
			out = 1.0f;
		}
		else if(out < 0.0f)
		{
			out = 0.0f;
		}
	}
	click = n->click;
	a = n->act;
	if(inv)
	{
		a = 1.0f - a;
		click ^= 1U;
	}
	if(click)
	{
		if(a - n->hyst > out)
		{
			n->click = inv;
		}
	}
	else if(a + n->hyst < out)
	{
		n->click = inv ^ 1U;
	}
	if(inv)
	{
		out = 1.0f - out;
	}
	return out;
}

static int32_t ofw_f2i_sat(float v) /* vcvt.s32.f32 */
{
	if(!(v == v))
	{
		return 0;
	}
	if(v >= 2147483520.0f)
	{
		return INT32_MAX;
	}
	if(v <= -2147483648.0f)
	{
		return INT32_MIN;
	}
	return (int32_t)v;
}

static uint32_t ofw_f2u_sat(float v) /* vcvt.u32.f32 */
{
	if(!(v == v) || v <= 0.0f)
	{
		return 0;
	}
	if(v >= 4294967040.0f)
	{
		return UINT32_MAX;
	}
	return (uint32_t)v;
}

/* 0x1c924: cal = min, max, centre low, centre high (SAADC counts) */
__attribute__((noinline)) void ofw_axis_init(struct ofw_axis *a, const uint16_t cal[4])
{
	a->center = ((int32_t)cal[2] + cal[3]) >> 1;
	ofw_norm_init(&a->pos, 10.0f, 0.15f, a->center, cal[1], 1);
	a->pos.invert = 0;
	a->pos.track = 0;
	ofw_norm_init(&a->neg, 10.0f, 0.15f, cal[0], a->center, 1);
	a->neg.invert = 1;
	a->neg.track = 0;
}

/* 0x1c994 */
__attribute__((noinline)) int16_t ofw_axis_step(struct ofw_axis *a, int32_t v)
{
	float n = v > a->center ? ofw_norm_step(&a->pos, v) : -ofw_norm_step(&a->neg, v);

	return (int16_t)ofw_f2i_sat(n * 32767.0f);
}

/* 0x45244: both axes, each needs 200 counts from the centre to both ends */
static bool ofw_stick_init(struct ofw_axis ax[2], const uint16_t x[4], const uint16_t y[4])
{
	const uint16_t *c[2] = { x, y };

	memset(ax, 0, 2 * sizeof(*ax));
	for(int i = 0; i < 2; ++i)
	{
		if((uint32_t)((int32_t)c[i][1] - c[i][3] + 199) <= 398U ||
		   (uint32_t)((int32_t)c[i][2] - c[i][0] + 199) <= 398U)
		{
			return false;
		}
	}
	ofw_axis_init(&ax[0], x);
	ofw_axis_init(&ax[1], y);
	return true;
}

/* 0x1c9c8: pressed / idle in SAADC counts; setting = trigger_threshold_percent (68) */
__attribute__((noinline)) void ofw_trigger_init(struct ofw_trigger *t, int32_t pressed, int32_t idle,
                                                uint8_t inverted, int16_t setting)
{
	int32_t d = pressed - idle;
	float hi = (float)(uint32_t)idle, lo = (float)(uint32_t)pressed;

	t->on = (d < 0 ? -d : d) > 99;
	if(!t->on)
	{
		return;
	}
	if(inverted)
	{
		hi = hi / 0.98f;
	}
	else
	{
		lo = lo * 0.98f;
	}
	ofw_norm_init(&t->n, 5.0f, 1.0f, ofw_f2i_sat(hi), ofw_f2i_sat(lo), 0);
	t->n.track = 0;
	t->n.invert = inverted;
	t->n.act = (float)(uint32_t)(int32_t)setting / 100.0f;
	t->n.hyst = 5.0f / 100.0f;
}

/* 0x1ca60 */
__attribute__((noinline)) uint16_t ofw_trigger_step(struct ofw_trigger *t, int32_t v, uint8_t *click)
{
	if(!t->on)
	{
		*click = 0;
		return 0;
	}
	uint16_t out = (uint16_t)ofw_f2u_sat(ofw_norm_step(&t->n, v) * 32767.0f);

	*click = t->n.click;
	return out;
}

/* 0x3f2fc: millivolts to SAADC counts, full = the millivolts of count 4095 on that channel */
__attribute__((noinline)) uint16_t ofw_mv_to_counts(int32_t full, uint16_t mv)
{
	float step = (float)full / 4095.0f;
	float r = (float)(int32_t)mv / step;

	if(!(r > 0.0f))
	{
		return 0;
	}
	if(r >= 65535.0f)
	{
		return UINT16_MAX;
	}
	return (uint16_t)(uint32_t)r;
}

/* 0x1e2ae: on the Puck (charging contacts), boards past hardware id 71 shift the stick calibration
 * (millivolts, 0x56be4 / 0x56bf4): x / y of min, max, centre low, centre high; clamp 0..65535 */
static const int16_t ofw_dock_dx[2][4] = { { -15, -15, -15, -15 }, { 20, 20, 20, 20 } };
static const int16_t ofw_dock_dy[2][4] = { { -80, -28, -65, -65 }, { 46, 16, 32, 32 } };

static uint16_t ofw_dock_add(uint16_t v, int16_t d)
{
	int32_t r = (int32_t)v + d;

	return r <= 0 ? 0 : r > 65534 ? 0xFFFF : (uint16_t)r;
}

static uint32_t ofw_hardware_id(void)
{
	if(*(const volatile uint32_t *)0x10001080u == 0xac32a429u)
	{
		return *(const volatile uint32_t *)0x10001084u;
	}
	return UINT32_MAX;
}

static int32_t ofw_full_mv(int channel)
{
	int32_t full = 4095;

	return adc_raw_to_millivolts_dt(&analog_channels[channel], &full) ? 0 : full;
}

static int16_t ofw_counts_to_mv(int channel, int32_t counts) /* 0x3f380: usat16 */
{
	int32_t mv = counts;

	if(adc_raw_to_millivolts_dt(&analog_channels[channel], &mv))
	{
		return 0;
	}
	return (int16_t)(uint16_t)CLAMP(mv, 0, UINT16_MAX);
}

/* last stick outputs, as stock keeps them for the trackpads' "thumb on the stick" (0x2000cf20/24) */
static atomic_t stick_out[2];

void analog_stick_last(int side, int16_t *x, int16_t *y)
{
	uint32_t v = (uint32_t)atomic_get(&stick_out[side & 1]);

	*x = (int16_t)(v & 0xFFFF);
	*y = (int16_t)(v >> 16);
}

static void stick_out_set(int side, int16_t x, int16_t y)
{
	atomic_set(&stick_out[side], (atomic_val_t)(((uint32_t)(uint16_t)y << 16) | (uint16_t)x));
}

struct ofw_analog_key
{
	struct stick_calibration s[2];
	struct trigger_calibration t[2];
	int16_t trig_setting;
	bool docked;
};

static struct ofw_axis ofw_sticks[2][2];
static bool ofw_stick_on[2];
static struct ofw_trigger ofw_triggers[2];
static struct ofw_analog_key ofw_key;
static bool ofw_key_valid;

/* stock re-initialises on a calibration or setting 68 change and on the Puck flag (0x1e058) */
static void ofw_analog_setup(const struct analog_calibration_snapshot *cal)
{
	struct ofw_analog_key key = { 0 };
	int16_t setting = 90;
	bool shift = false;

	(void)ibex_setting_get(SETTING_TRIGGER_THRESHOLD_PERCENT, &setting);
	key.s[0] = cal->stick_left;
	key.s[1] = cal->stick_right;
	key.t[0] = cal->trigger_left;
	key.t[1] = cal->trigger_right;
	key.trig_setting = setting;
	key.docked = charge_mode_dock_led_active();
	if(ofw_key_valid && memcmp(&key, &ofw_key, sizeof(key)) == 0)
	{
		return;
	}
	ofw_key = key;
	ofw_key_valid = true;
	shift = key.docked && ofw_hardware_id() > 71U;

	int32_t full_stick = ofw_full_mv(ANALOG_STICK_LEFT_X);
	int32_t full_trig = ofw_full_mv(ANALOG_TRIGGER_LEFT);

	for(int i = 0; i < 2; ++i)
	{
		const struct trigger_calibration *t = &key.t[i];

		if(t->type == 2U || t->type == 0x81U)
		{
			ofw_trigger_init(&ofw_triggers[i], ofw_mv_to_counts(full_trig, t->pressed),
			                 ofw_mv_to_counts(full_trig, t->idle), t->inverted, setting);
		}
		else
		{
			ofw_triggers[i].on = false; /* 0x452d8 */
		}

		const struct stick_calibration *c = &key.s[i];
		uint16_t x[4] = { c->x_min, c->x_max, c->x_center_min, c->x_center_max };
		uint16_t y[4] = { c->y_min, c->y_max, c->y_center_min, c->y_center_max };

		ofw_stick_on[i] = false; /* 0x452a6 */
		if(c->type != 2U && c->type != 0x81U)
		{
			continue;
		}
		if(shift)
		{
			for(int k = 0; k < 4; ++k)
			{
				x[k] = ofw_dock_add(x[k], ofw_dock_dx[i][k]);
				y[k] = ofw_dock_add(y[k], ofw_dock_dy[i][k]);
			}
		}
		for(int k = 0; k < 4; ++k)
		{
			x[k] = ofw_mv_to_counts(full_stick, x[k]);
			y[k] = ofw_mv_to_counts(full_stick, y[k]);
		}
		ofw_stick_on[i] = ofw_stick_init(ofw_sticks[i], x, y);
	}
}

/* 0x1e130: one stick from SAADC counts, as stock, with setting 46 enable_raw_joystick */
static void ofw_stick_report(int side, int32_t cx, int32_t cy, int16_t *ox, int16_t *oy)
{
	int16_t mode = 0;
	int16_t x = 0, y = 0;

	(void)ibex_setting_get(SETTING_ENABLE_RAW_JOYSTICK, &mode);
	if(mode == 1 || mode == 2)
	{
		x = mode == 1 ? ofw_counts_to_mv(ANALOG_STICK_LEFT_X, cx) : (int16_t)cx;
		y = mode == 1 ? ofw_counts_to_mv(ANALOG_STICK_LEFT_X, cy) : (int16_t)cy;
		stick_out_set(side, 0, y);
	}
	else
	{
		if(ofw_stick_on[side])
		{
			x = ofw_axis_step(&ofw_sticks[side][0], cx);
			y = ofw_axis_step(&ofw_sticks[side][1], cy);
		}
		stick_out_set(side, x, y);
	}
	*ox = x;
	*oy = y;
}

static int16_t scale_stick_axis(int32_t sample, uint16_t min, uint16_t max, uint16_t center_min,
                                uint16_t center_max)
{
	if(min == 0 && max == 0)
	{
		return CLAMP((sample - STICK_CENTER_MV) * 20, INT16_MIN, INT16_MAX);
	}

	if(sample < center_min)
	{
		int32_t denom = center_min - min;

		if(denom <= 0)
		{
			return 0;
		}
		denom = MAX((denom * (100 - STICK_ENDPOINT_MARGIN_PERCENT)) / 100, 1);
		int64_t val = ((int64_t)(sample - center_min) * 32768) / denom;

		return CLAMP(val, INT16_MIN, 0);
	}
	else if(sample > center_max)
	{
		int32_t denom = max - center_max;

		if(denom <= 0)
		{
			return 0;
		}
		denom = MAX((denom * (100 - STICK_ENDPOINT_MARGIN_PERCENT)) / 100, 1);
		int64_t val = ((int64_t)(sample - center_max) * 32767) / denom;

		return CLAMP(val, 0, INT16_MAX);
	}
	else
	{
		return 0;
	}
}

static int16_t trigger_to_report(int32_t sample, const struct trigger_calibration *cal)
{
	if(!calibration_trigger_valid(cal))
	{
		return CLAMP((sample * INT16_MAX) / TRIGGER_FULL_SCALE_MV, 0, INT16_MAX);
	}

	int32_t low = MIN(cal->pressed, cal->idle);
	int32_t high = MAX(cal->pressed, cal->idle);

	if(cal->inverted)
	{
		low = (low * 100 + (100 - TRIGGER_ENDPOINT_TRIM_PERCENT) - 1) /
		      (100 - TRIGGER_ENDPOINT_TRIM_PERCENT);
	}
	else
	{
		high = (high * (100 - TRIGGER_ENDPOINT_TRIM_PERCENT)) / 100;
	}

	int32_t full_range = high - low;
	if(full_range <= 0)
	{
		return 0;
	}

	int32_t margin = (full_range * TRIGGER_RANGE_MARGIN_PERCENT) / 100;
	int32_t active_low = low + margin;
	int32_t active_high = high - margin;
	int32_t active_range = active_high - active_low;

	if(active_range <= 0)
	{
		return 0;
	}

	int64_t normalized = ((int64_t)(sample - active_low) * INT16_MAX) / active_range;

	if(cal->inverted)
	{
		normalized = INT16_MAX - normalized;
	}

	return CLAMP(normalized, 0, INT16_MAX);
}

static bool trigger_click_active(int16_t value, bool *latched)
{
	int16_t threshold_percent = 90;

	(void)ibex_setting_get(TRIGGER_CLICK_THRESHOLD_SETTING, &threshold_percent);
	threshold_percent = CLAMP(threshold_percent, 0, 100);

	int16_t release_percent = MAX(threshold_percent - TRIGGER_CLICK_RELEASE_HYSTERESIS_PERCENT, 0);
	int32_t press_threshold = ((int32_t)INT16_MAX * threshold_percent) / 100;
	int32_t release_threshold = ((int32_t)INT16_MAX * release_percent) / 100;

	if(*latched)
	{
		*latched = value >= release_threshold;
	}
	else
	{
		*latched = value >= press_threshold;
	}

	return *latched;
}

int analog_init(void)
{
	int err;

	if(!adc_is_ready_dt(&analog_channels[0]))
	{
		LOG_ERR("Ibex SAADC is not ready");
		return -ENODEV;
	}
	if(!gpio_is_ready_dt(&analog_enable))
	{
		LOG_ERR("Ibex analog enable GPIO is not ready");
		return -ENODEV;
	}
#if CONFIG_IBEX_BATTERY
	if(!adc_is_ready_dt(&battery_meter.port))
	{
		LOG_ERR("Ibex battery-meter SAADC is not ready");
		return -ENODEV;
	}
	if(!gpio_is_ready_dt(&battery_meter_enable))
	{
		LOG_ERR("Ibex battery-meter power GPIO is not ready");
		return -ENODEV;
	}
#endif

	err = gpio_pin_configure_dt(&analog_enable, GPIO_OUTPUT_INACTIVE);
	if(err)
	{
		LOG_ERR("analog enable GPIO setup failed: %d", err);
		return err;
	}

	for(size_t i = 0; i < ARRAY_SIZE(analog_channels); ++i)
	{
		err = adc_channel_setup_dt(&analog_channels[i]);
		if(err)
		{
			LOG_ERR("SAADC channel %u setup failed: %d", i, err);
			return err;
		}
	}

#if CONFIG_IBEX_BATTERY
	err = adc_channel_setup_dt(&battery_meter.port);
	if(err)
	{
		LOG_ERR("battery-meter SAADC channel setup failed: %d", err);
		return err;
	}
	err = gpio_pin_configure_dt(&battery_meter_enable, GPIO_OUTPUT_INACTIVE);
	if(err)
	{
		LOG_ERR("battery-meter power GPIO setup failed: %d", err);
		return err;
	}
#endif

	if(IS_ENABLED(CONFIG_SETTINGS))
	{
		err = calibration_load_settings();
		if(err)
		{
			LOG_WRN("failed to load analog calibration settings: %d", err);
		}
	}

	if(IS_ENABLED(CONFIG_SETTINGS) && (!calibration_trigger_loaded(CALIBRATION_LEFT) ||
	                                   !calibration_trigger_loaded(CALIBRATION_RIGHT) ||
	                                   !calibration_stick_loaded(CALIBRATION_LEFT) ||
	                                   !calibration_stick_loaded(CALIBRATION_RIGHT) ||
	                                   !calibration_pressure_loaded(CALIBRATION_LEFT) ||
	                                   !calibration_pressure_loaded(CALIBRATION_RIGHT) ||
	                                   !calibration_battery_voltage_offset_loaded()))
	{
		(void)calibration_import_valve_storage();
	}

	if(!calibration_trigger_loaded(CALIBRATION_LEFT) ||
	   !calibration_trigger_loaded(CALIBRATION_RIGHT) ||
	   !calibration_stick_loaded(CALIBRATION_LEFT) ||
	   !calibration_stick_loaded(CALIBRATION_RIGHT))
	{
		LOG_WRN("Using raw analog fallback for missing calibration: trg_l=%u trg_r=%u joy_l=%u "
		        "joy_r=%u",
		        calibration_trigger_loaded(CALIBRATION_LEFT),
		        calibration_trigger_loaded(CALIBRATION_RIGHT),
		        calibration_stick_loaded(CALIBRATION_LEFT),
		        calibration_stick_loaded(CALIBRATION_RIGHT));
	}
	analog_ready = true;
	return 0;
}

/*
 * Over USB the stick/trigger supply stays on between scans: power-cycling it costs a
 * 200 us settle (plus tick rounding) on every report, which capped the 1 kHz loop.
 * On battery the original per-scan gating is kept.
 */
static bool analog_powered;

/* Fast scan path: wired USB, or the Puck link (which now polls faster than 250 Hz). */
static bool analog_fast_link(void)
{
	return transport_usb_configured() ||
	       (IS_ENABLED(CONFIG_IBEX_ANALOG_FAST_ON_ESB) && transport_esb_connected());
}

static int analog_inputs_take(void)
{
	int err;

	k_mutex_lock(&analog_lock, K_FOREVER);
	if(analog_powered)
	{
		return 0;
	}
	err = gpio_pin_set_dt(&analog_enable, 1);
	if(err)
	{
		k_mutex_unlock(&analog_lock);
		return err;
	}
	k_usleep(ANALOG_POWER_SETTLE_US);
	return 0;
}

static int analog_inputs_put(void)
{
	int err;

	__ASSERT_NO_MSG(analog_lock.owner == k_current_get());

	if(IS_ENABLED(CONFIG_IBEX_ANALOG_STAY_POWERED_ON_USB) && analog_fast_link())
	{
		analog_powered = true;
		k_mutex_unlock(&analog_lock);
		return 0;
	}
	analog_powered = false;
	err = gpio_pin_set_dt(&analog_enable, 0);
	k_mutex_unlock(&analog_lock);
	return err;
}

/* v51.4.1: there is no Puck pilot on this input. Measured on a controller: right stick X reads
 * the same on and off the Puck (supply on ~1.6 V, off ~0.39 V, like right stick Y), and the
 * stick held right reads 2.8 V, which this used to take for the Puck (charge light in games).
 * The Puck is known by its UART frames and the charger's input power instead. */
int analog_puck_pilot_present(bool *present)
{
	if(present == NULL)
	{
		return -EINVAL;
	}
	*present = false;
	return 0;
}

int analog_battery_voltage_samples_mv(uint16_t *samples, size_t sample_count)
{
#if CONFIG_IBEX_BATTERY
	int16_t raw[BATTERY_METER_MAX_SAMPLES];
	struct adc_sequence_options options;
	struct adc_sequence sequence;
	int disable_err;
	int err;

	if(samples == NULL || sample_count == 0U)
	{
		return -EINVAL;
	}
	if(sample_count > ARRAY_SIZE(raw))
	{
		return -E2BIG;
	}
	if(!analog_ready)
	{
		return -ENODEV;
	}

	options = (struct adc_sequence_options){
		.extra_samplings = sample_count - 1U,
	};
	sequence = (struct adc_sequence){
		.options = &options,
		.channels = BIT(battery_meter.port.channel_id),
		.buffer = raw,
		.buffer_size = sample_count * sizeof(raw[0]),
		.resolution = battery_meter.port.resolution,
	};

	err = gpio_pin_set_dt(&battery_meter_enable, 1);
	if(err)
	{
		return err;
	}
	/* The divider can settle while the regular input path continues using the SAADC. */
	k_usleep(BATTERY_METER_POWER_SETTLE_US);

	k_mutex_lock(&analog_lock, K_FOREVER);
	err = adc_read(battery_meter.port.dev, &sequence);
	k_mutex_unlock(&analog_lock);

	disable_err = gpio_pin_set_dt(&battery_meter_enable, 0);
	if(err || disable_err)
	{
		return err ? err : disable_err;
	}

	for(size_t i = 0; i < sample_count; ++i)
	{
		int32_t adc_uv;
		int64_t battery_uv;

		adc_uv = raw[i];
		err = adc_raw_to_microvolts_dt(&battery_meter.port, &adc_uv);
		if(err)
		{
			return err;
		}
		battery_uv = adc_uv;
		err = voltage_divider_scale64_dt(&battery_meter, &battery_uv);
		if(err)
		{
			return err;
		}
		samples[i] = CLAMP(battery_uv / 1000, 0, UINT16_MAX);
	}

	return 0;
#else
	ARG_UNUSED(samples);
	ARG_UNUSED(sample_count);

	return -ENODEV;
#endif
}

int analog_read_report(struct controller_report *report)
{
	int16_t samples[ANALOG_CHANNEL_COUNT * ANALOG_SAMPLE_COUNT];
	int32_t averaged[ANALOG_CHANNEL_COUNT] = { 0 };
	/*
	 * Each extra sampling round costs ~170 us of SAADC time in the report loop; over USB
	 * at 1 kHz fewer rounds are used (CONFIG_IBEX_ANALOG_USB_SAMPLES).
	 */
	const bool stock_sticks = sc26re_cfg_get(SC26RE_CFG_STICK_STOCK) == 1;
	const bool stock_triggers = sc26re_cfg_get(SC26RE_CFG_TRIG_STOCK) == 1;
	/* stock averages 4 rounds (0x3f444) */
	const size_t sample_count = (analog_fast_link() && !stock_sticks && !stock_triggers) ?
	    MIN(CONFIG_IBEX_ANALOG_USB_SAMPLES, ANALOG_SAMPLE_COUNT) : ANALOG_SAMPLE_COUNT;
	int32_t counts[ANALOG_CHANNEL_COUNT];
	struct adc_sequence_options options = {
		.extra_samplings = sample_count - 1,
	};
	struct adc_sequence sequence = {
		.options = &options,
		.channels = BIT_MASK(ANALOG_CHANNEL_COUNT),
		.buffer = samples,
		.buffer_size = sizeof(int16_t) * ANALOG_CHANNEL_COUNT * sample_count,
		.resolution = 12,
	};
	int disable_err;
	int err;

	if(!analog_ready)
	{
		return -ENODEV;
	}

	err = analog_inputs_take();
	if(err)
	{
		return err;
	}

	HWT_T(hwt_a);
	err = adc_read(analog_channels[0].dev, &sequence);
	HWT_ACC(HWT_ACC_ADC, hwt_a);
	disable_err = analog_inputs_put();
	if(err || disable_err)
	{
		return err ? err : disable_err;
	}

	for(size_t sample = 0; sample < sample_count; ++sample)
	{
		for(size_t channel = 0; channel < ANALOG_CHANNEL_COUNT; ++channel)
		{
			averaged[channel] += samples[sample * ANALOG_CHANNEL_COUNT + channel];
		}
	}
	int32_t trigger_raw[2] = { 0, 0 }; /* both trigger channels are always in the loop below */

	for(size_t channel = 0; channel < ANALOG_CHANNEL_COUNT; ++channel)
	{
		averaged[channel] /= (int32_t)sample_count;
		counts[channel] = (uint16_t)averaged[channel]; /* stock stores int16, reads it back as uint16 */
		if(channel == ANALOG_TRIGGER_LEFT)
		{
			trigger_raw[0] = averaged[channel];
		}
		else if(channel == ANALOG_TRIGGER_RIGHT)
		{
			trigger_raw[1] = averaged[channel];
		}
		err = adc_raw_to_millivolts_dt(&analog_channels[channel], &averaged[channel]);
		if(err)
		{
			LOG_WRN("SAADC channel %u raw-to-mV conversion failed: %d", channel, err);
			return err;
		}
	}

	struct analog_calibration_snapshot calibration;

	if(trigger_cal_stage == 1 || trigger_cal_stage == 2 || trigger_cal_stage == 4)
	{
		trigger_cal_sample((const int32_t[2]){averaged[ANALOG_TRIGGER_LEFT],
		                                      averaged[ANALOG_TRIGGER_RIGHT]});
	}
	calibration_analog_snapshot(&calibration);
	if(stock_sticks || stock_triggers)
	{
		ofw_analog_setup(&calibration); /* before sc26re's trigger direction guess touches it */
	}
	trigger_learn_rest(0, averaged[ANALOG_TRIGGER_LEFT]);
	trigger_learn_rest(1, averaged[ANALOG_TRIGGER_RIGHT]);
	trigger_apply_direction(0, averaged[ANALOG_TRIGGER_LEFT], &calibration.trigger_left);
	trigger_apply_direction(1, averaged[ANALOG_TRIGGER_RIGHT], &calibration.trigger_right);
	int32_t host_cnt[2] = { trigger_raw[0], trigger_raw[1] };
	int32_t host_mv[2] = { averaged[ANALOG_TRIGGER_LEFT], averaged[ANALOG_TRIGGER_RIGHT] };
	{
		/* Rest auto-zero, applied to millivolts and proportionally to raw counts. */
		int32_t mv_l = trigger_rest_remap(0, trigger_filter(0, averaged[ANALOG_TRIGGER_LEFT]),
		                                  &calibration.trigger_left);
		int32_t mv_r = trigger_rest_remap(1, trigger_filter(1, averaged[ANALOG_TRIGGER_RIGHT]),
		                                  &calibration.trigger_right);

		if(averaged[ANALOG_TRIGGER_LEFT] > 0)
		{
			trigger_raw[0] = (int32_t)(((int64_t)trigger_raw[0] * mv_l) /
			                           averaged[ANALOG_TRIGGER_LEFT]);
		}
		if(averaged[ANALOG_TRIGGER_RIGHT] > 0)
		{
			trigger_raw[1] = (int32_t)(((int64_t)trigger_raw[1] * mv_r) /
			                           averaged[ANALOG_TRIGGER_RIGHT]);
		}
		averaged[ANALOG_TRIGGER_LEFT] = mv_l;
		averaged[ANALOG_TRIGGER_RIGHT] = mv_r;
	}
#if CONFIG_IBEX_TRIGGER_DEBUG_IN_QUAT
	trg_dbg_raw[0] = averaged[ANALOG_TRIGGER_LEFT];
	trg_dbg_raw[1] = averaged[ANALOG_TRIGGER_RIGHT];
	trg_dbg_cal[0] = calibration.trigger_left;
	trg_dbg_cal[1] = calibration.trigger_right;
#endif

	stick_zero_sample(averaged);
	stick_cal_sample(averaged);
	report->stick_left_x = scale_stick_axis(
	    averaged[ANALOG_STICK_LEFT_X], calibration.stick_left.x_min, calibration.stick_left.x_max,
	    calibration.stick_left.x_center_min, calibration.stick_left.x_center_max);
	report->stick_left_y = scale_stick_axis(
	    averaged[ANALOG_STICK_LEFT_Y], calibration.stick_left.y_min, calibration.stick_left.y_max,
	    calibration.stick_left.y_center_min, calibration.stick_left.y_center_max);
	report->stick_right_x =
	    scale_stick_axis(averaged[ANALOG_STICK_RIGHT_X], calibration.stick_right.x_min,
	                     calibration.stick_right.x_max, calibration.stick_right.x_center_min,
	                     calibration.stick_right.x_center_max);
	report->stick_right_y =
	    scale_stick_axis(averaged[ANALOG_STICK_RIGHT_Y], calibration.stick_right.y_min,
	                     calibration.stick_right.y_max, calibration.stick_right.y_center_min,
	                     calibration.stick_right.y_center_max);
	if(stock_sticks)
	{
		int16_t sx[2], sy[2];

		ofw_stick_report(0, counts[ANALOG_STICK_LEFT_X], counts[ANALOG_STICK_LEFT_Y], &sx[0], &sy[0]);
		ofw_stick_report(1, counts[ANALOG_STICK_RIGHT_X], counts[ANALOG_STICK_RIGHT_Y], &sx[1], &sy[1]);
		report->stick_left_x = sx[0];
		report->stick_left_y = sy[0];
		report->stick_right_x = sx[1];
		report->stick_right_y = sy[1];
	}
	else
	{
		stick_out_set(0, report->stick_left_x, report->stick_left_y);
		stick_out_set(1, report->stick_right_x, report->stick_right_y);
	}
	if(stock_triggers)
	{
		/* 0x4549c: setting 62 trigger_mode 1 = millivolts, 2 = counts, no click; else calibrated */
		int16_t tmode = 0;
		uint8_t click[2] = { 0, 0 };
		int16_t out_v[2] = { 0, 0 };
		const int ch[2] = { ANALOG_TRIGGER_LEFT, ANALOG_TRIGGER_RIGHT };

		(void)ibex_setting_get(TRIGGER_MODE_SETTING, &tmode);
		trigger_mode_dbg = (uint8_t)tmode;
		for(int i = 0; i < 2; ++i)
		{
			if(tmode == 1)
			{
				out_v[i] = ofw_counts_to_mv(ch[i], counts[ch[i]]);
			}
			else if(tmode == 2)
			{
				out_v[i] = (int16_t)counts[ch[i]];
			}
			else
			{
				out_v[i] = (int16_t)ofw_trigger_step(&ofw_triggers[i], counts[ch[i]], &click[i]);
			}
		}
		report->trigger_left = out_v[0];
		report->trigger_right = out_v[1];
		/* the haptics need 0 .. 100 % of travel: in Steam's raw modes the report has millivolts or
		 * counts, where a released trigger is not 0 and a full pull is under 1000 away (v51.26) */
		haptics_trigger_update(
		    trigger_to_report(averaged[ANALOG_TRIGGER_LEFT], &calibration.trigger_left),
		    trigger_to_report(averaged[ANALOG_TRIGGER_RIGHT], &calibration.trigger_right));
		atomic_set(&triggers_active, tmode == 0 && (report->trigger_left > INT16_MAX / 20 ||
		                                            report->trigger_right > INT16_MAX / 20));
		if(click[0])
		{
			report->buttons |= BIT(CONTROLLER_BUTTON_LEFT_TRIGGER_CLICK);
		}
		if(click[1])
		{
			report->buttons |= BIT(CONTROLLER_BUTTON_RIGHT_TRIGGER_CLICK);
		}
		trigger_left_click_latched = false;
		trigger_right_click_latched = false;
		return 0;
	}
	report->trigger_left =
	    trigger_to_report(averaged[ANALOG_TRIGGER_LEFT], &calibration.trigger_left);
	report->trigger_right =
	    trigger_to_report(averaged[ANALOG_TRIGGER_RIGHT], &calibration.trigger_right);
	haptics_trigger_update(report->trigger_left, report->trigger_right);

	/* OFW setting 62 trigger_mode (6AE90BC5 @0x4549c): Steam Input switches to
	 * 1 = millivolts or 2 = raw SAADC counts and applies its own calibration;
	 * the digital click is not reported in those modes. */
	int16_t mode = 0;

	(void)ibex_setting_get(TRIGGER_MODE_SETTING, &mode);
	trigger_mode_dbg = (uint8_t)mode;
	/*
	 * Inactivity power-off looks at the processed trigger (0 % when released).
	 * In Steam's raw modes the report carries millivolts / counts, which are
	 * never 0, so after the Puck lost power the controller never switched off.
	 */
	atomic_set(&triggers_active, report->trigger_left > INT16_MAX / 20 ||
	                                 report->trigger_right > INT16_MAX / 20);
	if(mode == 1 || mode == 2)
	{
#if CONFIG_IBEX_TRIGGER_LOCK_HOST_MODE
		/*
		 * Steam asked for raw values so it can apply its own trigger math. Give it
		 * the voltage that corresponds to sc26re's own result instead (rest
		 * auto-zero, filter, dead zone), on the same calibration records Steam
		 * reads, so Steam's math lands exactly where ours did.
		 */
		const struct trigger_calibration *cals[2] = { &calibration.trigger_left,
		                                              &calibration.trigger_right };
		int16_t outs[2] = { report->trigger_left, report->trigger_right };

		for(int i = 0; i < 2; ++i)
		{
			int32_t e_idle;
			int32_t e_press;
			int32_t mv;

			if(!trigger_endpoints(i, cals[i], &e_idle, &e_press))
			{
				mv = averaged[i ? ANALOG_TRIGGER_RIGHT : ANALOG_TRIGGER_LEFT];
			}
			else
			{
				mv = e_idle + (int32_t)(((int64_t)outs[i] * (e_press - e_idle)) / INT16_MAX);
			}
			if(mode == 2 && host_mv[i] > 0)
			{
				mv = (int32_t)(((int64_t)mv * host_cnt[i]) / host_mv[i]);
			}
			outs[i] = (int16_t)CLAMP(mv, 0, INT16_MAX);
		}
		report->trigger_left = outs[0];
		report->trigger_right = outs[1];
#else
		ARG_UNUSED(host_cnt);
		ARG_UNUSED(host_mv);
		report->trigger_left = (int16_t)CLAMP(
		    mode == 1 ? averaged[ANALOG_TRIGGER_LEFT] : trigger_raw[0], 0, INT16_MAX);
		report->trigger_right = (int16_t)CLAMP(
		    mode == 1 ? averaged[ANALOG_TRIGGER_RIGHT] : trigger_raw[1], 0, INT16_MAX);
#endif
		trigger_left_click_latched = false;
		trigger_right_click_latched = false;
		return 0;
	}
	if(trigger_click_active(report->trigger_left, &trigger_left_click_latched))
	{
		report->buttons |= BIT(CONTROLLER_BUTTON_LEFT_TRIGGER_CLICK);
	}
	if(trigger_click_active(report->trigger_right, &trigger_right_click_latched))
	{
		report->buttons |= BIT(CONTROLLER_BUTTON_RIGHT_TRIGGER_CLICK);
	}

	return 0;
}
