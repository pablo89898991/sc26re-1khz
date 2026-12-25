/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "battery.h"
#include "calibration.h"
#include "analog.h"
#include "haptics.h"
#include "ibex_settings_registry.h"
#include "imu.h"
#include "olympus.h"
#include "pad_even.h"
#include "triton_state_report.h"
#if CONFIG_IBEX_OLYMPUS_I2C_FREQ_KHZ != 400
#include <hal/nrf_twim.h>
#endif
#include "olympus_config.h"
#include "puck_interface.h"
#include "sc26re_cfg.h"
#include "hwtest.h"

LOG_MODULE_REGISTER(olympus);

#define OLYMPUS_NODE DT_NODELABEL(olympus)
#define OLYMPUS_SENSOR_PAYLOAD_SIZE 76
#define OLYMPUS_ELECTRODE_BASELINE 40
#define OLYMPUS_TOUCH_THRESHOLD 1300 /* 6ACFF323 default (was 1200 in 6A628345) */
#define OLYMPUS_RELEASE_THRESHOLD 1000
#define OLYMPUS_NOISE_THRESHOLD 250
#define OLYMPUS_THRESHOLD_SCALE_DIVISOR 5
#define OLYMPUS_CLICK_THRESHOLD 780 /* OFW 6AE90BC5 (was 500) */
#define OLYMPUS_CLICK_RELEASE_THRESHOLD 680 /* OFW 6AE90BC5 (was 400) */
#define OLYMPUS_PRESSURE_MAX INT16_MAX
#define OLYMPUS_PRESSURE_FILTER_WEIGHT 4
#define OLYMPUS_GRIP_BASE_THRESHOLD 225
#define OLYMPUS_GRIP_THRESHOLD_PER_PERCENT 9
#define OLYMPUS_GRIP_TOUCH_PERCENT CONFIG_IBEX_GRIP_TOUCH_PERCENT
#define OLYMPUS_GRIP_RELEASE_PERCENT 80
#define OLYMPUS_DESCRIPTOR_ADDRESS 0x20
#define OLYMPUS_VENDOR_ID 0x0488
#define OLYMPUS_PRODUCT_ID_A 0xd0c1
#define OLYMPUS_PRODUCT_ID_B 0x1015
#define OLYMPUS_FRAME_STALE_MS 500
#define OLYMPUS_REPORT_BUTTON_MASK \
	(BIT(CONTROLLER_BUTTON_LEFT_TOUCHPAD_TOUCH) | \
	 BIT(CONTROLLER_BUTTON_LEFT_TOUCHPAD_CLICK) | BIT(CONTROLLER_BUTTON_LEFT_STICK_TOUCH) | \
	 BIT(CONTROLLER_BUTTON_LEFT_GRIP_TOUCH) | BIT(CONTROLLER_BUTTON_RIGHT_TOUCHPAD_TOUCH) | \
	 BIT(CONTROLLER_BUTTON_RIGHT_TOUCHPAD_CLICK) | \
	 BIT(CONTROLLER_BUTTON_RIGHT_STICK_TOUCH) | BIT(CONTROLLER_BUTTON_RIGHT_GRIP_TOUCH))

static const struct i2c_dt_spec olympus_i2c = I2C_DT_SPEC_GET(OLYMPUS_NODE);
static const struct gpio_dt_spec olympus_irq = GPIO_DT_SPEC_GET(OLYMPUS_NODE, int_gpios);
static const struct gpio_dt_spec olympus_reset = GPIO_DT_SPEC_GET(OLYMPUS_NODE, reset_gpios);

static struct gpio_callback olympus_irq_callback;
K_SEM_DEFINE(olympus_irq_sem, 0, 1);
K_MUTEX_DEFINE(olympus_report_mutex);
/* Keep shell queries from interleaving with the two reads of a sensor frame. */
K_MUTEX_DEFINE(olympus_io_mutex);
static atomic_t olympus_ready;
static struct controller_report olympus_report;
static bool olympus_report_valid;
static struct olympus_debug_snapshot olympus_debug;
static uint32_t olympus_frame_count;
static int64_t olympus_last_valid_frame_ms;
static struct k_thread olympus_thread;
static K_THREAD_STACK_DEFINE(olympus_thread_stack, 2048);

/*
 * OFW 6AE90BC5 trackpad position filter (0x1c03c / 0x3c2f8), enabled by setting 65
 * trackpad_filt_ctrl (default 1): a One Euro filter on each axis in +-16383 units with
 * min cutoff 0.001 Hz, beta 0.1, derivative cutoff 1.2 Hz, the cutoff only decaying by 1% per
 * sample. OFW assumes a fixed 250 Hz frame rate; here the measured frame interval is used.
 */
#define OLYMPUS_EURO_MIN_CUTOFF_HZ 0.001f
#define OLYMPUS_EURO_BETA 0.1f
#define OLYMPUS_EURO_D_CUTOFF_HZ 1.2f
#define OLYMPUS_EURO_DEFAULT_RATE_HZ 250.0f

struct one_euro_filter
{
	bool primed;
	float x;
	float raw;
	float dx;
	float cutoff;
};

static float one_euro_alpha(float cutoff_hz, float rate_hz)
{
	float tau = 1.0f / (2.0f * 3.14159265f * cutoff_hz);

	return 1.0f / (1.0f + tau * rate_hz);
}

/*
 * Report meter "trackpad smoothing" 1..10 (5 = OFW values). Each step away from
 * 5 halves/doubles the minimum cutoff and scales beta by sqrt(2): higher =
 * smoother but laggier at slow speeds.
 */
static float euro_min_cutoff = OLYMPUS_EURO_MIN_CUTOFF_HZ;
static float euro_beta = OLYMPUS_EURO_BETA;

static void euro_apply_strength(int16_t strength)
{
	int steps = 5 - CLAMP(strength, 1, 10);

	euro_min_cutoff = OLYMPUS_EURO_MIN_CUTOFF_HZ * powf(2.0f, (float)steps);
	euro_beta = OLYMPUS_EURO_BETA * powf(1.41421356f, (float)steps);
}

static float one_euro_step(struct one_euro_filter *f, float value, float rate_hz)
{
	float d = 0.0f;
	float a_d = one_euro_alpha(OLYMPUS_EURO_D_CUTOFF_HZ, rate_hz);
	float cutoff;
	float a;

	if(!f->primed)
	{
		f->primed = true;
		f->x = value;
		f->raw = value;
		f->dx = 0.0f;
		f->cutoff = 0.0f;
		return value;
	}
	d = (value - f->raw) * rate_hz;
	f->raw = value;
	f->dx = f->dx + a_d * (d - f->dx);
	cutoff = euro_min_cutoff + euro_beta * fabsf(f->dx);
	if(f->cutoff > cutoff && f->cutoff * 0.99f >= cutoff)
	{
		cutoff = f->cutoff * 0.99f;
	}
	f->cutoff = cutoff;
	a = one_euro_alpha(cutoff, rate_hz);
	f->x = f->x + a * (value - f->x);
	return f->x;
}

/*
 * Valve's trackpad position step (OFW 6AE90BC5 0x1c0b0 and what it calls), ported operation for
 * operation so the float results match bit for bit (checked against the stock binary in an ARM
 * emulator, tools/ofw_emu): normalised position -> +-16383, the One Euro filter (setting 65),
 * the trackball rotation (settings 24 and 2, opposite ways on the two pads), x2, the touch
 * stabiliser (setting 80 = 2), y inverted.
 */
struct ofw_lowpass
{
	float y;
	float prev;
	bool primed;
};

struct ofw_euro
{
	float rate;
	float min_cutoff;
	float beta;
	float d_cutoff;
	struct ofw_lowpass x;
	struct ofw_lowpass dx;
	float cutoff;
	float a_d;
};

/* 0x45232: holds the position after a touch until the finger has moved, then eases back */
struct ofw_stab
{
	int8_t mode;   /* 0 none, 1 holding, 2 following */
	uint8_t last;  /* the flags of the previous step (bit 0 = touched) */
	int32_t x0;    /* the position given out last */
	int32_t y0;
	int32_t px;    /* the raw position of the previous step */
	int32_t py;
};

#define OFW_STAB_MOVE 4369 /* stock config 0x5e4d7: leave the hold after this distance */
#define OFW_STAB_SPEED 0   /* ... and ease back while the finger moves faster than this */

static float ofw_alpha(float cutoff, float rate)
{
	float tau = 1.0f / (cutoff * 6.2831855f);
	float te = 1.0f / rate;

	return 1.0f / (tau / te + 1.0f);
}

static float ofw_lowpass_step(struct ofw_lowpass *f, float v, float a)
{
	if(!f->primed)
	{
		f->primed = true;
		f->y = v;
	}
	f->prev = v;
	f->y = fmaf(v, a, (1.0f - a) * f->y);
	return f->y;
}

static void ofw_euro_reset(struct ofw_euro *f)
{
	*f = (struct ofw_euro){ .rate = 250.0f, .min_cutoff = 0.001f, .beta = 0.1f, .d_cutoff = 1.2f };
	f->a_d = ofw_alpha(f->d_cutoff, f->rate);
}

static float ofw_euro_step(struct ofw_euro *f, float v)
{
	float d = f->x.primed ? (v - f->x.prev) * f->rate : 0.0f;
	float c;

	d = ofw_lowpass_step(&f->dx, d, f->a_d);
	c = fmaf(f->beta, fabsf(d), f->min_cutoff);
	if(f->cutoff > c)
	{
		float decayed = f->cutoff * 0.99f;

		if(decayed >= c)
		{
			c = decayed;
		}
	}
	f->cutoff = c;
	return ofw_lowpass_step(&f->x, v, ofw_alpha(c, f->rate));
}

/* 0x45080: |(dx, dy)| without a square root, in the same units */
static uint32_t ofw_distance(int32_t a, int32_t b)
{
	uint32_t hi, lo, r;

	a = a < 0 ? -a : a;
	b = b < 0 ? -b : b;
	if(b > a)
	{
		lo = (uint32_t)a;
		hi = (uint32_t)b;
	}
	else
	{
		lo = (uint32_t)b;
		hi = (uint32_t)a;
	}
	r = 1007U * hi + 441U * lo;
	if(hi < (lo << 4))
	{
		r -= 40U * hi;
	}
	return (r + 512U) >> 10;
}

