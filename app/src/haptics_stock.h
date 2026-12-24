/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
/*
 * "Stock haptics": the haptics of the PC as Valve's firmware plays them (OFW 6B19C043).
 *
 * Plain C without Zephyr, so tools/ofw_emu/haptic_test.py can run it next to Valve's own code in an
 * ARM emulator and compare the output sample by sample. Addresses are those of OFW 6B19C043:
 * driver effect table 0x6f18c (start, step per slot), mixer 0x3ea94, gain table 0x564ec.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum hstock_slot_id
{
	HSTOCK_TICK,   /* start 0x3efe4, step 0x50e72 */
	HSTOCK_CLICK,  /* start 0x3efbc */
	HSTOCK_PULSE,  /* start 0x3ef84, step 0x50cc6 */
	HSTOCK_LFO,    /* start 0x3eee4, step 0x3ee2c */
	HSTOCK_RANDOM, /* start 0x50cf6, step 0x3f00c */
	HSTOCK_SWEEP,  /* start 0x19c90, step 0x3ed7c */
};

/* Slots the stock driver refuses (data[0] of its two devices: 0x50 trackpads, 0x43 grips): there is
 * no random LFO on the trackpads and no tick or click on the grips. */
#define HSTOCK_PAD_REFUSED (1U << HSTOCK_RANDOM)
#define HSTOCK_GRIP_REFUSED ((1U << HSTOCK_TICK) | (1U << HSTOCK_CLICK))

struct hstock_params
{
	int8_t gain_db;
	const int8_t *wave;
	uint16_t wave_len;
	uint16_t on_us, off_us, repeat;
	float freq_hz;
	uint16_t duration_ms;
	float rate_hz;
	uint8_t depth;
	uint16_t start_hz, end_hz;
	bool invert;
};

struct hstock_state
{
	uint8_t slot;
	float gain;
	uint32_t index;
	uint32_t total;
	union
	{
		struct
		{
			const int8_t *wave;
		} w;
		struct
		{
			uint16_t high, repeat;
		} p;
		struct
		{
			float phase, step, lfo_phase, lfo_step, depth;
		} l;
		struct
		{
			float phase, step, gain;
			uint32_t period, period_index;
			uint16_t cycles;
		} r;
		struct
		{
			float log_ratio, scale;
			uint16_t attack, release;
		} s;
	} u;
};

#define HSTOCK_TWO_PI 6.2831855f /* 0x40c90fdb */

/* 0x3c434: 10^(dB/20) from a table of -30..+30 dB */
static inline float hstock_gain(int db)
{
	db = db < -30 ? -30 : db > 30 ? 30 : db;
	return powf(10.0f, (float)db / 20.0f);
}

/* 0x3c49c: Valve's sine (three terms, one turn of range reduction) */
static inline float hstock_sin(float x)
{
	const float two_pi = 6.28318405f, pi = 3.14159203f, half_pi = 1.57079601f; /* as stored */
	float sign = 1.0f, x2;

	if(x > two_pi)
	{
		x -= two_pi;
	}
	else if(x < 0.0f)
	{
		x += two_pi;
	}
	if(x > pi)
	{
		x -= pi;
		sign = -1.0f;
	}
	if(x >= half_pi)
	{
		x = pi - x;
	}
	x2 = x * x;
	return x * (1.0f + x2 * (-0.166666001f + x2 * 0.00833300035f)) * sign;
}

/* 0x3c488 */
static inline float hstock_phase_step(float hz, uint32_t rate)
{
	return hz * 6.28318405f / (float)rate;
}

