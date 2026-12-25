/* pad_even.h: a finger moving steadily must move by the same amount in every report, at any report
 * rate; touch, lift, a pause and the other pad must not bring old movement along. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pad_even.h"

static int bad, total;
#define CHECK(c, ...) do { total++; if(!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while(0)
static double jit(double a) { return ((double)rand() / RAND_MAX * 2 - 1) * a; }

/*
 * The way of a finger moving at a steady speed: readings every frame_ms (+- jitter), taken up by a
 * report loop pass (0.9 - 1.3 ms) and now and then a second time by the other sender right after, given
 * to the PC every report_ms (a waiting report is replaced by a newer one). Returns the largest speed
 * error in % between two reports; *late: how much older the position is than without spreading, ms.
 */
static double swipe(int even, double frame_ms, double report_ms, double jitter_ms, double *late)
{
	struct pad_even s = { 0 };
	double worst = 0, prev = 0, pt = 0, next = 0, seen = -1, pass = 0.3, have = -1, sum = 0;
	uint32_t base = 0xFFFFF000u; /* the clock wraps on the way */
	int n = 0;

	for(double t = 1; t < 200; t += report_ms)
	{
		while(pass <= t - 0.05)
		{
			while(next <= pass) { seen = next; next += frame_ms + jit(jitter_ms); }
			have = seen;
			pass += 1.1 + jit(0.2);
		}
		int16_t v[4] = { (int16_t)(-25000 + 250 * have), 0, 0, 0 };
		int16_t raw = v[0];
		bool to[2] = { true, false };
		double at = t + jit(0.03); /* the clock ticks every 30 us */
		if(even) pad_even_step(&s, base + (uint32_t)(int64_t)(have * 1000), base + (uint32_t)(at * 1000), to, v);
		if(t > 25)
		{
			double e = fabs((v[0] - prev) / (t - pt) / 250.0 - 1) * 100;
			if(e > worst) worst = e;
			sum += (raw - v[0]) / 250.0; n++;
		}
		prev = v[0]; pt = t;
	}
	*late = sum / n;
	return worst;
}

int main(void)
{
	double l;
	static const double rates[] = { 1, 2, 4, 1.37, 7.5 }, frames[] = { 3.28, 4.0 };

	srand(1);
	for(unsigned f = 0; f < 2; f++) for(unsigned r = 0; r < 5; r++)
	{
		double off = swipe(0, frames[f], rates[r], 0.3, &l), on = 0;
		for(int i = 0; i < 200; i++) { double e = swipe(1, frames[f], rates[r], 0.3, &l); if(e > on) on = e; }
		printf("readings %.2f ms, reports %.2f ms: speed off by up to %.0f %% -> %.1f %%, %.1f ms later\n", frames[f], rates[r], off, on, l);
		CHECK(on < 8.0, "uneven");
	}
	/* first touch at once, lift at once, next touch elsewhere without a jump from the old place */
	struct pad_even s = { 0 };
	bool on[2] = { true, false }, none[2] = { false, false }, both[2] = { true, true };
	int16_t v[4] = { 9000, -9000, 0, 0 };
	pad_even_step(&s, 100000, 100500, on, v); CHECK(v[0] == 9000 && v[1] == -9000, "first touch");
	for(int i = 1; i < 6; i++) { int16_t w[4] = { (int16_t)(9000 + i * 100), -9000, 0, 0 }; pad_even_step(&s, 100000 + i * 3300, 100500 + i * 3300, on, w); memcpy(v, w, sizeof v); }
	CHECK(v[0] > 9300 && v[0] < 9500, "moving: %d", v[0]);
	int16_t z[4] = { 0 }; pad_even_step(&s, 120000, 120200, none, z); CHECK(z[0] == 0 && z[1] == 0, "lift");
	int16_t n[4] = { -20000, 5000, 0, 0 }; pad_even_step(&s, 123300, 123500, on, n); CHECK(n[0] == -20000 && n[1] == 5000, "new touch: %d", n[0]);
	/* the second pad comes in while the first moves */
	int16_t b[4] = { -19900, 5000, 777, 888 }; pad_even_step(&s, 126600, 126800, both, b); CHECK(b[2] == 777 && b[3] == 888 && b[0] <= -19900 && b[0] >= -20000, "second pad");
	/* an older report after a newer one (two senders) does not go into the history */
	int16_t o[4] = { 30000, 0, 777, 888 }; pad_even_step(&s, 123300, 127000, both, o); CHECK(o[0] >= -20000 && o[0] <= -19900, "old report: %d", o[0]);
	/* readings stop, then go on */
	int16_t g[4] = { 1000, 1000, 1, 1 }; pad_even_step(&s, 400000, 400100, both, g); CHECK(g[0] == 1000, "after a gap");
	/* finger stops: ends exactly where it is */
	for(int i = 0; i < 8; i++) { int16_t e[4] = { 2000, 1000, 1, 1 }; pad_even_step(&s, 403300 + i * 3300, 403500 + i * 3300, both, e); if(i == 7) CHECK(e[0] == 2000, "stop"); }
	/* full scale */
	int16_t a1[4] = { -32767, 0, 0, 0 }, a2[4] = { 32767, 0, 0, 0 }; memset(&s, 0, sizeof s);
	pad_even_step(&s, 50000, 50100, on, a1); pad_even_step(&s, 53300, 57650, on, a2); CHECK(abs(a2[0]) < 300, "full scale: %d", a2[0]);
	printf("%d checks, %d failed\n", total, bad);
	return bad != 0;
}
