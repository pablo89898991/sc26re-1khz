/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Hardware test of the remapper: see hwtest.h. Also built into the simulator. */
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "hwtest.h"
#include "remap.h"
#ifndef SC26RE_SIM
#include "haptics.h"
#include "lizard.h"
#endif

#ifndef CONFIG_IBEX_BUILD_TIMESTAMP
#define CONFIG_IBEX_BUILD_TIMESTAMP 0 /* the simulator */
#endif

#define HWT_LOG_OFF (HWT_STEP_SIZE * HWT_MAX_STEPS)

static uint8_t *hb;       /* script, then the log (NULL: no test loaded) */
static size_t hb_size;
static uint8_t n_steps;
static uint8_t step;
static bool armed, running, overflow, aborted, final_pending, snapshot, live_pad;
static int64_t t0, step_end, last_move;
static uint16_t log_n, read_off, end_ms;
static uint8_t last_entry[HWT_ENTRY_SIZE];
static uint8_t base_fb;
static int32_t base_mv[3]; /* the monitor's mouse / wheel totals when the script started */

static uint8_t snap_e[HWT_ENTRY_SIZE]; /* snapshot mode: the outputs of the last pass */
static bool snap_have;

static size_t log_cap(void)
{
	return hb_size > HWT_LOG_OFF ? (hb_size - HWT_LOG_OFF) / HWT_ENTRY_SIZE : 0U;
}

static void put_entry(const uint8_t *e)
{
	if(log_n >= log_cap())
	{
		overflow = true;
		return;
	}
	memcpy(&hb[HWT_LOG_OFF + log_n * HWT_ENTRY_SIZE], e, HWT_ENTRY_SIZE);
	memcpy(last_entry, e, HWT_ENTRY_SIZE);
	log_n++;
}

/* snapshot mode: a step ends, its last pass's outputs go in the log */
static void snap_step_end(void)
{
	if(snapshot && snap_have)
	{
		put_entry(snap_e);
		snap_have = false;
	}
}

/* after a run the outputs stay muted a while (v51 test 66): the test profile's toggled keys,
 * mouse buttons and the rest of a big mouse move used to reach the PC between two runs and the
 * page's restore (a random profile's toggled Alt + F4 closed the browser, mouse button 4 went
 * back a page); the next run or HWT_QUIET_MS ends it, the remapper lets go of everything */
#define HWT_QUIET_MS 15000
static int64_t quiet_until;

static void stop(void)
{
	if(running || armed)
	{
		quiet_until = k_uptime_get() + HWT_QUIET_MS;
		remap_hwtest_ended();
	}
	running = false;
	armed = false;
}

bool hwtest_running(void)
{
	return running || (quiet_until != 0 && k_uptime_get() < quiet_until);
}

bool hwtest_pad_quiet(void)
{
	return running && !live_pad;
}

static void load_step(struct controller_report *r, const uint8_t *s)
{
	r->buttons = sys_get_le32(&s[2]);
	r->trigger_left = (int16_t)sys_get_le16(&s[6]);
	r->trigger_right = (int16_t)sys_get_le16(&s[8]);
	r->stick_left_x = (int16_t)sys_get_le16(&s[10]);
	r->stick_left_y = (int16_t)sys_get_le16(&s[12]);
	r->stick_right_x = (int16_t)sys_get_le16(&s[14]);
	r->stick_right_y = (int16_t)sys_get_le16(&s[16]);
	r->touchpad_left_x = (int16_t)sys_get_le16(&s[18]);
	r->touchpad_left_y = (int16_t)sys_get_le16(&s[20]);
	r->touchpad_left_pressure = sys_get_le16(&s[22]);
	r->touchpad_right_x = (int16_t)sys_get_le16(&s[24]);
	r->touchpad_right_y = (int16_t)sys_get_le16(&s[26]);
	r->touchpad_right_pressure = sys_get_le16(&s[28]);
	r->gyro_x = (int16_t)sys_get_le16(&s[30]);
	r->gyro_y = (int16_t)sys_get_le16(&s[32]);
	r->gyro_z = (int16_t)sys_get_le16(&s[34]);
	r->accel_x = (int16_t)sys_get_le16(&s[36]);
	r->accel_y = (int16_t)sys_get_le16(&s[38]);
	r->accel_z = (int16_t)sys_get_le16(&s[40]);
}