/* was: this slot is still playing the same effect (its phase goes on). false = nothing to play */
static inline bool hstock_start(struct hstock_state *s, bool was, uint8_t slot,
                                const struct hstock_params *p, uint32_t rate)
{
	struct hstock_state old = *s;

	was = was && old.slot == slot;
	memset(s, 0, sizeof(*s));
	s->slot = slot;
	switch(slot)
	{
		case HSTOCK_TICK:
		case HSTOCK_CLICK:
			/* the tick is played 6 dB above its command */
			s->gain = hstock_gain((int8_t)(p->gain_db + (slot == HSTOCK_TICK ? 6 : 0)));
			s->u.w.wave = p->wave;
			s->total = p->wave_len;
			return true;
		case HSTOCK_PULSE:
		{
			uint32_t sample_us = 1000000U / rate;

			s->gain = 1.0f;
			s->u.p.repeat = p->repeat ? p->repeat - 1U : 0U;
			s->total = ((uint32_t)p->on_us + p->off_us) / sample_us;
			s->u.p.high = (uint16_t)(p->on_us / sample_us);
			/* a period below one sample would hold the actuator at full deflection for seconds in
			 * the stock code (its counter has to wrap): the only case not copied */
			return s->total != 0U;
		}
		case HSTOCK_LFO:
			s->gain = hstock_gain(p->gain_db);
			s->u.l.phase = was ? old.u.l.phase : 0.0f;
			s->u.l.lfo_phase = was ? old.u.l.lfo_phase : -0.78539819f;
			s->u.l.step = hstock_phase_step(p->freq_hz, rate);
			s->u.l.lfo_step = p->rate_hz == 0.0f ? 0.0f : hstock_phase_step(p->rate_hz, rate);
			s->u.l.depth = p->rate_hz == 0.0f ? 0.0f : (float)p->depth / 100.0f * 0.5f;
			s->total = rate / 1000U * p->duration_ms;
			return true;
		case HSTOCK_RANDOM:
			s->gain = hstock_gain(p->gain_db);
			s->u.r.step = hstock_phase_step(p->freq_hz, rate);
			s->u.r.period = p->rate_hz > 0.0f ? (uint32_t)((float)rate / p->rate_hz) : UINT32_MAX;
			s->u.r.gain = was ? old.u.r.gain : 1.0f;
			s->u.r.phase = was ? old.u.r.phase : 0.0f;
			s->u.r.period_index = was ? old.u.r.period_index : 0U;
			s->u.r.cycles = was ? old.u.r.cycles : 0U;
			s->total = (uint16_t)(rate / 1000U * p->duration_ms);
			return true;
		case HSTOCK_SWEEP:
			s->gain = p->invert ? -hstock_gain(p->gain_db) : hstock_gain(p->gain_db);
			s->total = (uint16_t)(rate * p->duration_ms / 1000U);
			/* no sweep to compute: the stock code runs into a division by zero here */
			if(s->total == 0U || p->start_hz == 0U || p->end_hz == 0U || p->start_hz == p->end_hz)
			{
				return false;
			}
			s->u.s.attack = (uint16_t)((float)rate * 0.08f);
			s->u.s.release = s->total > rate / 200U ? (uint16_t)(s->total - rate / 200U) : 0U;
			s->u.s.log_ratio = logf(((float)p->end_hz * HSTOCK_TWO_PI) / ((float)p->start_hz * HSTOCK_TWO_PI));
			s->u.s.scale = (float)p->duration_ms / 1000.0f * ((float)p->start_hz * HSTOCK_TWO_PI) /
			               s->u.s.log_ratio;
			return true;
		default:
			return false;
	}
}