/* 0x450b8: follow the finger's movement from the last output, easing 1/8 of the gap per step */
static void ofw_stab_follow(struct ofw_stab *s, int32_t x, int32_t y, int32_t *ox, int32_t *oy)
{
	int32_t dx = x - s->px;
	int32_t dy = y - s->py;
	int32_t fx = s->x0 + dx;
	int32_t fy = s->y0 + dy;

	if(ofw_distance(dx, dy) > OFW_STAB_SPEED)
	{
		if(fx != x)
		{
			int32_t t = (x - fx) >> 3;

			fx += fx < x ? t + 1 : t - 1;
		}
		if(fy != y)
		{
			int32_t t = (y - fy) >> 3;

			fy += fy < y ? t + 1 : t - 1;
		}
	}
	*ox = fx;
	*oy = fy;
}

/* 0x4512c for a touched pad (the only way the stock step calls it) */
static void ofw_stab_step(struct ofw_stab *s, int32_t *x, int32_t *y)
{
	const int32_t rx = *x, ry = *y;

	if(!(s->last & 1U))
	{
		s->mode = 1; /* touch-down: hold here */
	}
	else if(s->mode == 1)
	{
		if(ofw_distance(rx - s->x0, ry - s->y0) > OFW_STAB_MOVE)
		{
			s->mode = 2;
			ofw_stab_follow(s, rx, ry, x, y);
		}
		else
		{
			*x = s->x0;
			*y = s->y0;
		}
	}
	else if(s->mode == 2)
	{
		ofw_stab_follow(s, rx, ry, x, y);
	}
	else
	{
		return;
	}
	s->last = 1U;
	s->x0 = *x;
	s->y0 = *y;
	s->px = rx;
	s->py = ry;
}

/* sin, cos x 8192 per degree for 0..4 and per 5 degrees for 0..355: the stock tables 0x56da0 and
 * 0x56db4, as they are (rounded their own way, so not computed here) */
static const int16_t ofw_trig1[5][2] = { {0, 8192}, {142, 8190}, {285, 8187}, {428, 8180}, {571, 8172} };
static const int16_t ofw_trig5[72][2] = {
	{0, 8192}, {713, 8160}, {1422, 8067}, {2120, 7912}, {2801, 7697}, {3462, 7424}, {4095, 7094}, {4698, 6710}, {5265, 6275}, {5792, 5792}, {6275, 5265}, {6710, 4698}, {7094, 4096}, {7424, 3462}, {7697, 2801}, {7912, 2120}, {8067, 1422}, {8160, 713}, {8191, 0}, {8160, -713}, {8067, -1422}, {7912, -2120}, {7697, -2801}, {7424, -3462}, {7094, -4095}, {6710, -4698}, {6275, -5265}, {5792, -5792}, {5265, -6275}, {4698, -6710}, {4096, -7094}, {3462, -7424}, {2801, -7697}, {2120, -7912}, {1422, -8067}, {713, -8160}, {0, -8191}, {-713, -8160}, {-1422, -8067}, {-2120, -7912}, {-2801, -7697}, {-3462, -7424}, {-4095, -7094}, {-4698, -6710}, {-5265, -6275}, {-5792, -5792}, {-6275, -5265}, {-6710, -4698}, {-7094, -4096}, {-7424, -3462}, {-7697, -2801}, {-7912, -2120}, {-8067, -1422}, {-8160, -713}, {-8191, 0}, {-8160, 713}, {-8067, 1422}, {-7912, 2120}, {-7697, 2801}, {-7424, 3462}, {-7094, 4095}, {-6710, 4698}, {-6275, 5265}, {-5792, 5792}, {-5265, 6275}, {-4698, 6710}, {-4096, 7094}, {-3462, 7424}, {-2801, 7697}, {-2120, 7912}, {-1422, 8067}, {-713, 8160} };

/* 0x3c3c0 */
static void ofw_rotate(int32_t *x, int32_t *y, int32_t angle)
{
	int32_t s, c, nx, ny;

	if(angle < 0)
	{
		angle += 360;
	}
	if((uint32_t)(angle - 5) <= 350U)
	{
		s = ofw_trig5[angle / 5][0];
		c = ofw_trig5[angle / 5][1];
	}
	else if(angle <= 4)
	{
		s = ofw_trig1[angle][0];
		c = ofw_trig1[angle][1];
	}
	else
	{
		s = -ofw_trig1[360 - angle][0];
		c = ofw_trig1[360 - angle][1];
	}
	nx = s * *y + c * *x;
	ny = c * *y - s * *x;
	*x = (nx < 0 ? nx + 8191 : nx) >> 13;
	*y = (ny < 0 ? ny + 8191 : ny) >> 13;
}

/*
 * Valve's trackpad core (stock 0x3d590): electrodes -> touch and a normalised 0..1 position, ported
 * operation for operation (tools/ofw_emu checks it against the stock binary). Differences from
 * this firmware's earlier version: the edge pressure pairs each axis' peak with the OTHER axis'
 * position (as the stock code does), the release blend uses the stock lerp / fma rounding.
 */
struct ofw_core
{
	bool touched;     /* [0] */
	float nx;         /* [4] */
	float ny;         /* [8] */
	int32_t tp;       /* [12] touch pressure */
	int32_t ftp;      /* [16] filtered touch pressure */
	float blend;      /* [20] */
	int16_t thr_on;   /* [28] setting 72 */
	int16_t thr_off;  /* [30] setting 73 */
	bool cal_on;      /* [32] setting 66 > 0 */
};

/* 0x3c380 */
static float ofw_lerp(float x, float x0, float x1, float y0, float y1)
{
	float t = (x - x0) / (x1 - x0);
	float u = 1.0f;

	if(!(t > 1.0f))
	{
		u = t >= 0.0f ? t : 0.0f;
	}
	return fmaf(u, y1 - y0, y0);
}

/* 0x4fc3c */
static float ofw_centroid(const int32_t *v)
{
	int32_t w = 0, t = 0;

	for(int i = 0; i < 8; ++i)
	{
		w += i * v[i];
		t += v[i];
	}
	return ((float)w / (float)t) / 7.0f;
}

static float ofw_edge(float v)
{
	float d = fabsf(v - 0.5f);

	if(d > 0.35f)
	{
		float e = d - 0.35f;
		float a = (e * 7.0f) * e;

		v = v > 0.5f ? v + a : v - a;
	}
	return v;
}

/* 0x3d544 */
static int32_t ofw_edge_pressure(int32_t peak, float v)
{
	float d = fabsf(v - 0.5f);

	if(d > 0.35f)
	{
		return (int32_t)((float)peak * ofw_lerp(d, 0.35f, 0.5f, 1.0f, 3.0f));
	}
	return peak;
}

__attribute__((noinline, used)) void olympus_pad_core(struct ofw_core *c, const int32_t *xs,
                                                      const int32_t *ys, const float *cal)
{
	const float px = c->nx, py = c->ny;
	int32_t a[8], b[8], pa = INT32_MIN, pb = INT32_MIN, ea, eb;
	float x, y;

	for(int i = 0; i < 8; ++i)
	{
		a[i] = MAX(xs[i], 40) - 40;
		pa = MAX(pa, a[i]);
		b[i] = MAX(ys[i], 40) - 40;
		pb = MAX(pb, b[i]);
	}
	if(!c->touched && c->thr_on > 3 * MAX(pa, pb))
	{
		c->nx = 0.5f;
		c->ny = 0.5f;
		return;
	}
	x = ofw_edge(ofw_centroid(a));
	if(c->cal_on)
	{
		x = (x - cal[0]) / cal[1];
	}
	c->nx = x;
	y = ofw_edge(ofw_centroid(b));
	if(c->cal_on)
	{
		y = (y - cal[2]) / cal[3];
	}
	c->ny = y;
	ea = ofw_edge_pressure(pa, y);
	eb = ofw_edge_pressure(pb, x);
	c->tp = MAX(eb, ea);
	if(!c->touched)
	{
		c->ftp = c->tp;
		c->touched = c->tp > c->thr_on;
	}
	else
	{
		int32_t f = (7 * c->ftp + c->tp) / 8;
		float blend = 1.0f;

		c->ftp = f;
		if(c->tp > c->thr_off && c->thr_off < f - 200 && c->tp < f - 200)
		{
			blend = ofw_lerp((float)c->tp, (float)c->thr_off, (float)(f - 200), 0.2f, 1.0f);
		}
		c->blend = blend;
		c->nx = fmaf(x - px, blend, px);
		c->ny = fmaf(y - py, blend, py);
		c->touched = c->tp > c->thr_off;
	}
	if(!c->touched)
	{
		c->nx = 0.5f;
		c->ny = 0.5f;
	}
}

struct olympus_steam_pad
{
	bool filter;     /* setting 65 */
	bool rotate;     /* setting 24 */
	int16_t angle;   /* setting 2, degrees */
	bool stabilise;  /* setting 80 == 2 */
	bool stock;      /* Stock trackpads: Valve's filter at its fixed 250/s */
	int16_t strength; /* this firmware's smoothing 1..10 (5 = Valve's) */
	float rate_hz;   /* this firmware's filter: the measured frame rate */
};

struct olympus_pad_state
{
	bool touched;
	bool stick_touched;
	bool pad_clicked;
	bool grip_touched;
	bool click_filter_initialized;
	bool grip_filter_initialized;
	uint8_t click_sample_index;
	uint8_t grip_sample_index;
	int16_t click_samples[2];
	int16_t grip_samples[2];
	/* hands-off level the grip reading has drifted to (x16), see grip_drift_update() */
	int32_t grip_rest_x16;
	int32_t grip_floor;     /* lowest hands-off reading since power-on (+1, 0 = none yet) */
	int64_t grip_band_since_ms;
	int64_t grip_rest_at_ms;
	float filtered_x;
	float filtered_y;
	struct one_euro_filter euro_x;
	struct one_euro_filter euro_y;
	uint32_t euro_last_cycles;
	struct ofw_core core;
	struct ofw_euro ofw_x;
	struct ofw_euro ofw_y;
	struct ofw_stab stab;
	int32_t filtered_touch_pressure;
	int16_t filtered_pressure;
};

static struct olympus_pad_state left_pad;
static struct olympus_pad_state right_pad;


static int16_t registry_setting_or_default(uint8_t id, int16_t fallback)
{
	int16_t value;

	return ibex_setting_get(id, &value) ? value : fallback;
}

/* User overrides from the report meter; 0 = default. Persisted in user/capsense. */
#define CAPSENSE_USER_PATH "user/capsense"
static uint16_t cap_user_stick_on;
static uint16_t cap_user_stick_off;
static uint16_t cap_user_grip_on;

/*
 * Stick capacitive touch thresholds. User override first, then a non-zero
 * Kconfig value, then the host setting (olympus_click_press / _release).
 */