void hwtest_apply(struct controller_report *r, int64_t now_ms)
{
	if(!armed && !running)
	{
		return;
	}
	if(hb == NULL || (r->buttons & BIT(CONTROLLER_BUTTON_STEAM)))
	{
		/* the physical Steam button (or a profile upload that took the buffer) ends it */
		aborted = hb != NULL;
		stop();
		return;
	}
	if(armed)
	{
		armed = false;
		running = true;
		remap_hwtest_started();
		step = 0;
		t0 = now_ms;
		step_end = now_ms + sys_get_le16(&hb[0]);
		last_move = now_ms;
		{
			uint8_t mon[30];

			remap_monitor(mon);
			base_mv[0] = (int32_t)sys_get_le32(&mon[20]);
			base_mv[1] = (int32_t)sys_get_le32(&mon[24]);
			base_mv[2] = (int16_t)sys_get_le16(&mon[28]);
			base_fb = remap_haptic_count();
		}
	}
	while(running && now_ms >= step_end)
	{
		snap_step_end();
		if(++step >= n_steps || step_end - t0 >= (int64_t)HWT_MAX_MS)
		{
			end_ms = (uint16_t)(now_ms - t0);
			stop();
			final_pending = !snapshot; /* the last movement totals still go in the log */
			return;
		}
		step_end += sys_get_le16(&hb[step * HWT_STEP_SIZE]);
	}
	load_step(r, &hb[step * HWT_STEP_SIZE]);
}

void hwtest_log(const struct controller_report *r, int64_t now_ms)
{
	uint8_t mon[30], e[HWT_ENTRY_SIZE];
	bool moved, final = final_pending;

	final_pending = false;
	if((!running && !final) || hb == NULL)
	{
		return;
	}
	remap_monitor(mon);
	sys_put_le16((uint16_t)(now_ms - t0), &e[0]);
	e[2] = mon[3];               /* mouse buttons */
	e[3] = mon[2];               /* shifted groups */
	memcpy(&e[4], &mon[4], 8);   /* keyboard report */
	sys_put_le32(r->buttons, &e[12]); /* the Steam pad's buttons after the remapper */
	memcpy(&e[16], &mon[16], 4); /* Xbox buttons */
	/* mouse dx, dy, wheel: totals since the script started */
	sys_put_le32((uint32_t)((int32_t)sys_get_le32(&mon[20]) - base_mv[0]), &e[20]);
	sys_put_le32((uint32_t)((int32_t)sys_get_le32(&mon[24]) - base_mv[1]), &e[24]);
	sys_put_le16((uint16_t)((int16_t)sys_get_le16(&mon[28]) - base_mv[2]), &e[28]);
	e[30] = remap_xbox_trigger(0);
	e[31] = remap_xbox_trigger(1);
	for(int i = 0; i < 2; ++i)
	{
		int16_t x, y;

		remap_xbox_stick(i, &x, &y);
		e[32 + 2 * i] = (uint8_t)(int8_t)(x / 256);
		e[33 + 2 * i] = (uint8_t)(int8_t)(y / 256);
	}
	{
		uint16_t ax, ay;

		remap_abs_pos(&ax, &ay); /* mouse region: the absolute cursor */
		sys_put_le16(ax, &e[36]);
		sys_put_le16(ay, &e[38]);
	}
	e[40] = (uint8_t)(remap_haptic_count() - base_fb);
	e[41] = mon[0]; /* active profile */
	/* the Steam pad's sticks and triggers after the remapper */
	sys_put_le16((uint16_t)r->stick_left_x, &e[42]);
	sys_put_le16((uint16_t)r->stick_left_y, &e[44]);
	sys_put_le16((uint16_t)r->stick_right_x, &e[46]);
	sys_put_le16((uint16_t)r->stick_right_y, &e[48]);
	sys_put_le16((uint16_t)r->trigger_left, &e[50]);
	sys_put_le16((uint16_t)r->trigger_right, &e[52]);
	if(snapshot)
	{
		/* one entry per step: the outputs of its last pass (written when the step ends) */
		memcpy(snap_e, e, sizeof(e));
		snap_have = true;
		return;
	}
	else
	{
		/* analog outputs alone (mouse, wheel, Xbox and Steam sticks / triggers): at most every HWT_MOVE_MS */
		moved = log_n > 0 && (memcmp(&e[20], &last_entry[20], 20) != 0 || memcmp(&e[42], &last_entry[42], 12) != 0);
		if(log_n > 0 && memcmp(&e[2], &last_entry[2], 18) == 0 && memcmp(&e[40], &last_entry[40], 2) == 0 &&
		   !(moved && (final || now_ms - last_move >= HWT_MOVE_MS)))
		{
			return;
		}
		if(moved)
		{
			last_move = now_ms;
		}
	}
	put_entry(e);
}