/* next sample; *done = the slot is free again (this sample still counts) */
static inline float hstock_step(struct hstock_state *s, uint32_t (*rnd15)(void), bool *done)
{
	float v = 0.0f;

	*done = false;
	switch(s->slot)
	{
		case HSTOCK_TICK:
		case HSTOCK_CLICK:
			if(s->index >= s->total)
			{
				*done = true;
				return 0.0f;
			}
			return (float)s->u.w.wave[s->index++] * s->gain / 127.0f;
		case HSTOCK_PULSE:
			v = s->index >= s->u.p.high ? -s->gain : s->gain;
			if(++s->index == s->total)
			{
				if(s->u.p.repeat == 0U)
				{
					*done = true;
				}
				else
				{
					s->u.p.repeat--;
					s->index = 0U;
				}
			}
			return v;
		case HSTOCK_LFO:
			v = hstock_sin(s->u.l.phase) * s->gain;
			s->u.l.phase += s->u.l.step;
			if(s->u.l.phase > HSTOCK_TWO_PI)
			{
				s->u.l.phase -= HSTOCK_TWO_PI;
			}
			if(s->u.l.lfo_step != 0.0f)
			{
				v *= (1.0f - s->u.l.depth) + s->u.l.depth * hstock_sin(s->u.l.lfo_phase);
				s->u.l.lfo_phase += s->u.l.lfo_step;
				if(s->u.l.lfo_phase > HSTOCK_TWO_PI)
				{
					s->u.l.lfo_phase -= HSTOCK_TWO_PI;
				}
			}
			*done = ++s->index == s->total;
			return v;
		case HSTOCK_RANDOM:
			if(s->u.r.period_index++ > s->u.r.period)
			{
				s->u.r.period_index = 0U;
				s->u.r.cycles = 0U;
				s->u.r.phase = 0.0f;
				s->u.r.gain = hstock_gain(3 - (int)(rnd15() & 7U));
			}
			s->u.r.phase += s->u.r.step;
			if(s->u.r.phase > HSTOCK_TWO_PI)
			{
				s->u.r.phase -= HSTOCK_TWO_PI;
				s->u.r.cycles++;
			}
			else if(s->u.r.phase < -HSTOCK_TWO_PI)
			{
				s->u.r.phase += HSTOCK_TWO_PI;
				s->u.r.cycles++;
			}
			v = s->u.r.cycles > 1U ? 0.0f : s->gain * hstock_sin(s->u.r.phase) * s->u.r.gain;
			*done = s->index++ == s->total;
			return v;
		case HSTOCK_SWEEP:
			v = s->u.s.scale *
			    (expf((float)s->index / (float)s->total * s->u.s.log_ratio) - 1.0f);
			v = hstock_sin(fmodf(v, HSTOCK_TWO_PI));
			if(s->index < s->u.s.attack)
			{
				v *= (float)s->index / (float)s->u.s.attack;
			}
			if(s->index >= s->u.s.release)
			{
				v *= 1.0f - (float)(s->index - s->u.s.release) /
				                ((float)(s->total - s->u.s.release) - 1.0f);
			}
			*done = ++s->index == s->total;
			return v * s->gain;
		default:
			*done = true;
			return 0.0f;
	}
}

/* Rumble (0x17cd0): what the two motor speeds of the PC become. Gains in dB, rates in Hz. */
struct hstock_rumble
{
	int8_t left_gain_db, right_gain_db;
	float left_rate_hz, right_rate_hz;
};

static inline struct hstock_rumble hstock_rumble(uint16_t intensity, uint16_t left, uint16_t right,
                                                 int16_t offset_db)
{
	struct hstock_rumble r;
	float x = (float)left / 65535.0f;
	int code;

	switch(intensity)
	{
		case 16: code = 16; break;
		case 60: code = 12; break;
		case 100: code = 8; break;
		case 200: code = 4; break;
		case 1000: code = -4; break;
		case 8000: code = -8; break;
		case 16000: code = -12; break;
		default: code = 0; break;
	}
	r.left_gain_db = (int8_t)((int)((uint32_t)left * 24U / 100000U) + 2 + offset_db + code -
	                          (left >= 1000U ? 12 : 18));
	r.right_gain_db = (int8_t)((int)(right / 10000U) - (right >= 1000U ? 14 : 20));
	/* as in the stock code: the right side's rate comes from the left speed, scaled by 2^-32 */
	r.right_rate_hz = 12.0f + (float)left * 2.3283064e-10f * 35.0f;
	r.left_rate_hz = x > 0.2f ? 10.0f + (x - 0.4f) * 6.0f : 10.0f;
	return r;
}