static int16_t stick_touch_press_threshold(void)
{
	if(cap_user_stick_on > 0)
	{
		return (int16_t)MIN(cap_user_stick_on, INT16_MAX);
	}
	if(CONFIG_IBEX_STICK_TOUCH_PRESS > 0)
	{
		return CONFIG_IBEX_STICK_TOUCH_PRESS;
	}
	return registry_setting_or_default(IBEX_SETTING_OLYMPUS_CLICK_PRESS, OLYMPUS_CLICK_THRESHOLD);
}

static int16_t stick_touch_release_threshold(void)
{
	if(cap_user_stick_on > 0)
	{
		uint16_t off = cap_user_stick_off > 0 ? cap_user_stick_off : (cap_user_stick_on * 4U) / 5U;

		return (int16_t)MIN(MIN(off, cap_user_stick_on), INT16_MAX);
	}
	if(CONFIG_IBEX_STICK_TOUCH_PRESS > 0)
	{
		return CONFIG_IBEX_STICK_TOUCH_RELEASE > 0
		           ? CONFIG_IBEX_STICK_TOUCH_RELEASE
		           : (int16_t)((CONFIG_IBEX_STICK_TOUCH_PRESS * 4) / 5);
	}
	return registry_setting_or_default(IBEX_SETTING_OLYMPUS_CLICK_RELEASE,
	                                   OLYMPUS_CLICK_RELEASE_THRESHOLD);
}

static int32_t scaled_setting_or_default(uint8_t id, int16_t fallback)
{
	int32_t scaled = MAX((int32_t)registry_setting_or_default(id, fallback), 0) /
	                 OLYMPUS_THRESHOLD_SCALE_DIVISOR;

	return MAX(scaled, fallback);
}

/*
 * v51.22: the pad pressure exactly as Valve's 6AE90BC5 computes it (init 0x1c1ec / 0x3c54c, step
 * 0x1c274 / 0x3c590), checked against it in tools/ofw_emu/prs_test.py:
 *  - normalised = (filtered - (min + 5 % of range)) / (range - 10 % of range), no clamp;
 *  - click on above activation + 0.08, off below activation - 0.08 (strict, no clamp);
 *  - click pressure setting below 0 = activation 100 % (it was "click off" here);
 *  - report = usat15(trunc(scale / 2000 * 32767 * normalised));
 *  - off when there is no calibration, mode 1 with min 0x7fff, or scale 0.
 */
struct ofw_prs
{
	bool on;
	float min, max;
	float act, hyst;
	float k;
};

static int32_t ofw_f2i(float v)       /* vcvt.s32.f32: truncate, saturate, NaN = 0 */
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

__attribute__((noinline)) void olympus_pad_pressure_init(struct ofw_prs *p, uint16_t mode, int16_t cmin,
                                                         int16_t cmax, uint16_t scale, int16_t setting)
{
	int32_t first, second;

	*p = (struct ofw_prs){ 0 };
	if(mode == 1U)
	{
		first = cmax;
		second = cmin;
	}
	else if(mode == 128U)
	{
		first = (int16_t)(cmax - cmin);
		second = 0;
	}
	else
	{
		return;
	}
	if(second == 0x7fff || scale == 0U)
	{
		return;
	}
	p->on = true;
	p->min = (float)second;
	p->max = (float)first;
	p->act = (setting < 0 ? 100.0f : (float)setting) / 100.0f;
	p->hyst = 8.0f / 100.0f;
	p->k = (float)scale / 2000.0f;
}

__attribute__((noinline)) uint16_t olympus_pad_pressure_step(const struct ofw_prs *p, int16_t filtered,
                                                             bool *click)
{
	float v = (float)filtered;
	float mn = p->min, mx = p->max;
	float range, t, span, n;

	if(!p->on)
	{
		*click = false;
		return 0;
	}
	if(mx == 0.0f)
	{
		mn = mx = v;
	}
	range = mx - mn;
	if(range == 0.0f)
	{
		n = 0.0f;
	}
	else
	{
		t = (5.0f * 0.01f) * range;
		span = fmaf(-t, 2.0f, range);
		n = (v - (mn + t)) / span;
		if(*click)
		{
			if(p->act - p->hyst > n)
			{
				*click = false;
			}
		}
		else if(p->act + p->hyst < n)
		{
			*click = true;
		}
	}
	return (uint16_t)CLAMP(ofw_f2i((p->k * 32767.0f) * n), 0, INT16_MAX);
}

static void pad_pressure_setup(bool right, struct ofw_prs *p)
{
	enum calibration_side side = right ? CALIBRATION_RIGHT : CALIBRATION_LEFT;
	uint8_t id = right ? IBEX_SETTING_RIGHT_TRACKPAD_CLICK_PRESSURE
	                   : IBEX_SETTING_LEFT_TRACKPAD_CLICK_PRESSURE;
	struct pressure_calibration c;

	if(!calibration_pressure_snapshot(side, &c))
	{
		*p = (struct ofw_prs){ 0 };
		return;
	}
	olympus_pad_pressure_init(p, c.mode, c.min, c.max, c.pressure_scale,
	                          registry_setting_or_default(id, 40));
}

/* debug only: the raw pressure the click turns on (or off, active) at */
static int32_t pad_click_threshold(const struct ofw_prs *p, bool active)
{
	float range = p->max - p->min;
	float t = (5.0f * 0.01f) * range;
	float n = active ? p->act - p->hyst : p->act + p->hyst;

	if(!p->on)
	{
		return 0;
	}
	return ofw_f2i(p->min + t + n * fmaf(-t, 2.0f, range));
}

/* stock 0x3d094: on = (percent * 0.5 + 12.5) / 100 * 1800, off = release % / 100 * on, in floats
 * truncated (the integer 9 * percent + 225 used before came out 1 higher at a few percents) */
__attribute__((noinline)) void olympus_grip_thresholds(uint16_t percent, uint16_t release,
                                                      uint16_t *on, uint16_t *off)
{
	float a = fmaf((float)percent, 0.5f, 12.5f);
	uint32_t o = (uint32_t)((a / 100.0f) * 1800.0f);

	*on = (uint16_t)o;
	*off = (uint16_t)(uint32_t)(((float)release / 100.0f) * (float)(int32_t)*on);
}

static int32_t grip_touch_threshold(void)
{
	uint16_t on, off;

	if(cap_user_grip_on > 0)
	{
		return cap_user_grip_on;
	}
	int16_t percent = registry_setting_or_default(IBEX_SETTING_OLYMPUS_GRIP_TOUCH_PERCENT,
	                                              OLYMPUS_GRIP_TOUCH_PERCENT);

	olympus_grip_thresholds((uint16_t)MAX(percent, 0), 0, &on, &off);
	return on;
}

static int32_t grip_release_threshold(int32_t touch_threshold)
{
	uint16_t on, off;
	int16_t percent = registry_setting_or_default(IBEX_SETTING_OLYMPUS_GRIP_RELEASE_PERCENT,
	                                              OLYMPUS_GRIP_RELEASE_PERCENT);

	percent = CLAMP(percent, 0, 100);
	on = (uint16_t)CLAMP(touch_threshold, 0, UINT16_MAX);
	off = (uint16_t)(uint32_t)(((float)percent / 100.0f) * (float)(int32_t)on);
	return off;
}

/*
 * v51.22: on battery Valve's driver (0x3d1e8) scales the readings up, as they come out lower
 * without a charger's ground: trackpad electrodes x1.25, pad click x1.2, grip x1.5 (float,
 * truncated). On a charger or cable (its BC1.2 detection found a port type) it leaves them.
 * This firmware used to scale only the grips (x3/2, and the Puck counted as a cable), so the
 * trackpads were less sensitive than stock over the Puck and Bluetooth.
 */
static bool olympus_on_battery;

static bool olympus_charger_detected(void)
{
#if CONFIG_IBEX_BATTERY
	struct controller_battery_report report;

	if(battery_get_status(&report) == 0)
	{
		return report.charger_type != 0;
	}
#endif
	return transport_usb_attached();
}

static int32_t ofw_battery_scale(int32_t v, float k)
{
	return olympus_on_battery ? (int32_t)((float)v * k) : v;
}

static int16_t grip_raw_for_source_state(int16_t raw)
{
	return (int16_t)ofw_battery_scale(raw, 1.5f);
}

/*
 * Grip drift (v51.4). The capacitive grip reading with no hand on it is zeroed only when the
 * sensor chip starts; warmth and humidity from the hand then push it up. Once it creeps above
 * the release level (80 % of the touch level) the grip turns on and never turns off again
 * until the controller is switched off. So the firmware follows the hands-off level:
 *  - while the grip is off, the rest level follows the reading: down at once, up slowly
 *    (half way in ~3 s) and only while the reading is within a quarter of the touch level
 *    above it (a hand comes in faster and higher), and at most grip_drift % of the touch
 *    level (default 60) of drift;
 *  - the touch and release levels move up by how far the rest level has risen above the
 *    lowest hands-off reading since power-on (that is the drift);
 * grip_drift = 0 turns all of this off (stock behaviour).
 */
#define GRIP_REST_UP_SHIFT 12      /* rest level moves (reading - rest) / 4096 per ms up: half way in ~2.8 s */