void hwtest_buffer_lost(void)
{
	aborted = running || armed;
	stop();
	hb = NULL;
}

#ifndef SC26RE_SIM
static int8_t route_result;
#endif

int hwtest_set(const uint8_t *v, size_t len)
{
	if(len < 1U)
	{
		return -EINVAL;
	}
	switch(v[0])
	{
	case 1: /* script bytes: off u16, data */
	{
		uint16_t off;

		if(len < 3U)
		{
			return -EINVAL;
		}
		if(running || armed)
		{
			return -EBUSY;
		}
		if(hb == NULL)
		{
			hb = remap_hwtest_buffer(&hb_size);
			if(hb == NULL)
			{
				return -EBUSY;
			}
		}
		off = sys_get_le16(&v[1]);
		if((size_t)off + (len - 3U) > HWT_LOG_OFF)
		{
			return -EINVAL;
		}
		memcpy(&hb[off], &v[3], len - 3U);
		return 0;
	}
	case 2: /* start: number of steps */
		if(hb == NULL || len < 2U || v[1] == 0U || v[1] > HWT_MAX_STEPS || running || armed)
		{
			return -EINVAL;
		}
		n_steps = v[1];
		snapshot = len >= 3U && (v[2] & 1U); /* 1: one entry at the end of each step */
		live_pad = len >= 3U && (v[2] & 2U); /* 2: the pad report carries the script (firmware test) */
		snap_have = false;
		log_n = 0;
		read_off = 0;
		end_ms = 0;
		overflow = aborted = final_pending = false;
		armed = true;
		return 0;
	case 3: /* stop, give the buffer back */
		stop();
		hb = NULL;
		remap_hwtest_release();
		return 0;
	case 4: /* log read position (entries) */
		if(len < 3U)
		{
			return -EINVAL;
		}
		read_off = sys_get_le16(&v[1]);
		return 0;
#ifndef SC26RE_SIM
	case 5: /* v51.23: where a haptic command would play: state, side, 1 = a rotational-level tick */
		if(len < 4U)
		{
			return -EINVAL;
		}
		route_result = (int8_t)haptics_hwtest_route(v[1], v[2], v[3] != 0U);
		return 0;
	case 6: /* v51.23: as if a new link to the PC came up: the key and button state goes out again */
		lizard_transport_reset();
		return 0;
#endif
	default:
		return -EINVAL;
	}
}

/* main loop timing, since the last read of sc26re/perf */
static uint32_t pf_n, pf_read_sum, pf_remap_sum, pf_remap_max, pf_gap_max, pf_read_max;
static uint32_t pf_gap_hist[6]; /* gaps < 1.2 ms, < 2, < 3, < 5, < 8, longer */

void hwtest_perf(uint32_t read_us, uint32_t remap_us, uint32_t gap_us)
{
	static const uint32_t edge[5] = { 1200, 2000, 3000, 5000, 8000 };
	int b = 0;

	pf_n++;
	pf_read_sum += read_us;
	pf_remap_sum += remap_us;
	pf_read_max = MAX(pf_read_max, read_us);
	pf_remap_max = MAX(pf_remap_max, remap_us);
	pf_gap_max = MAX(pf_gap_max, gap_us);
	while(b < 5 && gap_us >= edge[b])
	{
		b++;
	}
	pf_gap_hist[b]++;
}

