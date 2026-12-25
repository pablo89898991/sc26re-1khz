/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
/*
 * Even trackpad movement in the reports to the PC (setting tp_even).
 *
 * The trackpads give a new position about every 3.3 ms (stock 4 ms), the reports go out up to every
 * millisecond: 2 or 3 of 4 repeated the old position and the next one jumped. Steam takes the finger's
 * speed from report to report, so its trackball got a random speed when the finger left the pad (seen
 * on v51.24; gone at 250 reports/s). Here each report gets the position on the line between two
 * readings, a fixed 6 ms back: longer than the time between two readings (3.3 - 4 ms) plus the way of a reading
 * into a report (up to 1 ms) and to the PC (up to 1 ms), so there is always a line. The time that
 * counts is when the PC gets the report, not when it was made: two threads make them, sometimes two
 * at once (measured with a finger, v51.25 test 2).
 * Touches, lifts and clicks are not delayed.
 *
 * Plain C without Zephyr: tools/sim/test_pad_even.c.
 */
#include <stdbool.h>
#include <stdint.h>

#define PAD_EVEN_LAG_US 6000
#define PAD_EVEN_GAP_US 30000 /* no reading for this long: start anew */
#define PAD_EVEN_N 4

struct pad_even
{
	uint32_t us[PAD_EVEN_N];   /* when read, newest at [head] */
	int16_t v[PAD_EVEN_N][4];  /* left x, y, right x, y */
	uint8_t head;
	bool touched[2];
};

/* v: the position in this report, replaced by the even one. frame_us: when it was read, now_us: when
 * the PC gets the report */
static inline void pad_even_step(struct pad_even *s, uint32_t frame_us, uint32_t now_us,
                                 const bool touched[2], int16_t v[4])
{
	int32_t step = (int32_t)(frame_us - s->us[s->head]);
	bool anew = step > PAD_EVEN_GAP_US || step < -PAD_EVEN_GAP_US;

	if(step > 0 || anew)
	{
		s->head = (uint8_t)((s->head + 1U) % PAD_EVEN_N);
		s->us[s->head] = frame_us;
	}
	for(int i = 0; anew && i < PAD_EVEN_N; ++i)
	{
		s->us[i] = frame_us;
	}
	for(int pad = 0; pad < 2; ++pad)
	{
		int16_t *p = &v[pad * 2];

		if(!touched[pad])
		{
			s->touched[pad] = false;
			/* the other pad may go on: no old movement left for the next touch here */
			continue;
		}
		if(!s->touched[pad] || anew)
		{
			for(int i = 0; i < PAD_EVEN_N; ++i)
			{
				s->v[i][pad * 2] = p[0];
				s->v[i][pad * 2 + 1] = p[1];
			}
			s->touched[pad] = true;
		}
		else if(step >= 0)
		{
			s->v[s->head][pad * 2] = p[0];
			s->v[s->head][pad * 2 + 1] = p[1];
		}
		{
			uint32_t at = now_us - PAD_EVEN_LAG_US;
			int b = s->head;

			if((int32_t)(at - s->us[b]) < 0)
			{
				for(int i = 1; i < PAD_EVEN_N; ++i)
				{
					int a = (s->head + PAD_EVEN_N - i) % PAD_EVEN_N;
					int32_t since = (int32_t)(at - s->us[a]);
					int32_t len = (int32_t)(s->us[b] - s->us[a]);

					if(len <= 0 || len > PAD_EVEN_GAP_US)
					{
						break; /* nothing older */
					}
					if(since >= 0)
					{
						for(int k = 0; k < 2; ++k)
						{
							int32_t from = s->v[a][pad * 2 + k];
							int32_t to = s->v[b][pad * 2 + k];

							p[k] = (int16_t)(from + (int32_t)((int64_t)(to - from) * since / len));
						}
						b = -1;
						break;
					}
					b = a;
				}
			}
			if(b >= 0)
			{
				p[0] = s->v[b][pad * 2];
				p[1] = s->v[b][pad * 2 + 1];
			}
		}
	}
}