static int32_t grip_drift_update(struct olympus_pad_state *state, int32_t value,
                                 int32_t touch, int32_t release)
{
	/* stock grips: no drift tracking, as Valve's firmware */
	int32_t cap_pct = sc26re_cfg_get(SC26RE_CFG_GRIP_STOCK) == 1 ? 0 : sc26re_cfg_get(SC26RE_CFG_GRIP_DRIFT);
	int64_t now = k_uptime_get();
	int32_t cap_x16, rest, dt;

	if(cap_pct <= 0)
	{
		state->grip_rest_x16 = 0;
		return 0;
	}
	cap_x16 = (touch * cap_pct / 100) * 16;
	dt = (int32_t)CLAMP(now - state->grip_rest_at_ms, 0, 100);
	state->grip_rest_at_ms = now;
	rest = state->grip_rest_x16 / 16;

	if(state->grip_floor == 0 && !state->grip_touched)
	{
		/* the first reading is the hands-off level to follow from */
		state->grip_rest_x16 = MAX(value, 0) * 16;
	}
	if(!state->grip_touched)
	{
		int32_t target_x16 = MAX(value, 0) * 16;

		if(target_x16 < state->grip_rest_x16)
		{
			state->grip_rest_x16 = target_x16;
		}
		else if(target_x16 - state->grip_rest_x16 < touch * 16 / 4)
		{
			/* only small, slow changes are drift; a hand coming closer jumps far above the
			 * rest level and must not be learned */
			int32_t step = ((target_x16 - state->grip_rest_x16) * dt) >> GRIP_REST_UP_SHIFT;

			state->grip_rest_x16 += MAX(step, target_x16 > state->grip_rest_x16 ? 1 : 0);
		}
		state->grip_band_since_ms = 0;
	}
	/* v51.4 test 3: no "stuck for 8 s" release any more. A light real grip reads between the release
	 * and the touch level too, so the grip turned off under the hand after 8 s (and Steam then
	 * moved the trigger haptics from the grips to the trackpads). */
	/* v51.4 test 5: the thresholds move only by how far the hands-off level has risen above the
	 * lowest it was. The hands-off reading need not be near 0: on battery it is x1.5, and a
	 * controller can rest at 500-700. Taking the whole rest level off the reading (test 2-4)
	 * then left a real hand below the touch level: the grips never turned on, and Steam moved
	 * the trigger haptics to the trackpads. */
	if(!state->grip_touched && (state->grip_floor == 0 || value + 1 < state->grip_floor))
	{
		state->grip_floor = MAX(value, 0) + 1;
	}
	ARG_UNUSED(release);
	ARG_UNUSED(rest);
	return CLAMP(state->grip_rest_x16 / 16 - (state->grip_floor - 1), 0, cap_x16 / 16);
}

static int32_t two_sample_mean(const int16_t samples[2])
{
	return ((int32_t)samples[0] + samples[1]) / 2;
}

BUILD_ASSERT(sizeof(struct olympus_global_config) == 7);
BUILD_ASSERT(sizeof(struct olympus_group_config) == 26);
BUILD_ASSERT(sizeof(struct olympus_measurement_config) == 41);
BUILD_ASSERT(sizeof(struct olympus_noise_config) == 9);
BUILD_ASSERT(sizeof(struct olympus_unk516_config) == 7);
BUILD_ASSERT(sizeof(struct olympus_channel_reference) == 2);
BUILD_ASSERT(sizeof(struct olympus_result_map) == 136);
BUILD_ASSERT(sizeof(struct olympus_compensation_slot) == 6);
BUILD_ASSERT(sizeof(struct olympus_unk519_config) == 4);
BUILD_ASSERT(sizeof(struct olympus_result_route) == 6);
BUILD_ASSERT(sizeof(struct olympus_u16_config) == 2);
BUILD_ASSERT(sizeof(olympus_group_configs) == 5 * 26);
BUILD_ASSERT(sizeof(olympus_measurement_configs) == 9 * 41);
BUILD_ASSERT(sizeof(olympus_noise_configs) == 9 * 9);
BUILD_ASSERT(sizeof(olympus_unk516_configs) == 9 * 7);
BUILD_ASSERT(sizeof(olympus_result_maps) == 2 * 136);
BUILD_ASSERT(sizeof(olympus_compensation_slots) == 16 * 6);
BUILD_ASSERT(sizeof(olympus_unk519_configs) == 1 * 4);
BUILD_ASSERT(sizeof(olympus_result_routes) == 20 * 6);
BUILD_ASSERT(sizeof(olympus_result_route_limits) == 1 * 2);

static uint8_t checksum(const uint8_t *data, size_t size)
{
	uint8_t sum = 0;

	for(size_t i = 0; i < size; ++i)
	{
		sum += data[i];
	}
	return sum;
}

static int olympus_write_register(uint32_t address, const uint8_t *data, uint8_t size)
{
	uint8_t packet[9 + OLYMPUS_MAX_PAYLOAD_SIZE] = {
		[1] = 0x09,
	};

	if(size > OLYMPUS_MAX_PAYLOAD_SIZE)
	{
		return -E2BIG;
	}

	sys_put_le32(address, &packet[2]);
	packet[6] = size;
	memcpy(&packet[8], data, size);
	packet[8 + size] = checksum(packet, 8 + size);

	/* The factory driver leaves roughly two milliseconds between commands. */
	k_sleep(K_MSEC(2));
	return i2c_write_dt(&olympus_i2c, packet, size + 9);
}

static int olympus_read_register_mode(uint32_t address, uint8_t *data, uint8_t size, bool raw)
{
	/* 0x0901 uses CustomMeas virtual addresses; 0x0903 reads CPU memory. */
	uint8_t request[8] = {
		[0] = raw ? 0x03 : 0x01,
		[1] = 0x09,
	};
	uint8_t response[3 + OLYMPUS_MAX_PAYLOAD_SIZE];
	int err;

	if(size > OLYMPUS_MAX_PAYLOAD_SIZE)
	{
		return -E2BIG;
	}

	sys_put_le32(address, &request[2]);
	request[6] = size;
	k_sleep(K_MSEC(2));

	err = i2c_write_read_dt(&olympus_i2c, request, sizeof(request), response, size + 3);
	if(err)
	{
		return err;
	}
	if(sys_get_le16(response) != size + 3 || checksum(response, size + 2) != response[size + 2])
	{
		return -EBADMSG;
	}

	memcpy(data, &response[2], size);
	return 0;
}

static int olympus_read_register(uint32_t address, uint8_t *data, uint8_t size)
{
	return olympus_read_register_mode(address, data, size, false);
}

static int olympus_apply_factory_config(void)
{
	struct olympus_global_config activation;
	struct olympus_group_config group_config;
	int err;

	/*
	 * The normal factory path disables an already-running device before
	 * replacing its configuration.
	 */
	err = olympus_read_register(OLYMPUS_GLOBAL_BASE, (uint8_t *)&activation, sizeof(activation));
	if(err)
	{
		return err;
	}
	activation.enable = 0;
	err = olympus_write_register(OLYMPUS_GLOBAL_BASE, (const uint8_t *)&activation,
	                             sizeof(activation));
	if(err)
	{
		return err;
	}

	for(size_t block_index = 0; block_index < ARRAY_SIZE(olympus_config_blocks); ++block_index)
	{
		const struct olympus_config_block *block = &olympus_config_blocks[block_index];

		for(uint16_t record = 0; record < block->count; ++record)
		{
			err = olympus_write_register(block->base + (uint32_t)record * OLYMPUS_RECORD_STRIDE,
			                             &block->data[record * block->record_size],
			                             block->record_size);

			if(err)
			{
				LOG_ERR("config block %u record %u failed: %d", (unsigned int)block_index, record,
				        err);
				return err;
			}
		}
	}

	/*
	 * Valve's normal-mode post-pass reads each group config back and sets
	 * the request-calibration flag before starting measurements.
	 */
	for(uint32_t record = 0; record < ARRAY_SIZE(olympus_group_configs); ++record)
	{
		uint32_t address = OLYMPUS_GROUP_BASE + record * OLYMPUS_RECORD_STRIDE;

		err = olympus_read_register(address, (uint8_t *)&group_config, sizeof(group_config));
		if(err)
		{
			return err;
		}
		group_config.calibration_flags |= OLYMPUS_GROUP_REQUEST_CALIBRATION;
		err = olympus_write_register(address, (const uint8_t *)&group_config, sizeof(group_config));
		if(err)
		{
			return err;
		}
	}

	return olympus_write_register(OLYMPUS_GLOBAL_BASE, (const uint8_t *)&olympus_active_config,
	                              sizeof(olympus_active_config));
}

int olympus_read_descriptor(uint8_t descriptor[OLYMPUS_DESCRIPTOR_SIZE])
{
	uint8_t address[2];
	int err;

	sys_put_le16(OLYMPUS_DESCRIPTOR_ADDRESS, address);
	k_mutex_lock(&olympus_io_mutex, K_FOREVER);
	err = i2c_write_read_dt(&olympus_i2c, address, sizeof(address), descriptor,
	                        OLYMPUS_DESCRIPTOR_SIZE);
	k_mutex_unlock(&olympus_io_mutex);
	return err;
}

int olympus_debug_read(uint32_t address, uint8_t *data, uint8_t size, bool raw)
{
	int err;

	if(atomic_get(&olympus_ready) == 0)
	{
		return -ENODEV;
	}
	k_mutex_lock(&olympus_io_mutex, K_FOREVER);
	err = olympus_read_register_mode(address, data, size, raw);
	k_mutex_unlock(&olympus_io_mutex);
	return err;
}

int olympus_fw_info(uint16_t *product, uint16_t *version, uint32_t *rev)
{
	/* the trackpad firmware revision as Valve's firmware reads it before its "Timp" update:
	 * 29 bytes of CustomMeas space at 0x20000808, the word at 8 without the top 4 bits
	 * (stock 6AE90BC5 ships 0x071e2b59, 6AF5F23B ships 0x0c12fe05) */
	uint8_t descriptor[OLYMPUS_DESCRIPTOR_SIZE];
	uint8_t data[29];
	int err;

	if(atomic_get(&olympus_ready) == 0)
	{
		return -ENODEV;
	}
	err = olympus_read_descriptor(descriptor);
	if(err)
	{
		return err;
	}
	*product = sys_get_le16(&descriptor[22]);
	*version = sys_get_le16(&descriptor[24]);
	k_mutex_lock(&olympus_io_mutex, K_FOREVER);
	err = olympus_read_register_mode(0x20000808U, data, sizeof(data), false);
	k_mutex_unlock(&olympus_io_mutex);
	if(err)
	{
		return err;
	}
	*rev = sys_get_le32(&data[8]) & 0x0FFFFFFFU;
	return 0;
}

static int olympus_check_descriptor(void)
{
	uint8_t descriptor[OLYMPUS_DESCRIPTOR_SIZE];
	uint16_t product;
	int err = olympus_read_descriptor(descriptor);

	if(err)
	{
		return err;
	}

	product = sys_get_le16(&descriptor[22]);
	if(sys_get_le16(descriptor) != OLYMPUS_DESCRIPTOR_SIZE ||
	   sys_get_le16(&descriptor[20]) != OLYMPUS_VENDOR_ID ||
	   (product != OLYMPUS_PRODUCT_ID_A && product != OLYMPUS_PRODUCT_ID_B))
	{
		LOG_ERR("unexpected Olympus descriptor: len=%u vendor=%04x product=%04x",
		        sys_get_le16(descriptor), sys_get_le16(&descriptor[20]), product);
		return -ENODEV;
	}

	LOG_INF("Olympus descriptor: vendor=%04x product=%04x", OLYMPUS_VENDOR_ID, product);
	return 0;
}