#ifndef SC26RE_SIM
/* ---- the cycle counter for the remapper's section timers (test builds) ---- */
#include <cmsis_core.h>

uint32_t hwtest_dwt(void)
{
	static bool on;

	if(!on)
	{
		CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
		DWT->CYCCNT = 0;
		DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
		on = true;
	}
	return DWT->CYCCNT;
}
#else
uint32_t hwtest_dwt(void) { return 0; }
#endif

#ifdef CONFIG_IBEX_HWTEST_PERF
/* the report loop by stage: running sums since power-on (a repeated read does not lose a window)
 * and the longest stage since the last read of sc26re/perf3m */
static uint64_t seg_cyc[HWT_SEG_N];
static uint32_t seg_max[HWT_SEG_N], seg_passes, seg_sent, seg_last;

void hwtest_seg(int i)
{
#ifndef SC26RE_SIM
	uint32_t now = k_cycle_get_32(), d = now - seg_last;

	seg_last = now;
	if(i == HWT_SEG_TAIL)
	{
		seg_passes++;
	}
	if(i == HWT_SEG_SEND)
	{
		seg_sent++;
	}
	if(i >= 0 && i < HWT_SEG_N && d < 0x40000000U)
	{
		seg_cyc[i] += d;
		seg_max[i] = MAX(seg_max[i], d);
	}
#else
	ARG_UNUSED(i);
#endif
}

#if !defined(SC26RE_SIM)
/* sampling profiler (hwtest builds): every ~1.013 ms (off the 1 ms loops' phase) the program
 * counter of the interrupted thread, from its exception frame on the process stack */
#include <cmsis_core.h>
#define PROF_N 32
static uint32_t prof_pc[PROF_N];
static volatile uint16_t prof_n;
static volatile bool prof_on;

static void prof_tick(struct k_timer *t)
{
	ARG_UNUSED(t);
	if(prof_on && prof_n < PROF_N)
	{
		const uint32_t *psp = (const uint32_t *)__get_PSP();

		prof_pc[prof_n++] = psp != NULL ? psp[6] : 0U;
	}
}
static K_TIMER_DEFINE(prof_timer, prof_tick, NULL);
#endif

static uint32_t acc_cyc[HWT_ACC_N], acc_cnt[HWT_ACC_N];

void hwtest_acc(int slot, uint32_t cycles)
{
	if(slot >= 0 && slot < HWT_ACC_N)
	{
		acc_cyc[slot] += cycles; /* wraps: the page takes differences */
		acc_cnt[slot]++;
	}
}

static uint32_t tp_frames;
static uint64_t tp_read_cyc, tp_proc_cyc;

void hwtest_tp(uint32_t read_cyc, uint32_t proc_cyc)
{
	tp_frames++;
	tp_read_cyc += read_cyc;
	tp_proc_cyc += proc_cyc;
}

static struct
{
	const char *name;
	struct k_thread *t;
} hwt_threads[14];
static int hwt_thread_n;

void hwtest_thread(const char *name, struct k_thread *t)
{
	if(hwt_thread_n < (int)ARRAY_SIZE(hwt_threads))
	{
		hwt_threads[hwt_thread_n].name = name;
		hwt_threads[hwt_thread_n].t = t;
		hwt_thread_n++;
	}
}

#endif /* CONFIG_IBEX_HWTEST_PERF */