/* trackpad pressure calibration (remapper page): 1 = pads untouched, 2 = pressed hard, 3 = save */
#define PRS_CAL_MIN_SPAN 100
static volatile uint8_t prs_cal_stage;
static int64_t prs_rest_sum[2];
static uint32_t prs_rest_n[2];
static int32_t prs_max[2];
static uint8_t prs_result[2]; /* 0 none, 1 saved, 2 range too small, 3 save failed */
static int32_t prs_last_min[2], prs_last_max[2];

static void prs_cal_sample(bool right, int32_t filtered)
{
	int i = right ? 1 : 0;

	if(prs_cal_stage == 1)
	{
		prs_rest_sum[i] += filtered;
		prs_rest_n[i]++;
	}
	else if(prs_cal_stage == 2)
	{
		prs_max[i] = MAX(prs_max[i], filtered);
	}
}

int olympus_pressure_cal(uint8_t stage)
{
	if(stage == 1)
	{
		for(int i = 0; i < 2; ++i)
		{
			prs_rest_sum[i] = 0;
			prs_rest_n[i] = 0;
			prs_max[i] = INT32_MIN;
			prs_result[i] = 0;
		}
		prs_cal_stage = 1;
		return 0;
	}
	if(stage == 2)
	{
		prs_cal_stage = 2;
		return 0;
	}
	if(stage == 9)
	{
		/* back to the factory values (imported from Valve's storage at the next start) */
		struct pressure_calibration none = { 0 };

		prs_cal_stage = 0;
		for(int i = 0; i < 2; ++i)
		{
			enum calibration_side side = i ? CALIBRATION_RIGHT : CALIBRATION_LEFT;

			(void)calibration_stage_pressure(side, (const uint8_t *)&none, sizeof(none));
			(void)calibration_commit_pressure(side);
		}
		return 0;
	}
	if(stage != 3)
	{
		prs_cal_stage = 0;
		return 0;
	}
	prs_cal_stage = 0;
	for(int i = 0; i < 2; ++i)
	{
		enum calibration_side side = i ? CALIBRATION_RIGHT : CALIBRATION_LEFT;
		struct pressure_calibration old, cal;
		int32_t rest = prs_rest_n[i] ? (int32_t)(prs_rest_sum[i] / prs_rest_n[i]) : 0;

		prs_last_min[i] = rest;
		prs_last_max[i] = prs_max[i];
		if(prs_rest_n[i] == 0 || prs_max[i] - rest < PRS_CAL_MIN_SPAN)
		{
			prs_result[i] = 2;
			continue;
		}
		cal.mode = 1U;
		cal.min = (int16_t)CLAMP(rest, INT16_MIN, INT16_MAX);
		cal.max = (int16_t)CLAMP(prs_max[i], INT16_MIN, INT16_MAX);
		cal.pressure_scale = calibration_pressure_snapshot(side, &old) && old.pressure_scale ? old.pressure_scale
		                                                                                      : 2000U;
		prs_result[i] = (calibration_stage_pressure(side, (const uint8_t *)&cal, sizeof(cal)) == 0 &&
		                 calibration_commit_pressure(side) == 0)
		                    ? 1U
		                    : 3U;
		LOG_INF("pressure calibration %s: min %d max %d -> %u", i ? "right" : "left", cal.min, cal.max,
		        prs_result[i]);
	}
	return 0;
}

void olympus_pressure_cal_state(uint8_t out[10])
{
	out[0] = prs_cal_stage;
	out[1] = prs_result[0];
	out[2] = prs_result[1];
	out[3] = 0;
	sys_put_le16((uint16_t)CLAMP(prs_last_min[0], INT16_MIN, INT16_MAX), &out[4]);
	sys_put_le16((uint16_t)CLAMP(prs_last_max[0], INT16_MIN, INT16_MAX), &out[6]);
	sys_put_le16((uint16_t)CLAMP(prs_last_min[1], INT16_MIN, INT16_MAX), &out[8]);
}

/* what Steam (and this firmware's settings) ask of the position step, read once per frame */
static struct olympus_steam_pad olympus_steam_pad_settings(struct olympus_pad_state *state)
{
	struct olympus_steam_pad sp = { 0 };
	int16_t smoothing;
	uint32_t now = k_cycle_get_32();

	sp.stock = sc26re_cfg_get(SC26RE_CFG_TP_STOCK) == 1;
	smoothing = sp.stock ? SC26RE_CFG_AUTO : sc26re_cfg_get(SC26RE_CFG_TP_SMOOTHING);
	sp.filter = smoothing == SC26RE_CFG_AUTO ?
	                registry_setting_or_default(SETTING_TRACKPAD_FILT_CTRL, 1) != 0 :
	                smoothing > 0;
	sp.strength = smoothing == SC26RE_CFG_AUTO ? 5 : smoothing;
	sp.rotate = registry_setting_or_default(SETTING_SMOOTH_ABSOLUTE_MOUSE, 0) != 0;
	sp.angle = registry_setting_or_default(SETTING_TRACKBALL_ROTATION_ANGLE, 0);
	sp.stabilise = registry_setting_or_default(SETTING_STABILIZER_ENABLED, 0) == 2;
	sp.rate_hz = OLYMPUS_EURO_DEFAULT_RATE_HZ;
	if(state->euro_x.primed)
	{
		uint32_t us = k_cyc_to_us_floor32(now - state->euro_last_cycles);

		if(us >= 200U && us <= 20000U)
		{
			sp.rate_hz = 1000000.0f / (float)us;
		}
	}
	state->euro_last_cycles = now;
	return sp;
}

/*
 * The position step (stock 0x1c0b0): normalised 0..1 -> report units. Stock trackpads: exactly
 * Valve's. Otherwise only the filter differs: this firmware's (strength, measured frame rate).
 * Not inlined so the emulator test (tools/ofw_emu) can call it next to Valve's.
 */
__attribute__((noinline, used)) void olympus_pad_position(struct olympus_pad_state *state, bool right,
                                                          bool touched, float nx, float ny,
                                                          const struct olympus_steam_pad *sp,
                                                          int16_t *xo, int16_t *yo)
{
	int32_t x, y;
	float fx, fy;

	if(!touched)
	{
		*xo = 0;
		*yo = 0;
		ofw_euro_reset(&state->ofw_x);
		ofw_euro_reset(&state->ofw_y);
		state->euro_x.primed = false;
		state->euro_y.primed = false;
		state->stab = (struct ofw_stab){ 0 };
		return;
	}
	if(state->ofw_x.rate == 0.0f)
	{
		ofw_euro_reset(&state->ofw_x);
		ofw_euro_reset(&state->ofw_y);
	}
	fx = nx - 0.5f;
	fx = fx + fx;
	fy = ny - 0.5f;
	fy = fy + fy;
	x = CLAMP((int32_t)(fx * 16383.0f), -16383, 16383);
	y = CLAMP((int32_t)(fy * 16383.0f), -16383, 16383);
	if(sp->filter)
	{
		if(sp->stock)
		{
			x = (int32_t)ofw_euro_step(&state->ofw_x, (float)x);
			y = (int32_t)ofw_euro_step(&state->ofw_y, (float)y);
		}
		else
		{
			euro_apply_strength(sp->strength);
			x = (int32_t)one_euro_step(&state->euro_x, (float)x, sp->rate_hz);
			y = (int32_t)one_euro_step(&state->euro_y, (float)y, sp->rate_hz);
		}
	}
	if(sp->rotate && sp->angle != 0)
	{
		ofw_rotate(&x, &y, right ? sp->angle : -sp->angle);
	}
	x = CLAMP(x * 2, -32767, 32767);
	y = CLAMP(y * 2, -32767, 32767);
	if(sp->stabilise)
	{
		ofw_stab_step(&state->stab, &x, &y);
	}
	*xo = (int16_t)x;
	*yo = (int16_t)-y;
}

static void decode_pad(struct olympus_pad_state *state, const int16_t *x_samples,
                       const int16_t *y_samples, int16_t raw_pressure, int16_t raw_click,
                       int16_t raw_grip, bool right, int16_t *x, int16_t *y, uint16_t *pressure,
                       bool *touched, bool *stick_touched, bool *clicked, bool *grip_touched,
                       struct olympus_pad_debug *debug)
{
	int32_t peak_x;
	int32_t peak_y;
	int32_t peak;
	int32_t filtered_pressure;
	int32_t touch_pressure;
	int32_t click_value;
	int32_t grip_value;
	int32_t noise_threshold;
	int32_t touch_threshold;
	int32_t release_threshold;
	int32_t grip_touch;
	int32_t grip_release;
	int32_t pressure_click_threshold;
	struct ofw_prs prs;
	float normalized_x;
	float normalized_y;

	raw_click = (int16_t)ofw_battery_scale(raw_click, 1.2f);
	noise_threshold =
	    scaled_setting_or_default(IBEX_SETTING_TRACKPAD_NOISE_THRESHOLD, OLYMPUS_NOISE_THRESHOLD);
	/* stock: settings 72/73 go to the touch detection as Steam sends them (it was value / 5, at least
	 * the default, here, so Steam could not lower them) */
	touch_threshold =
	    registry_setting_or_default(IBEX_SETTING_TIMP_TOUCH_THRESHOLD_ON, OLYMPUS_TOUCH_THRESHOLD);
	release_threshold =
	    registry_setting_or_default(IBEX_SETTING_TIMP_TOUCH_THRESHOLD_OFF, OLYMPUS_RELEASE_THRESHOLD);
	{
		/* setting tp_touch, per mille of Steam's touch / release thresholds; level 1 = unchanged,
		 * 3 = default: closest to a controller on Valve's firmware, compared by hand side by side
		 * on the cable. Only while a charger / USB powers the controller: on battery the pads feel
		 * the finger less, and level 3 let go of it in the middle of a movement (47 lifts in 173 s
		 * of touch, 2 in 47 s with level 1; Puck, v51.25 test) */
		static const uint16_t on[] = { 1000, 1231, 1462, 1769, 2154 };
		static const uint16_t off[] = { 1000, 1250, 1500, 1800, 2200 };
		uint32_t level = olympus_on_battery ? 0U : CLAMP(sc26re_cfg_get(SC26RE_CFG_TP_TOUCH), 1, 5) - 1;

		touch_threshold = touch_threshold * on[level] / 1000;
		release_threshold = release_threshold * off[level] / 1000;
	}
	grip_touch = grip_touch_threshold();
	grip_release = grip_release_threshold(grip_touch);
	filtered_pressure =
	    ((int32_t)raw_pressure + (OLYMPUS_PRESSURE_FILTER_WEIGHT - 1) * state->filtered_pressure) /
	    OLYMPUS_PRESSURE_FILTER_WEIGHT;
	state->filtered_pressure = (int16_t)filtered_pressure;
	prs_cal_sample(right, filtered_pressure);
	pad_pressure_setup(right, &prs);
	pressure_click_threshold = pad_click_threshold(&prs, state->pad_clicked);

	/* stock 0x3d590 via the driver 0x3d1e8: electrodes reversed as the stock parse 0x3d788 does */
	{
		static const float cal_left[4] = { -0.01f, 0.90f, 0.05f, 0.91f };   /* stock 0x5673c */
		static const float cal_right[4] = { 0.11f, 0.88f, 0.05f, 0.91f };   /* stock 0x5674c */
		int32_t xs[8], ys[8];

		for(int i = 0; i < 8; ++i)
		{
			xs[i] = ofw_battery_scale(x_samples[7 - i], 1.25f);
			ys[i] = ofw_battery_scale(y_samples[7 - i], 1.25f);
		}
		state->core.thr_on = (int16_t)touch_threshold;
		state->core.thr_off = (int16_t)release_threshold;
		/* stock: setting 66 turns the per-pad axis calibration on (> 0, Valve's default 1) */
		state->core.cal_on = registry_setting_or_default(SETTING_TRACKPAD_CLIP, 1) > 0;
		olympus_pad_core(&state->core, xs, ys, right ? cal_right : cal_left);
		state->touched = state->core.touched;
		normalized_x = state->core.nx;
		normalized_y = state->core.ny;
		touch_pressure = state->core.tp;
		peak_x = peak_y = 0;
		for(int i = 0; i < 8; ++i)
		{
			peak_x = MAX(peak_x, MAX(xs[i], 40) - 40);
			peak_y = MAX(peak_y, MAX(ys[i], 40) - 40);
		}
		peak = MAX(peak_x, peak_y);
	}

	struct olympus_steam_pad sp = olympus_steam_pad_settings(state);

	olympus_pad_position(state, right, state->touched, normalized_x, normalized_y, &sp, x, y);

	if(!state->click_filter_initialized)
	{
		state->click_samples[0] = raw_click;
		state->click_samples[1] = raw_click;
		state->click_filter_initialized = true;
	}
	else
	{
		state->click_samples[state->click_sample_index] = raw_click;
		state->click_sample_index ^= 1;
	}
	click_value = two_sample_mean(state->click_samples);

	if(state->stick_touched)
	{
		state->stick_touched =
		    click_value >= stick_touch_release_threshold();
	}
	else
	{
		state->stick_touched =
		    click_value > stick_touch_press_threshold();
	}

	/* the click keeps working without a touch (as this firmware always did; stock needs a touch) */
	*pressure = olympus_pad_pressure_step(&prs, state->filtered_pressure, &state->pad_clicked);

	raw_grip = grip_raw_for_source_state(raw_grip);
	if(!state->grip_filter_initialized)
	{
		state->grip_samples[0] = raw_grip;
		state->grip_samples[1] = raw_grip;
		state->grip_filter_initialized = true;
	}
	else
	{
		state->grip_samples[state->grip_sample_index] = raw_grip;
		state->grip_sample_index ^= 1;
	}
	grip_value = two_sample_mean(state->grip_samples);

	{
		int32_t rest = grip_drift_update(state, grip_value, grip_touch, grip_release);
		int32_t above = grip_value - rest;

		if(state->grip_touched)
		{
			state->grip_touched = above >= grip_release;
		}
		else
		{
			state->grip_touched = above > grip_touch;
		}
	}

	*touched = state->touched;
	*stick_touched = state->stick_touched;
	*clicked = state->pad_clicked;
	*grip_touched = state->grip_touched;

	if(!state->touched)
	{
		*x = 0;
		*y = 0;
		*pressure = 0;
	}

	*debug = (struct olympus_pad_debug){
		.x = *x,
		.y = *y,
		.pressure = *pressure,
		.raw_pressure = raw_pressure,
		.raw_click = raw_click,
		.raw_grip = raw_grip,
		.grip_value = grip_value,
		.peak_x = peak_x,
		.peak_y = peak_y,
		.peak = touch_pressure,
		.noise_threshold = noise_threshold,
		.touch_threshold = touch_threshold,
		.release_threshold = release_threshold,
		.grip_touch_threshold = grip_touch,
		.grip_release_threshold = grip_release,
		.pad_click_threshold = pressure_click_threshold,
		.grip_touched = *grip_touched,
		.stick_touched = *stick_touched,
		.touched = *touched,
		.clicked = *clicked,
	};
}

static __noinline void olympus_process_sensor_payload(const uint8_t *payload)
{
	int16_t values[OLYMPUS_SENSOR_PAYLOAD_SIZE / sizeof(int16_t)];
	struct controller_report next = { 0 };
	struct olympus_debug_snapshot debug = { 0 };
	int16_t left_x;
	int16_t left_y;
	int16_t right_x;
	int16_t right_y;
	uint16_t left_pressure;
	uint16_t right_pressure;
	bool left_touched, left_stick_touched, left_clicked;
	bool right_touched, right_stick_touched, right_clicked;
	bool left_grip_touched, right_grip_touched;
	int16_t click_suppress_mask;

	for(size_t i = 0; i < ARRAY_SIZE(values); ++i)
	{
		values[i] = sys_get_le16(&payload[i * sizeof(int16_t)]);
	}
	olympus_on_battery = !olympus_charger_detected();
	HWT_T(hwt_o);

	/*
	 * Stock Olympus routes the two grip-sense scalar results between the
	 * pad-pressure and pad-click scalars. They are ordered right, then left.
	 */
	decode_pad(&left_pad, &values[0], &values[8], values[33], values[37], values[35], false,
	           &left_x, &left_y, &left_pressure, &left_touched, &left_stick_touched, &left_clicked,
	           &left_grip_touched, &debug.left);
	decode_pad(&right_pad, &values[16], &values[24], values[32], values[36], values[34], true,
	           &right_x, &right_y, &right_pressure, &right_touched, &right_stick_touched,
	           &right_clicked, &right_grip_touched, &debug.right);
	HWT_ACC_NEXT(HWT_ACC_TP_DECODE, hwt_o);
	click_suppress_mask = registry_setting_or_default(IBEX_SETTING_OLYMPUS_CLICK_SUPPRESS_MASK, 3);
	/* stock pressure click (0x1c860): reported only with a touch (sc26re keeps it without one) */
	if(sc26re_cfg_get(SC26RE_CFG_PCLICK_STOCK) == 1)
	{
		left_clicked = left_clicked && left_touched;
		right_clicked = right_clicked && right_touched;
	}
	/* stock stick touch (0x1c6a4): also on while that stick is pushed past 12000 (octagon distance) */
	if(sc26re_cfg_get(SC26RE_CFG_STOUCH_STOCK) == 1)
	{
		int16_t sx, sy;

		analog_stick_last(0, &sx, &sy);
		left_stick_touched = left_stick_touched || ofw_distance(sx, sy) > 12000U;
		analog_stick_last(1, &sx, &sy);
		right_stick_touched = right_stick_touched || ofw_distance(sx, sy) > 12000U;
	}

	if(left_stick_touched && (click_suppress_mask & BIT(0)))
	{
		left_x = 0;
		left_y = 0;
		left_pressure = 0;
		left_touched = false;
		left_clicked = false;
		debug.left.x = left_x;
		debug.left.y = left_y;
		debug.left.pressure = left_pressure;
		debug.left.touched = left_touched;
		debug.left.clicked = left_clicked;
	}
	if(right_stick_touched && (click_suppress_mask & BIT(1)))
	{
		right_x = 0;
		right_y = 0;
		right_pressure = 0;
		right_touched = false;
		right_clicked = false;
		debug.right.x = right_x;
		debug.right.y = right_y;
		debug.right.pressure = right_pressure;
		debug.right.touched = right_touched;
		debug.right.clicked = right_clicked;
	}
	/* stock setting 60 pressure_mode: the pressure reading as it comes, untouched or not (0x1c88a) */
	if(registry_setting_or_default(SETTING_PRESSURE_MODE, 0) != 0)
	{
		left_pressure = (uint16_t)MAX(debug.left.raw_pressure, 0);
		right_pressure = (uint16_t)MAX(debug.right.raw_pressure, 0);
		debug.left.pressure = left_pressure;
		debug.right.pressure = right_pressure;
	}
	if(transport_usb_configured() || transport_ble_connected() || transport_esb_connected())
	{
		haptics_touchpad_update(false, left_clicked, left_touched, left_x, left_y);
		haptics_touchpad_update(true, right_clicked, right_touched, right_x, right_y);
	}

	next.touchpad_left_x = left_x;
	next.touchpad_left_y = left_y;
	next.touchpad_left_pressure = left_pressure;
	next.touchpad_right_x = right_x;
	next.touchpad_right_y = right_y;
	next.touchpad_right_pressure = right_pressure;

	if(left_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_LEFT_TOUCHPAD_TOUCH);
	}
	if(left_clicked)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_LEFT_TOUCHPAD_CLICK);
	}
	if(left_stick_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_LEFT_STICK_TOUCH);
	}
	if(left_grip_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_LEFT_GRIP_TOUCH);
	}
	if(right_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_RIGHT_TOUCHPAD_TOUCH);
	}
	if(right_clicked)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_RIGHT_TOUCHPAD_CLICK);
	}
	if(right_stick_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_RIGHT_STICK_TOUCH);
	}
	if(right_grip_touched)
	{
		next.buttons |= BIT(CONTROLLER_BUTTON_RIGHT_GRIP_TOUCH);
	}

	next.pad_frame_us = left_touched || right_touched ? MAX((uint32_t)k_ticks_to_us_floor64(k_uptime_ticks()), 1U) : 0U;
	k_mutex_lock(&olympus_report_mutex, K_FOREVER);
	olympus_report = next;
	olympus_report_valid = true;
	olympus_last_valid_frame_ms = k_uptime_get();
	debug.frame_count = ++olympus_frame_count;
	olympus_debug = debug;
	k_mutex_unlock(&olympus_report_mutex);
	hardware_signal_input_changed();
	HWT_ACC(HWT_ACC_TP_REST, hwt_o);
}

static void olympus_invalidate_report(void)
{
	bool was_valid;

	k_mutex_lock(&olympus_report_mutex, K_FOREVER);
	was_valid = olympus_report_valid;
	olympus_report_valid = false;
	memset(&olympus_report, 0, sizeof(olympus_report));
	olympus_debug = (struct olympus_debug_snapshot){
		.frame_count = olympus_frame_count,
	};
	k_mutex_unlock(&olympus_report_mutex);

	if(!was_valid)
	{
		return;
	}

	memset(&left_pad, 0, sizeof(left_pad));
	memset(&right_pad, 0, sizeof(right_pad));
	haptics_touchpad_update(false, false, false, 0, 0);
	haptics_touchpad_update(true, false, false, 0, 0);
	hardware_signal_input_changed();
}