bool hwtest_read(const char *path, uint8_t *buf, size_t capacity, size_t *len)
{
#ifdef CONFIG_IBEX_HWTEST_PERF
#if !defined(SC26RE_SIM)
	if(strcmp(path, "sc26re/prof/start") == 0 && capacity >= 2)
	{
		/* a new window of PROF_N samples; the timer runs from the first start on */
		static bool started;

		prof_on = false;
		prof_n = 0;
		if(!started)
		{
			k_timer_start(&prof_timer, K_USEC(1013), K_USEC(1013));
			started = true;
		}
		prof_on = true;
		sys_put_le16(PROF_N, &buf[0]);
		*len = 2;
		return true;
	}
	if(strncmp(path, "sc26re/prof/", 12) == 0 && capacity >= 2 + 4 * 13)
	{
		/* chunk k: samples taken so far (le16), then 13 program counters from k * 13 */
		int k = atoi(path + 12);
		uint16_t n = prof_n;

		sys_put_le16(n, &buf[0]);
		for(int i = 0; i < 13; ++i)
		{
			int at = k * 13 + i;

			sys_put_le32(at < n ? prof_pc[at] : 0U, &buf[2 + 4 * i]);
		}
		*len = 2 + 4 * 13;
		return true;
	}
#endif
	if(strncmp(path, "sc26re/hwacc/", 13) == 0 && capacity >= 56)
	{
		/* page p: slots 7p..7p+6, each DWT cycles then calls (le32, wrap), since power-on */
		int pg = atoi(path + 13);

		memset(buf, 0, 56);
		for(int i = 0; i < 7; ++i)
		{
			int sl = pg * 7 + i;

			if(sl < HWT_ACC_N)
			{
				sys_put_le32(acc_cyc[sl], &buf[8 * i]);
				sys_put_le32(acc_cnt[sl], &buf[8 * i + 4]);
			}
		}
		*len = 56;
		return true;
	}
	if(strcmp(path, "sc26re/tptime") == 0 && capacity >= 20)
	{
		/* trackpad frames processed, then the I2C read and the processing in DWT cycles
		 * (le64 each), since power-on */
		sys_put_le32(tp_frames, &buf[0]);
		sys_put_le64(tp_read_cyc, &buf[4]);
		sys_put_le64(tp_proc_cyc, &buf[12]);
		*len = 20;
		return true;
	}
#if !defined(SC26RE_SIM) && defined(CONFIG_THREAD_RUNTIME_STATS)
	if(strncmp(path, "sc26re/tusage/", 14) == 0 && capacity >= 20)
	{
		/* n < 90: the n-th registered thread; 90 main, 91 system work queue; 99 all threads and
		 * idle. Cycles run (le64), then the name (8 bytes) or for 99 the idle cycles (le64) */
		int want = atoi(path + 14);
		k_thread_runtime_stats_t st;
		struct k_thread *t = NULL;
		const char *name = "";

		memset(buf, 0, 20);
		if(want == 99)
		{
			if(k_thread_runtime_stats_all_get(&st) == 0)
			{
				sys_put_le64(st.execution_cycles, &buf[0]);
#ifdef CONFIG_SCHED_THREAD_USAGE_ALL
				sys_put_le64(st.idle_cycles, &buf[8]);
#endif
				*len = 20;
			}
			else
			{
				*len = 0;
			}
			return true;
		}
		if(want == 90)
		{
			extern struct k_thread z_main_thread;

			t = &z_main_thread;
			name = "main";
		}
		else if(want == 91)
		{
			t = &k_sys_work_q.thread;
			name = "sysworkq";
		}
		else if(want >= 0 && want < hwt_thread_n)
		{
			t = hwt_threads[want].t;
			name = hwt_threads[want].name;
		}
		if(t == NULL || k_thread_runtime_stats_get(t, &st) != 0)
		{
			*len = 0;
			return true;
		}
		sys_put_le64(st.execution_cycles, &buf[0]);
		strncpy((char *)&buf[8], name, 8);
		*len = 20;
		return true;
	}
#endif
#ifndef SC26RE_SIM
	if(strcmp(path, "sc26re/perf3") == 0 && capacity >= 4 + 4 * HWT_SEG_N)
	{
		/* passes, then each stage's total in us since power-on (le32, wraps) */
		sys_put_le32(seg_passes, &buf[0]);
		for(int i = 0; i < HWT_SEG_N; ++i)
		{
			sys_put_le32((uint32_t)k_cyc_to_us_floor64(seg_cyc[i]), &buf[4 + 4 * i]);
		}
		*len = 4 + 4 * HWT_SEG_N;
		return true;
	}
	if(strcmp(path, "sc26re/perf3m") == 0 && capacity >= 4 + 2 * HWT_SEG_N)
	{
		/* reports handed to the links (le32, since power-on), each stage's longest in us since the last read */
		sys_put_le32(seg_sent, &buf[0]);
		for(int i = 0; i < HWT_SEG_N; ++i)
		{
			sys_put_le16((uint16_t)MIN(k_cyc_to_us_floor32(seg_max[i]), 0xFFFFU), &buf[4 + 2 * i]);
			seg_max[i] = 0;
		}
		*len = 4 + 2 * HWT_SEG_N;
		return true;
	}
#endif
#endif /* CONFIG_IBEX_HWTEST_PERF */
#ifndef SC26RE_SIM
	if(strcmp(path, "sc26re/perf2") == 0 && capacity >= 48)
	{
		/* the remapper pass by section, us summed since the last read; then the bindings
		 * loop's lookups (binding() + bound()) in us and the bound sources counted */
		extern void remap_perf_get(uint32_t out[12]);
		uint32_t v[12];

		remap_perf_get(v);
		for(int i = 0; i < 12; ++i)
		{
			sys_put_le32(v[i], &buf[4 * i]);
		}
		*len = 48;
		return true;
	}
#endif
	if(strcmp(path, "sc26re/perf") == 0 && capacity >= 48)
	{
		/* passes, mean / max of the scan (incl. its wait) and the remapper, the longest gap,
		 * gap histogram; reading starts a new window */
		uint32_t v[12] = { pf_n, pf_n ? pf_read_sum / pf_n : 0, pf_read_max, pf_n ? pf_remap_sum / pf_n : 0, pf_remap_max,
		                   pf_gap_max, pf_gap_hist[0], pf_gap_hist[1], pf_gap_hist[2], pf_gap_hist[3], pf_gap_hist[4],
		                   pf_gap_hist[5] };

		for(int i = 0; i < 12; ++i)
		{
			sys_put_le32(v[i], &buf[4 * i]);
		}
		pf_n = pf_read_sum = pf_remap_sum = pf_remap_max = pf_gap_max = pf_read_max = 0;
		memset(pf_gap_hist, 0, sizeof(pf_gap_hist));
		*len = 48;
		return true;
	}
	if(strcmp(path, "sc26re/hwt_st") == 0 && capacity >= 10)
	{
		buf[0] = (uint8_t)((hb ? 1U : 0U) | (armed ? 2U : 0U) | (running ? 4U : 0U) | (overflow ? 8U : 0U) |
		                   (aborted ? 16U : 0U));
		buf[1] = step;
		sys_put_le16(log_n, &buf[2]);
		sys_put_le16(end_ms, &buf[4]);
		sys_put_le16((uint16_t)log_cap(), &buf[6]);
		buf[8] = HWT_MAX_STEPS;
		buf[9] = 4; /* version: 2 = gyro / accel in the steps; Steam pad, Xbox analog, haptics, profile in the log; snapshots; 3 = a snapshot at the end of every step */
		*len = 10;
		return true;
	}
	if(strcmp(path, "sc26re/fwid") == 0 && capacity >= 5)
	{
		/* which build this is (the page cannot tell test builds apart otherwise) */
		sys_put_le32((uint32_t)CONFIG_IBEX_BUILD_TIMESTAMP, &buf[0]);
#ifdef SC26RE_SIM
		buf[4] = 4; /* hardware test version */
#else
		buf[4] = 5; /* 5: haptic routing and new link checks (sc26re/hwt 5, 6; hwt_route) */
#endif
		*len = 5;
		return true;
	}
#ifndef SC26RE_SIM
	if(strcmp(path, "sc26re/hwt_route") == 0 && capacity >= 1)
	{
		buf[0] = (uint8_t)route_result;
		*len = 1;
		return true;
	}
#endif
	if(strcmp(path, "sc26re/hwt_log") == 0 && capacity >= 2U + HWT_ENTRY_SIZE)
	{
		/* one entry per read, after its index: a read the page repeats (reply lost) shows up
		 * as the next index, and the page sets the position back */
		if(hb == NULL || running || read_off >= log_n)
		{
			*len = 0;
			return true;
		}
		sys_put_le16(read_off, &buf[0]);
		memcpy(&buf[2], &hb[HWT_LOG_OFF + read_off * HWT_ENTRY_SIZE], HWT_ENTRY_SIZE);
		read_off++;
		*len = 2U + HWT_ENTRY_SIZE;
		return true;
	}
	return false;
}