#if CONFIG_IBEX_OLYMPUS_DEBUG_IN_QUAT
static atomic_t dbg_frames, dbg_sensor, dbg_errors, dbg_wakes;
#endif
#if CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
/* sums in cycles over the current 1 s window */
static volatile uint32_t tm_irq_cyc, tm_last_irq_cyc;
static uint64_t tm_sum_interval, tm_sum_read, tm_sum_proc, tm_sum_lat;
static uint32_t tm_n_interval, tm_n;
static struct k_spinlock tm_lock;
#endif

static int olympus_read_frame(void)
{
	uint8_t header[5];
	uint8_t frame[5 + OLYMPUS_MAX_PAYLOAD_SIZE];
	uint16_t payload_size;
	int err;

#if CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
	uint32_t t0 = k_cycle_get_32(), irq = tm_irq_cyc;
#endif
#ifdef CONFIG_IBEX_HWTEST_PERF
	uint32_t hw_t0 = hwtest_dwt();
#endif
#if CONFIG_IBEX_OLYMPUS_SINGLE_READ
	/*
	 * Each read restarts at the frame header, so fetch header + the usual sensor
	 * payload in one transfer (81 bytes) instead of 5 + 81. Falls back to a
	 * second, exact-size read for any other frame type.
	 */
	err = i2c_read_dt(&olympus_i2c, frame, 5 + OLYMPUS_SENSOR_PAYLOAD_SIZE);
	if(err)
	{
		return err;
	}
#if CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
	uint32_t t1 = k_cycle_get_32();
#endif
	payload_size = sys_get_le16(&frame[3]);
	if(frame[2] != 0x0e || payload_size == 0xa5a5 || payload_size > OLYMPUS_MAX_PAYLOAD_SIZE)
	{
		return -EBADMSG;
	}
	if(payload_size == OLYMPUS_SENSOR_PAYLOAD_SIZE)
	{
#if CONFIG_IBEX_OLYMPUS_DEBUG_IN_QUAT
		atomic_inc(&dbg_sensor);
#endif
#ifdef CONFIG_IBEX_HWTEST_PERF
		uint32_t hw_t1 = hwtest_dwt();
#endif
		olympus_process_sensor_payload(&frame[5]);
#ifdef CONFIG_IBEX_HWTEST_PERF
		hwtest_tp(hw_t1 - hw_t0, hwtest_dwt() - hw_t1);
#endif
#if CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
		{
			uint32_t t2 = k_cycle_get_32();
			k_spinlock_key_t key = k_spin_lock(&tm_lock);

			tm_sum_read += t1 - t0;
			tm_sum_proc += t2 - t1;
			tm_sum_lat += t0 - irq;
			tm_n++;
			if(tm_last_irq_cyc != 0 && irq != tm_last_irq_cyc)
			{
				tm_sum_interval += irq - tm_last_irq_cyc;
				tm_n_interval++;
			}
			tm_last_irq_cyc = irq;
			k_spin_unlock(&tm_lock, key);
		}
#endif
		return 0;
	}
	if(payload_size <= OLYMPUS_SENSOR_PAYLOAD_SIZE)
	{
		return 0;
	}
	err = i2c_read_dt(&olympus_i2c, frame, payload_size + 5);
	return err;
#endif

	err = i2c_read_dt(&olympus_i2c, header, sizeof(header));
	if(err)
	{
		return err;
	}

	payload_size = sys_get_le16(&header[3]);
	if(header[2] != 0x0e || payload_size == 0xa5a5 || payload_size > OLYMPUS_MAX_PAYLOAD_SIZE)
	{
		return -EBADMSG;
	}

	err = i2c_read_dt(&olympus_i2c, frame, payload_size + 5);
	if(err)
	{
		return err;
	}

	if(payload_size == OLYMPUS_SENSOR_PAYLOAD_SIZE)
	{
		olympus_process_sensor_payload(&frame[5]);
	}
	return 0;
}

static void olympus_irq_changed(const struct device *port, struct gpio_callback *callback,
                                gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(callback);
	ARG_UNUSED(pins);
#if CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
	tm_irq_cyc = k_cycle_get_32();
#endif
	k_sem_give(&olympus_irq_sem);
}

/*
 * tp_rate: the frame period the coprocessor runs at (1 = as fast as it can, ~305 frames/s
 * touched; 4 = stock, 250/s). Applied by rewriting the global config while it runs, the same
 * record the init writes last; the One Euro filter follows the measured interval either way.
 */
static uint16_t olympus_applied_period = CONFIG_IBEX_OLYMPUS_FRAME_PERIOD_MS;

static void olympus_apply_frame_period(void)
{
	/* stock trackpads: Valve's 4 ms frames (250/s) */
	uint16_t want = sc26re_cfg_get(SC26RE_CFG_TP_STOCK) == 1 ? 4U : (uint16_t)sc26re_cfg_get(SC26RE_CFG_TP_RATE);

	if(want == olympus_applied_period || want < 1U || want > 4U)
	{
		return;
	}
	k_mutex_lock(&olympus_io_mutex, K_FOREVER);
	sys_put_le16(want, olympus_active_config.frame_period_ms_le);
	int err = olympus_write_register(OLYMPUS_GLOBAL_BASE,
	                                 (const uint8_t *)&olympus_active_config,
	                                 sizeof(olympus_active_config));
	k_mutex_unlock(&olympus_io_mutex);
	if(err)
	{
		LOG_WRN("frame period %u ms not applied: %d", want, err);
		sys_put_le16(olympus_applied_period, olympus_active_config.frame_period_ms_le);
		return;
	}
	olympus_applied_period = want;
	LOG_INF("trackpad frame period %u ms", want);
}

void olympus_rate_debug(uint8_t out[8])
{
	struct olympus_global_config chip;

	memset(out, 0, 8);
	out[0] = (uint8_t)olympus_applied_period;
	sys_put_le32(olympus_frame_count, &out[4]);
	/* the global config as the coprocessor holds it: [1] enable, [2..3] frame period (ms);
	 * 0xff in [1] when it did not answer. Proves the chip took the period and still measures,
	 * without a finger on a pad (at rest it sends no sensor frames). */
	if(!atomic_get(&olympus_ready))
	{
		out[1] = 0xFE;
		return;
	}
	k_mutex_lock(&olympus_io_mutex, K_FOREVER);
	int err = olympus_read_register(OLYMPUS_GLOBAL_BASE, (uint8_t *)&chip, sizeof(chip));
	k_mutex_unlock(&olympus_io_mutex);
	if(err)
	{
		out[1] = 0xFF;
		return;
	}
	out[1] = chip.enable;
	out[2] = chip.frame_period_ms_le[0];
	out[3] = chip.frame_period_ms_le[1];
}

static void olympus_thread_entry(void *unused1, void *unused2, void *unused3)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	ARG_UNUSED(unused3);

	for(;;)
	{
		(void)k_sem_take(&olympus_irq_sem, K_MSEC(20));
		olympus_apply_frame_period();
#if CONFIG_IBEX_OLYMPUS_DEBUG_IN_QUAT
		atomic_inc(&dbg_wakes);
#endif
		while(gpio_pin_get_dt(&olympus_irq) > 0)
		{
			k_mutex_lock(&olympus_io_mutex, K_FOREVER);
			int err = olympus_read_frame();
			k_mutex_unlock(&olympus_io_mutex);
#if CONFIG_IBEX_OLYMPUS_DEBUG_IN_QUAT
			atomic_inc(err ? &dbg_errors : &dbg_frames);
#endif
			if(err)
			{
				LOG_DBG("frame read failed: %d", err);
				olympus_invalidate_report();
				break;
			}
		}

		k_mutex_lock(&olympus_report_mutex, K_FOREVER);
		bool report_active = (olympus_report.buttons & OLYMPUS_REPORT_BUTTON_MASK) != 0U ||
		                     olympus_report.touchpad_left_pressure != 0U ||
		                     olympus_report.touchpad_right_pressure != 0U;
		bool stale = olympus_report_valid &&
		             report_active &&
		             k_uptime_get() - olympus_last_valid_frame_ms >= OLYMPUS_FRAME_STALE_MS;
		k_mutex_unlock(&olympus_report_mutex);
		if(stale)
		{
			LOG_WRN("no Olympus frame for %u ms; releasing cached inputs", OLYMPUS_FRAME_STALE_MS);
			olympus_invalidate_report();
		}
	}
}

void olympus_capsense_get(uint8_t out[OLYMPUS_CAPSENSE_SIZE])
{
	sys_put_le16((uint16_t)MAX(stick_touch_press_threshold(), 0), &out[0]);
	sys_put_le16((uint16_t)MAX(stick_touch_release_threshold(), 0), &out[2]);
	sys_put_le16((uint16_t)CLAMP(grip_touch_threshold(), 0, UINT16_MAX), &out[4]);
}

/* the values set by the user, 0 = default (the report meter shows "default") */
void olympus_capsense_get_user(uint8_t out[OLYMPUS_CAPSENSE_SIZE])
{
	sys_put_le16(cap_user_stick_on, &out[0]);
	sys_put_le16(cap_user_stick_off, &out[2]);
	sys_put_le16(cap_user_grip_on, &out[4]);
}

int olympus_capsense_set(const uint8_t *data, size_t len)
{
	if(data == NULL || len < OLYMPUS_CAPSENSE_SIZE)
	{
		return -EINVAL;
	}
	cap_user_stick_on = MIN(sys_get_le16(&data[0]), 16000U);
	cap_user_stick_off = MIN(sys_get_le16(&data[2]), 16000U);
	cap_user_grip_on = MIN(sys_get_le16(&data[4]), 16000U);
	LOG_INF("capsense thresholds: stick on %u off %u, grip on %u (0 = default)",
	        cap_user_stick_on, cap_user_stick_off, cap_user_grip_on);
	return 0;
}

int olympus_capsense_save(void)
{
	uint8_t buf[OLYMPUS_CAPSENSE_SIZE];

	if(!IS_ENABLED(CONFIG_SETTINGS))
	{
		return -ENOTSUP;
	}
	sys_put_le16(cap_user_stick_on, &buf[0]);
	sys_put_le16(cap_user_stick_off, &buf[2]);
	sys_put_le16(cap_user_grip_on, &buf[4]);
	if(cap_user_stick_on == 0 && cap_user_stick_off == 0 && cap_user_grip_on == 0)
	{
		return settings_delete(CAPSENSE_USER_PATH);
	}
	return settings_save_one(CAPSENSE_USER_PATH, buf, sizeof(buf));
}

static int capsense_load_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
                            void *param)
{
	uint8_t buf[OLYMPUS_CAPSENSE_SIZE];

	ARG_UNUSED(param);
	if((key != NULL && key[0] != '\0') || len != sizeof(buf))
	{
		return 0;
	}
	if(read_cb(cb_arg, buf, sizeof(buf)) == (ssize_t)sizeof(buf))
	{
		(void)olympus_capsense_set(buf, sizeof(buf));
	}
	return 1;
}

int olympus_init(void)
{
	int err;

	if(!i2c_is_ready_dt(&olympus_i2c) ||
	   !gpio_is_ready_dt(&olympus_irq) ||
	   !gpio_is_ready_dt(&olympus_reset))
	{
		return -ENODEV;
	}

	if(IS_ENABLED(CONFIG_SETTINGS))
	{
		(void)settings_load_subtree_direct(CAPSENSE_USER_PATH, capsense_load_cb, NULL);
	}

	err = gpio_pin_configure_dt(&olympus_reset, GPIO_OUTPUT_INACTIVE);
	if(err)
	{
		return err;
	}
	err = gpio_pin_configure_dt(&olympus_irq, GPIO_INPUT);
	if(err)
	{
		return err;
	}

	err = gpio_pin_set_dt(&olympus_reset, 0);
	if(err)
	{
		return err;
	}
	k_sleep(K_MSEC(2));
	err = gpio_pin_set_dt(&olympus_reset, 1);
	if(err)
	{
		return err;
	}
	k_sleep(K_MSEC(12));

	err = olympus_check_descriptor();
	if(err)
	{
		return err;
	}

	err = olympus_apply_factory_config();
	if(err)
	{
		return err;
	}

	gpio_init_callback(&olympus_irq_callback, olympus_irq_changed, BIT(olympus_irq.pin));
	err = gpio_add_callback(olympus_irq.port, &olympus_irq_callback);
	if(err)
	{
		return err;
	}
	err = gpio_pin_interrupt_configure_dt(&olympus_irq, GPIO_INT_EDGE_TO_ACTIVE);
	if(err)
	{
		(void)gpio_remove_callback(olympus_irq.port, &olympus_irq_callback);
		return err;
	}

#if CONFIG_IBEX_OLYMPUS_I2C_FREQ_KHZ != 400
	{
		/* Undocumented on nRF52833: FREQUENCY = kHz / 16000 * 2^32. Bus idle here. */
		NRF_TWIM_Type *twim = (NRF_TWIM_Type *)DT_REG_ADDR(DT_BUS(OLYMPUS_NODE));
		twim->FREQUENCY =
		    (uint32_t)(((uint64_t)CONFIG_IBEX_OLYMPUS_I2C_FREQ_KHZ << 32) / 16000U);
		LOG_INF("Olympus I2C bus forced to %d kHz", CONFIG_IBEX_OLYMPUS_I2C_FREQ_KHZ);
	}
#endif
	k_thread_create(&olympus_thread, olympus_thread_stack,
	                K_THREAD_STACK_SIZEOF(olympus_thread_stack), olympus_thread_entry, NULL, NULL,
	                NULL, CONFIG_IBEX_OLYMPUS_THREAD_PRIORITY, 0, K_NO_WAIT);
	HWT_THREAD("olympus", &olympus_thread);
	k_thread_name_set(&olympus_thread, "olympus");
	atomic_set(&olympus_ready, 1);
	LOG_INF("Olympus configured at I2C address 0x%02x", olympus_i2c.addr);
	return 0;
}

static void olympus_debug_quat(struct controller_report *report)
{
#if CONFIG_IBEX_OLYMPUS_DEBUG_IN_QUAT
	/* w = sensor frames/s, x = all frames/s, y = thread wakes/s, z = read errors/s */
	static int64_t win;
	static int16_t w, x, y, z;
	int64_t now = k_uptime_get();

	if(now - win >= 1000)
	{
		w = (int16_t)atomic_set(&dbg_sensor, 0);
		x = (int16_t)atomic_set(&dbg_frames, 0);
		y = (int16_t)atomic_set(&dbg_wakes, 0);
		z = (int16_t)atomic_set(&dbg_errors, 0);
		win = now;
	}
	report->gyro_quat_w = w;
	report->gyro_quat_x = x;
	report->gyro_quat_y = y;
	report->gyro_quat_z = z;
#elif CONFIG_IBEX_OLYMPUS_TIMING_IN_QUAT
	/* means in us: w = IRQ-to-IRQ frame interval, x = I2C read, y = processing,
	 * z = IRQ to read start */
	static int64_t win;
	static int16_t w, x, y, z;
	int64_t now = k_uptime_get();

	if(now - win >= 1000)
	{
		k_spinlock_key_t key = k_spin_lock(&tm_lock);
		uint32_t n = MAX(tm_n, 1U), ni = MAX(tm_n_interval, 1U);

		w = (int16_t)MIN(k_cyc_to_us_floor64(tm_sum_interval / ni), INT16_MAX);
		x = (int16_t)MIN(k_cyc_to_us_floor64(tm_sum_read / n), INT16_MAX);
		y = (int16_t)MIN(k_cyc_to_us_floor64(tm_sum_proc / n), INT16_MAX);
		z = (int16_t)MIN(k_cyc_to_us_floor64(tm_sum_lat / n), INT16_MAX);
		tm_sum_interval = tm_sum_read = tm_sum_proc = tm_sum_lat = 0;
		tm_n = tm_n_interval = 0;
		k_spin_unlock(&tm_lock, key);
		win = now;
	}
	report->gyro_quat_w = w;
	report->gyro_quat_x = x;
	report->gyro_quat_y = y;
	report->gyro_quat_z = z;
#elif CONFIG_IBEX_TRIGGER_DEBUG_IN_QUAT
	analog_trigger_debug_quat(report);
#elif CONFIG_IBEX_HAPTICS_DEBUG_IN_QUAT || CONFIG_IBEX_HAPTICS_PCM_DEBUG_IN_QUAT
	haptics_debug_quat(report);
#elif CONFIG_IBEX_CAPSENSE_DEBUG_IN_QUAT
	/* w/x = raw stick-touch value left/right, y/z = grip value left/right */
	report->gyro_quat_w = (int16_t)CLAMP(olympus_debug.left.raw_click, INT16_MIN, INT16_MAX);
	report->gyro_quat_x = (int16_t)CLAMP(olympus_debug.right.raw_click, INT16_MIN, INT16_MAX);
	report->gyro_quat_y = (int16_t)CLAMP(olympus_debug.left.grip_value, INT16_MIN, INT16_MAX);
	report->gyro_quat_z = (int16_t)CLAMP(olympus_debug.right.grip_value, INT16_MIN, INT16_MAX);
#else
	ARG_UNUSED(report);
#endif
}

void olympus_read_report(struct controller_report *report)
{
	olympus_debug_quat(report);
	if(atomic_get(&olympus_ready) == 0)
	{
		report->touchpad_left_x = 0;
		report->touchpad_left_y = 0;
		report->touchpad_left_pressure = 0;
		report->touchpad_right_x = 0;
		report->touchpad_right_y = 0;
		report->touchpad_right_pressure = 0;
		report->pad_frame_us = 0;
		report->buttons &= ~OLYMPUS_REPORT_BUTTON_MASK;
		return;
	}

	k_mutex_lock(&olympus_report_mutex, K_FOREVER);
	report->touchpad_left_x = olympus_report.touchpad_left_x;
	report->touchpad_left_y = olympus_report.touchpad_left_y;
	report->touchpad_left_pressure = olympus_report.touchpad_left_pressure;
	report->touchpad_right_x = olympus_report.touchpad_right_x;
	report->touchpad_right_y = olympus_report.touchpad_right_y;
	report->touchpad_right_pressure = olympus_report.touchpad_right_pressure;
	report->pad_frame_us = olympus_report.pad_frame_us;
	report->buttons |= olympus_report.buttons;
	k_mutex_unlock(&olympus_report_mutex);
}

/* 250 reports/s (Stock report rate, Stock IMU): one reading per report already, nothing to spread */
bool olympus_even_on(void)
{
	return sc26re_cfg_get(SC26RE_CFG_TP_EVEN) != 0 && sc26re_cfg_get(SC26RE_CFG_RATE_STOCK) != 1 &&
	       !imu_stock_mode();
}

/* the trackpad positions of a finished pad report (body without the id) as they go to the PC, on every
 * link (pad_even.h). frame_us: the report's pad_frame_us, at_us: when the PC gets it */
void olympus_even_body(uint8_t *body, uint32_t frame_us, uint32_t at_us)
{
	static struct pad_even even;
	static struct k_spinlock lock;
	const uint32_t buttons = sys_get_le32(&body[TRITON_STATE_BUTTONS]);
	const bool touched[2] = {
		(buttons & BIT(CONTROLLER_BUTTON_LEFT_TOUCHPAD_TOUCH)) != 0U,
		(buttons & BIT(CONTROLLER_BUTTON_RIGHT_TOUCHPAD_TOUCH)) != 0U,
	};
	static const uint8_t at[4] = { TRITON_STATE_TOUCHPAD_LEFT_X, TRITON_STATE_TOUCHPAD_LEFT_Y,
	                               TRITON_STATE_TOUCHPAD_RIGHT_X, TRITON_STATE_TOUCHPAD_RIGHT_Y };
	int16_t pads[4];
	k_spinlock_key_t key;

	if(!olympus_even_on())
	{
		return;
	}
	for(int i = 0; i < 4; ++i)
	{
		pads[i] = (int16_t)sys_get_le16(&body[at[i]]);
	}
	key = k_spin_lock(&lock);
	pad_even_step(&even, frame_us, at_us, touched, pads);
	k_spin_unlock(&lock, key);
	for(int i = 0; i < 4; ++i)
	{
		sys_put_le16((uint16_t)pads[i], &body[at[i]]);
	}
}

void olympus_get_debug_snapshot(struct olympus_debug_snapshot *snapshot)
{
	k_mutex_lock(&olympus_report_mutex, K_FOREVER);
	*snapshot = olympus_debug;
	k_mutex_unlock(&olympus_report_mutex);
	snapshot->ready = atomic_get(&olympus_ready) != 0;
}
