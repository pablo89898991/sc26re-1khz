/*
 * sc26re-densify: moves the mouse cursor from the controller's gyro mouse at a steady rate of its
 * own (1000 / 2000 / 4000 Hz), filling the time between the controller's reports from the last
 * speed, like Steam Input's gyro_prediction. Started by the SC26RE-1kHz Companion app.
 *
 * stdin, one command per line:
 *   R <hz>        output rate (100..8000)
 *   S <x> <y> [t] (tests) the controller's running totals of gyro mouse counts (int16, wrapping) and the
 *                 report's IMU timestamp (us, wrapping; speed and timing go by it, arrival otherwise)
 *   X             the gyro mouse stopped (or the totals are no longer sent): stop, forget the speed
 *   Q             quit (stdin closing quits too)
 * The controller itself is read here (see "the controller, read directly" below).
 * stdout: "ok <backend>" once ready, "err <text>" on failure; "st <reports/s> <moves/s> <steps/s>" every second.
 *
 * Exact sum: the cursor ends where the controller's totals say. Between reports it runs ahead on
 * the last speed for at most one report interval (8 ms at most), so a stop overshoots by less than
 * one report's movement, which the next report takes back.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <setupapi.h>
#include <hidsdi.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#else
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <linux/uinput.h>
#include <linux/hidraw.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <poll.h>
#endif

/* ---- clock and lock ---- */
#ifdef _WIN32
static LARGE_INTEGER qpf;
static double now_s(void)
{
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart / (double)qpf.QuadPart;
}
static CRITICAL_SECTION lk;
#define LOCK()   EnterCriticalSection(&lk)
#define UNLOCK() LeaveCriticalSection(&lk)
#else
static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&lk)
#define UNLOCK() pthread_mutex_unlock(&lk)
#endif

/* ---- shared state (under lk) ---- */
static volatile int rate_hz = 2000;
static volatile int quit;
static int have;              /* a first report seen since the last X */
static int16_t last_raw[2];   /* last totals as sent */
static double total[2];       /* unwrapped totals (counts) */
static double emitted[2];     /* counts already given to the OS (whole counts) */
static double vel[2];         /* counts per second */
static double ct_last;        /* controller time of the last report (s) */
static double t_arrival;      /* local arrival of the last report */
static double off_min;        /* smallest (arrival - controller time): the fastest delivery */
static double interval = 0.001; /* smoothed controller time between reports */
static uint32_t ts_last;      /* last controller timestamp (us), for unwrapping */
static double ct_base;
static long n_reports, n_moves, n_ticks;
/* recent reports in controller time, for the speed */
#define HIST 64
static double h_t[HIST], h_x[HIST], h_y[HIST];
static int h_n, h_i;

#ifdef DENSIFY_TEST
static const char *backend = "test";
static long sum_x, sum_y, moves_x;
static int out_init(void) { return 0; }
static void out_move(int dx, int dy) { sum_x += dx; sum_y += dy; if(dx) moves_x++; fprintf(stderr, "m %.6f %d %d\n", now_s(), dx, dy); }
#elif defined(_WIN32)
static const char *backend = "SendInput";
static int out_init(void) { return 0; }
static void out_move(int dx, int dy)
{
	INPUT in;
	memset(&in, 0, sizeof(in));
	in.type = INPUT_MOUSE;
	in.mi.dx = dx;
	in.mi.dy = dy;
	in.mi.dwFlags = MOUSEEVENTF_MOVE;
	SendInput(1, &in, sizeof(in));
}
#else
static const char *backend = "uinput";
static int ufd = -1;
static int out_init(void)
{
	struct uinput_setup us;

	ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if(ufd < 0)
	{
		return -1;
	}
	ioctl(ufd, UI_SET_EVBIT, EV_KEY);
	ioctl(ufd, UI_SET_KEYBIT, BTN_LEFT); /* a pointer device needs a button to be one */
	ioctl(ufd, UI_SET_EVBIT, EV_REL);
	ioctl(ufd, UI_SET_RELBIT, REL_X);
	ioctl(ufd, UI_SET_RELBIT, REL_Y);
	memset(&us, 0, sizeof(us));
	us.id.bustype = BUS_VIRTUAL;
	us.id.vendor = 0x28de;
	us.id.product = 0x5c26;
	strcpy(us.name, "SC26RE-1kHz Companion gyro mouse");
	if(ioctl(ufd, UI_DEV_SETUP, &us) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0)
	{
		close(ufd);
		ufd = -1;
		return -1;
	}
	return 0;
}
static void emit_ev(int type, int code, int val)
{
	struct input_event ie;

	memset(&ie, 0, sizeof(ie));
	ie.type = type;
	ie.code = code;
	ie.value = val;
	if(write(ufd, &ie, sizeof(ie)) < 0)
	{
		/* a full queue drops a move; the next one carries the rest of the sum */
	}
}
static void out_move(int dx, int dy)
{
	if(dx)
	{
		emit_ev(EV_REL, REL_X, dx);
	}
	if(dy)
	{
		emit_ev(EV_REL, REL_Y, dy);
	}
	emit_ev(EV_SYN, SYN_REPORT, 0);
}
#endif

/* one output tick: where the cursor should be now, and the whole counts to get there */
static void tick(void)
{
	int d[2] = { 0, 0 };

	LOCK();
	n_ticks++;
	if(have)
	{
		/* now in controller time (the fastest delivery seen sets the offset), and how far past
		 * the last report: run ahead on the speed while the next report is on its way, for at most
		 * 8 ms (Windows and the browser deliver reports in bursts; a stop overshoots by less than
		 * 8 ms of movement, which the next report takes back) */
		double ahead = (now_s() - off_min) - ct_last;
		double cap = 0.008;

		if(ahead > cap)
		{
			ahead = cap;
		}
		if(ahead < 0)
		{
			ahead = 0;
		}
		for(int i = 0; i < 2; ++i)
		{
			double want = total[i] + vel[i] * ahead;
			double diff = floor(want - emitted[i] + 0.5);

			if(diff != 0)
			{
				d[i] = (int)diff;
				emitted[i] += diff;
			}
		}
	}
	UNLOCK();
	if(d[0] || d[1])
	{
		out_move(d[0], d[1]);
		LOCK();
		n_moves++;
		UNLOCK();
	}
}

/* a report: the totals and, from firmware v51.22, its IMU timestamp (us, wrapping) */
static void on_sample(int x, int y, int has_ts, uint32_t ts)
{
	double t = now_s();

	LOCK();
	n_reports++;
	double ct;

	if(!has_ts)
	{
		ct = t; /* no controller clock: arrival time */
	}
	else if(!have)
	{
		ct_base = 0;
		ct = 0;
	}
	else
	{
		int32_t dus = (int32_t)(ts - ts_last); /* wrap-safe */

		if(dus == 0 && (int16_t)x == last_raw[0] && (int16_t)y == last_raw[1])
		{
			UNLOCK(); /* the same sample again (a button report): nothing new */
			return;
		}
		ct_base += dus * 1e-6;
		ct = ct_base;
	}
	ts_last = ts;
	if(!have)
	{
		have = 1;
		last_raw[0] = (int16_t)x;
		last_raw[1] = (int16_t)y;
		total[0] = emitted[0] = total[1] = emitted[1] = 0;
		vel[0] = vel[1] = 0;
		ct_last = ct;
		off_min = t - ct;
		t_arrival = t;
		h_n = 0;
		h_i = 0;
		h_t[0] = ct;
		h_x[0] = h_y[0] = 0;
		h_n = 1;
		h_i = 1;
		UNLOCK();
		return;
	}
	double dct = ct - ct_last;
	int16_t r[2] = { (int16_t)x, (int16_t)y };

	for(int i = 0; i < 2; ++i)
	{
		int16_t step = (int16_t)(r[i] - last_raw[i]); /* wrap-safe */

		last_raw[i] = r[i];
		total[i] += step;
	}
	/* the delivery offset: the smallest seen, creeping up 2 ms per second to follow clock drift */
	double off = t - ct;

	off_min = off < off_min + (dct > 0 ? dct : 0) * 0.002 ? off : off_min + (dct > 0 ? dct : 0) * 0.002;
	if(dct > 0.00005 && dct < 0.02)
	{
		interval += (dct - interval) * 0.1;
	}
	h_t[h_i] = ct;
	h_x[h_i] = total[0];
	h_y[h_i] = total[1];
	h_i = (h_i + 1) % HIST;
	if(h_n < HIST)
	{
		h_n++;
	}
	/* speed over the last ~6 ms of controller time (smooths delivery bursts); a gap = stopped */
	if(dct > 0.03)
	{
		vel[0] = vel[1] = 0;
	}
	else
	{
		int best = -1;

		for(int k = 1; k < h_n; ++k)
		{
			int j = (h_i - 1 - k + HIST) % HIST;

			if(ct - h_t[j] > 0.03)
			{
				break;
			}
			best = j;
			if(ct - h_t[j] >= 0.006)
			{
				break;
			}
		}
		if(best >= 0 && ct - h_t[best] > 0.0005)
		{
			vel[0] = (total[0] - h_x[best]) / (ct - h_t[best]);
			vel[1] = (total[1] - h_y[best]) / (ct - h_t[best]);
		}
	}
	ct_last = ct;
	t_arrival = t;
	UNLOCK();
}

static void on_stop(void)
{
	LOCK();
	/* finish the sum exactly, then forget */
	int d0 = 0, d1 = 0;

	if(have)
	{
		d0 = (int)floor(total[0] - emitted[0] + 0.5);
		d1 = (int)floor(total[1] - emitted[1] + 0.5);
	}
	have = 0;
	vel[0] = vel[1] = 0;
	UNLOCK();
	if(d0 || d1)
	{
		out_move(d0, d1);
	}
}

static __attribute__((unused)) int active(void)
{
	int a;

	LOCK();
	a = have && now_s() - t_arrival < 0.1;
	UNLOCK();
	return a;
}

static void hid_summary(int *open_n, int *pad_n, int *act, long *marked);
static volatile long hb_ok, hb_fail; /* heartbeats sent / failed */
static void hid_dump(void);
static void stats(double *last_st)
{
	if(now_s() - *last_st >= 1.0)
	{
		*last_st = now_s();
		LOCK();
		int on, pn, act;
		long mk;

		hid_summary(&on, &pn, &act, &mk);
		/* the rest for diagnosis: devices open, devices with pad reports in the last 0.5 s, the
		 * active one, reports with the marker from any device, heartbeats sent and failed */
		long hok = hb_ok, hfail = hb_fail;

		hb_ok = hb_fail = 0;
		printf("st %ld %ld %ld %d %d %d %ld %ld %ld\n", n_reports, n_moves, n_ticks, on, pn, act, mk, hok, hfail);
		hid_dump();
		n_reports = n_moves = n_ticks = 0;
		UNLOCK();
		fflush(stdout);
	}
}

/* ---- output thread: a steady rate ---- */
#ifdef _WIN32
/* Windows wakes a sleeping thread only about every 0.5-1 ms, even with a high resolution timer:
 * sleeping between 0.25-1 ms steps made the moves come in bursts (measured: 2000 Hz gave 600-700
 * moves/s). So while the gyro mouse runs, the last 1.5 ms before each step are spent spinning;
 * with no reports for 0.1 s the thread sleeps 5 ms at a time. */
static DWORD WINAPI out_thread(LPVOID arg)
{
	(void)arg;
	HANDLE tm = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	double next = now_s(), last_st = next;

	if(!tm)
	{
		tm = CreateWaitableTimerW(NULL, TRUE, NULL);
	}
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	while(!quit)
	{
		if(!active())
		{
			LARGE_INTEGER due;

			due.QuadPart = -50000; /* 5 ms */
			SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
			WaitForSingleObject(tm, 20);
			next = now_s();
			tick(); /* finishes a movement that stopped */
			stats(&last_st);
			continue;
		}
		next += 1.0 / rate_hz;
		double wait = next - now_s();

		if(wait < -0.005)
		{
			next = now_s(); /* fell far behind (load): no burst to catch up */
		}
		else if(wait > 0.002)
		{
			LARGE_INTEGER due;

			due.QuadPart = -(LONGLONG)((wait - 0.0015) * 1e7); /* 100 ns units, relative */
			SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
			WaitForSingleObject(tm, 20);
		}
		while(now_s() < next)
		{
			YieldProcessor();
		}
		tick();
		stats(&last_st);
	}
	return 0;
}
#else
static void *out_thread(void *arg)
{
	(void)arg;
	struct timespec ts;
	double last_st = now_s();

	clock_gettime(CLOCK_MONOTONIC, &ts);
	while(!quit)
	{
		long step = 1000000000L / rate_hz;

		ts.tv_nsec += step;
		while(ts.tv_nsec >= 1000000000L)
		{
			ts.tv_nsec -= 1000000000L;
			ts.tv_sec++;
		}
		struct timespec cur;

		clock_gettime(CLOCK_MONOTONIC, &cur);
		if((cur.tv_sec - ts.tv_sec) * 1e9 + (cur.tv_nsec - ts.tv_nsec) > 1e7)
		{
			ts = cur; /* fell far behind: no burst */
		}
		while(clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		{
		}
		tick();
		stats(&last_st);
	}
	return NULL;
}
#endif


/* ---- the controller, read directly (1.7.0) ----
 * Before, a hidden page of the app read the reports (WebHID) and handed them over: Chromium
 * slows down input in a hidden window, and over the Puck it passed ~280 of ~770 reports a
 * second. Now this program opens the controller's HID devices itself (Windows HID, Linux
 * hidraw), next to Steam and the browser:
 *  - once a second it tells the controller that the Companion runs (feature report 1, delete
 *    setting "sc26re/companion"); the controller (firmware v51.22+) then puts the gyro mouse
 *    movement in the pad report: running totals in accel X / Y, marker 0x5C26 in accel Z;
 *  - pad reports (0x42 USB / Puck, 0x45 Bluetooth) with the marker feed the cursor; one
 *    controller at a time; a report without the marker from it stops the movement.
 * Report layout after the report ID: IMU timestamp u32 @29, accel X/Y/Z @33/35/37.
 */
#define VALVE_VID 0x28DE
#define MARK 0x5C26
#define MAX_DEV 16

static void hb_command(uint8_t *cmd63)
{
	static const char path[] = "sc26re/companion";

	memset(cmd63, 0, 63);
	cmd63[0] = 0xF0;              /* delete setting: the controller takes it as the heartbeat */
	cmd63[1] = (uint8_t)(sizeof(path)); /* length with the 0 */
	memcpy(&cmd63[2], path, sizeof(path));
}

static volatile int active_dev = -1;  /* index of the controller feeding the cursor */
/* devices that deliver the pad report: only these get the heartbeat (the Puck has five
 * interfaces; sending to all of them stalled its settings channel) */
static volatile uint8_t pad_dev[MAX_DEV];
/* when each device last gave a pad report: a Bluetooth controller that went away (to the Puck)
 * leaves its device open on Windows without an error; it gets no heartbeat (a feature report to
 * it can block for seconds, holding up the one to the Puck) and is reopened after 2 s */
static volatile double pad_rx[MAX_DEV];
static volatile long hid_reports, hid_marked_all;
/* per device, for the diagnostics file: reports a second (any / pad / marked), the last report ID
 * and length, the last heartbeat (1 sent, -error) */
static volatile long dv_rx[MAX_DEV], dv_pad[MAX_DEV], dv_mk[MAX_DEV];
static volatile int dv_id[MAX_DEV], dv_len[MAX_DEV], dv_az[MAX_DEV];
static volatile long dv_hb[MAX_DEV];
static uint8_t dv_raw[MAX_DEV][56]; /* the last report, as read */
static volatile int dv_raw_n[MAX_DEV], dv_hb_how[MAX_DEV]; /* heartbeat: 1 ioctl on the reading handle, 2 second handle */

/* one input report (with its ID first) from device i */
static void hid_report(int i, const uint8_t *r, int n)
{
	dv_rx[i]++;
	dv_raw_n[i] = n < 56 ? n : 56;
	memcpy(dv_raw[i], r, (size_t)dv_raw_n[i]);
	dv_id[i] = n > 0 ? r[0] : -1;
	dv_len[i] = n;
	if(n < 40 || (r[0] != 0x42 && r[0] != 0x45))
	{
		return;
	}
	dv_pad[i]++;
	pad_dev[i] = 1;
	pad_rx[i] = now_s();
	const uint8_t *d = r + 1;
	int16_t az = (int16_t)(d[37] | d[38] << 8);

	dv_az[i] = az;
	if(az == MARK)
	{
		static double last_mark;

		dv_mk[i]++;
		hid_marked_all++;
		double t = now_s();

		/* one controller at a time; another link takes over when the current one has been quiet
		 * for 0.1 s (the controller moved from the Puck to Bluetooth while the Puck stays
		 * plugged in: its interface kept the cursor and Bluetooth was ignored) */
		if(active_dev >= 0 && active_dev != i)
		{
			if(t - last_mark < 0.1)
			{
				return;
			}
			on_stop();
		}
		active_dev = i;
		last_mark = t;
		hid_reports++;
		on_sample((int16_t)(d[33] | d[34] << 8), (int16_t)(d[35] | d[36] << 8), 1,
		          (uint32_t)d[29] | (uint32_t)d[30] << 8 | (uint32_t)d[31] << 16 | (uint32_t)d[32] << 24);
	}
	else if(active_dev == i)
	{
		active_dev = -1;
		on_stop();
	}
}

#ifdef _WIN32
struct hdev
{
	int used, dead, stale;
	char path[512];
	int base_len;         /* path length before "&col": collections of one device share it */
	volatile double rx_any; /* opened, or the last input report of any kind */
	HANDLE rd, fe;        /* reading (overlapped) and the heartbeat (feature reports) */
	int in_len, feat_len;
	HANDLE th;
};
static struct hdev devs[MAX_DEV];
static CRITICAL_SECTION dlk;

static DWORD WINAPI hid_reader(LPVOID arg)
{
	int i = (int)(intptr_t)arg;
	struct hdev *h = &devs[i];
	uint8_t buf[128];
	OVERLAPPED ov = { 0 };

	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	while(!quit)
	{
		DWORD got = 0;

		ResetEvent(ov.hEvent);
		if(!ReadFile(h->rd, buf, (DWORD)h->in_len, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
		{
			break;
		}
		while(!quit && !h->stale && WaitForSingleObject(ov.hEvent, 100) == WAIT_TIMEOUT)
		{
		}
		if(h->stale)
		{
			CancelIo(h->rd);
			break;
		}
		if(quit)
		{
			CancelIo(h->rd);
			break;
		}
		if(!GetOverlappedResult(h->rd, &ov, &got, FALSE))
		{
			break;
		}
		h->rx_any = now_s();
		hid_report(i, buf, (int)got);
	}
	CloseHandle(ov.hEvent);
	if(active_dev == i)
	{
		active_dev = -1;
		on_stop();
	}
	h->dead = 1;
	return 0;
}

static void hid_scan(void)
{
	GUID g;
	HidD_GetHidGuid(&g);
	HDEVINFO set = SetupDiGetClassDevsW(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);

	if(set == INVALID_HANDLE_VALUE)
	{
		return;
	}
	EnterCriticalSection(&dlk);
	for(int i = 0; i < MAX_DEV; ++i)
	{
		/* gave pad reports, then nothing for 2 s: reopen (stale after a Bluetooth disconnect) */
		if(devs[i].used && !devs[i].dead && pad_dev[i] && now_s() - pad_rx[i] > 2.0)
		{
			devs[i].stale = 1;
			CancelIoEx(devs[i].rd, NULL);
		}
		/* a Bluetooth controller with no report at all for 3 s: reopen (its device appears as it
		 * connects; opened before its HID service is ready it may stay silent). Only Bluetooth:
		 * the Puck's unused interfaces are silent all the time */
		else if(devs[i].used && !devs[i].dead && devs[i].th && !devs[i].stale && now_s() - devs[i].rx_any > 3.0 &&
		        strstr(devs[i].path, "00001812") != NULL)
		{
			devs[i].stale = 1;
			CancelIoEx(devs[i].rd, NULL);
		}
	}
	for(int i = 0; i < MAX_DEV; ++i)
	{
		if(devs[i].used && devs[i].dead)
		{
			if(devs[i].th)
			{
				WaitForSingleObject(devs[i].th, 200);
				CloseHandle(devs[i].th);
			}
			CloseHandle(devs[i].rd);
			if(devs[i].fe != INVALID_HANDLE_VALUE)
			{
				CloseHandle(devs[i].fe);
			}
			memset(&devs[i], 0, sizeof(devs[i]));
			pad_dev[i] = 0;
			pad_rx[i] = 0;
		}
	}
	SP_DEVICE_INTERFACE_DATA ifd = { .cbSize = sizeof(ifd) };

	for(DWORD k = 0; SetupDiEnumDeviceInterfaces(set, NULL, &g, k, &ifd); ++k)
	{
		DWORD need = 0;

		SetupDiGetDeviceInterfaceDetailA(set, &ifd, NULL, 0, &need, NULL);
		if(need == 0 || need > 1024)
		{
			continue;
		}
		union { SP_DEVICE_INTERFACE_DETAIL_DATA_A d; char raw[1024]; } det;

		det.d.cbSize = sizeof(det.d);
		if(!SetupDiGetDeviceInterfaceDetailA(set, &ifd, &det.d, need, NULL, NULL))
		{
			continue;
		}
		const char *path = det.d.DevicePath;
		int known = 0, slot = -1;

		for(int i = 0; i < MAX_DEV; ++i)
		{
			if(devs[i].used && strcmp(devs[i].path, path) == 0)
			{
				known = 1;
			}
			if(!devs[i].used && slot < 0)
			{
				slot = i;
			}
		}
		if(known || slot < 0 || strlen(path) >= sizeof(devs[0].path))
		{
			continue;
		}
		HANDLE rd = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
		                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);

		if(rd == INVALID_HANDLE_VALUE)
		{
			continue;
		}
		HIDD_ATTRIBUTES at = { .Size = sizeof(at) };
		PHIDP_PREPARSED_DATA pp = NULL;
		HIDP_CAPS caps;

		if(!HidD_GetAttributes(rd, &at) || at.VendorID != VALVE_VID || !HidD_GetPreparsedData(rd, &pp))
		{
			CloseHandle(rd);
			continue;
		}
		int ok = HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS;

		HidD_FreePreparsedData(pp);
		/* the vendor collections with the pad report, and those with the settings report (feature
		 * report 1): over Bluetooth Windows splits the controller into collections and the settings
		 * report is not in the one with the pad report (the heartbeat had nowhere to go) */
		int reads = ok && caps.InputReportByteLength >= 40 && caps.InputReportByteLength <= 128;

		if(!ok || (!reads && caps.FeatureReportByteLength < 64))
		{
			CloseHandle(rd);
			continue;
		}
		if(reads)
		{
			HidD_SetNumInputBuffers(rd, 512); /* room for bursts: nothing dropped while busy */
		}
		struct hdev *h = &devs[slot];
		const char *col = strstr(path, "&col");

		if(!col)
		{
			col = strstr(path, "&COL");
		}
		memset(h, 0, sizeof(*h));
		h->used = 1;
		strcpy(h->path, path);
		h->base_len = col ? (int)(col - path) : (int)strlen(path);
		h->rx_any = now_s();
		h->rd = rd;
		h->in_len = caps.InputReportByteLength;
		h->feat_len = caps.FeatureReportByteLength;
		h->fe = h->feat_len >= 64 ? CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
		                                         NULL, OPEN_EXISTING, 0, NULL)
		                          : INVALID_HANDLE_VALUE;
		h->th = reads ? CreateThread(NULL, 0, hid_reader, (LPVOID)(intptr_t)slot, 0, NULL) : NULL;
	}
	LeaveCriticalSection(&dlk);
	SetupDiDestroyDeviceInfoList(set);
}

/* a feature report the way a browser sends it: on the reading handle, overlapped
 * (IOCTL_HID_SET_FEATURE), at the declared length. Over Bluetooth HidD_SetFeature on a second
 * handle reported success but the controller never got it (diagnostics: Companion mode stayed off,
 * while the same report from Brave turned it on). The second handle stays as a fallback. */
#define SC_IOCTL_HID_SET_FEATURE 0x000B0191
static int hid_set_feature(struct hdev *g, uint8_t *buf, int len)
{
	if(g->th && g->rd != INVALID_HANDLE_VALUE)
	{
		OVERLAPPED ov = { 0 };
		DWORD got = 0;
		int ok;

		ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
		ok = DeviceIoControl(g->rd, SC_IOCTL_HID_SET_FEATURE, buf, (DWORD)len, NULL, 0, NULL, &ov);
		if(!ok && GetLastError() == ERROR_IO_PENDING)
		{
			if(WaitForSingleObject(ov.hEvent, 300) == WAIT_OBJECT_0)
			{
				ok = GetOverlappedResult(g->rd, &ov, &got, FALSE);
			}
			else
			{
				CancelIoEx(g->rd, &ov);
				GetOverlappedResult(g->rd, &ov, &got, TRUE);
				SetLastError(ERROR_TIMEOUT);
			}
		}
		DWORD e = GetLastError();

		CloseHandle(ov.hEvent);
		SetLastError(e);
		if(ok)
		{
			dv_hb_how[g - devs] = 1;
			return 1;
		}
	}
	if(g->fe == INVALID_HANDLE_VALUE)
	{
		return 0;
	}
	int ok = HidD_SetFeature(g->fe, buf, (ULONG)len);

	if(!ok && g->th)
	{
		/* Windows keeps a Bluetooth controller's device after it disconnects: a settings handle
		 * from before it came back may take no reports any more: open it again and retry */
		CloseHandle(g->fe);
		g->fe = CreateFileA(g->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
		                    OPEN_EXISTING, 0, NULL);
		ok = g->fe != INVALID_HANDLE_VALUE && HidD_SetFeature(g->fe, buf, (ULONG)len);
	}
	if(ok)
	{
		dv_hb_how[g - devs] = 2;
	}
	return ok;
}

static DWORD WINAPI hid_thread(LPVOID arg)
{
	(void)arg;
	uint8_t cmd[63], buf[256];
	DWORD last_scan = 0, last_hb = 0;

	hb_command(cmd);
	while(!quit)
	{
		DWORD now = GetTickCount();

		if(last_scan == 0 || now - last_scan >= 2000)
		{
			last_scan = now ? now : 1;
			hid_scan();
		}
		/* once a second (the controller waits 2.5 s): every heartbeat takes the Puck's settings
		 * channel for a moment, and pages reading settings wait behind it */
		if(last_hb != 0 && now - last_hb < 1000)
		{
			Sleep(100);
			continue;
		}
		last_hb = now ? now : 1;
		EnterCriticalSection(&dlk);
		for(int i = 0; i < MAX_DEV; ++i)
		{
			struct hdev *h = &devs[i];

			if(!h->used || h->dead || !pad_dev[i] || now_s() - pad_rx[i] > 0.5)
			{
				continue;
			}
			/* to the pad collection itself if it has the settings report, otherwise to the
			 * collections of the same device that have it; the first one that takes it */
			for(int pass = 0; pass < 2; ++pass)
			{
				int sent = 0;

				for(int j = 0; j < MAX_DEV && !sent; ++j)
				{
					struct hdev *g = &devs[j];

					if((pass == 0) != (j == i) || !g->used || g->dead || (g->fe == INVALID_HANDLE_VALUE && !g->th) ||
					   g->feat_len < 64 || g->feat_len > (int)sizeof(buf) || g->base_len != h->base_len ||
					   _strnicmp(g->path, h->path, (size_t)h->base_len) != 0)
					{
						continue;
					}
					memset(buf, 0, sizeof(buf));
					buf[0] = 1;
					memcpy(&buf[1], cmd, 63);
					int ok = hid_set_feature(g, buf, g->feat_len);
					dv_hb[j] = ok ? 1 : -(long)GetLastError();
					if(ok)
					{
						hb_ok++;
						sent = 1;
					}
					else
					{
						hb_fail++;
					}
					if(!ok && !g->th)
					{
						g->dead = 1; /* a settings-only collection left over from a lost link: reopen */
					}
				}
				if(sent)
				{
					break;
				}
			}
		}
		LeaveCriticalSection(&dlk);
		Sleep(100);
	}
	return 0;
}

static void hid_start(void)
{
	InitializeCriticalSection(&dlk);
	CreateThread(NULL, 0, hid_thread, NULL, 0, NULL);
}
#else
struct hdev
{
	int used;
	char name[32];
	int fd;
	int feature;
};
static struct hdev devs[MAX_DEV];

static int hidraw_is_valve(const char *name)
{
	char p[256], line[256];
	FILE *f;
	int ok = 0;

	snprintf(p, sizeof(p), "/sys/class/hidraw/%s/device/uevent", name);
	f = fopen(p, "r");
	if(!f)
	{
		return 0;
	}
	while(fgets(line, sizeof(line), f))
	{
		unsigned bus, vid, pid;

		if(sscanf(line, "HID_ID=%x:%x:%x", &bus, &vid, &pid) == 3 && vid == VALVE_VID)
		{
			ok = 1;
		}
	}
	fclose(f);
	return ok;
}

static void hid_scan(void)
{
	DIR *d = opendir("/dev");
	struct dirent *e;

	if(!d)
	{
		return;
	}
	while((e = readdir(d)))
	{
		if(strncmp(e->d_name, "hidraw", 6) != 0 || strlen(e->d_name) >= sizeof(devs[0].name))
		{
			continue;
		}
		int known = 0, slot = -1;

		for(int i = 0; i < MAX_DEV; ++i)
		{
			if(devs[i].used && strcmp(devs[i].name, e->d_name) == 0)
			{
				known = 1;
			}
			if(!devs[i].used && slot < 0)
			{
				slot = i;
			}
		}
		if(known || slot < 0 || !hidraw_is_valve(e->d_name))
		{
			continue;
		}
		char p[64];

		snprintf(p, sizeof(p), "/dev/%s", e->d_name);
		int fd = open(p, O_RDWR | O_NONBLOCK);

		if(fd < 0)
		{
			continue;
		}
		devs[slot].used = 1;
		devs[slot].fd = fd;
		devs[slot].feature = 1;
		strcpy(devs[slot].name, e->d_name);
	}
	closedir(d);
}

static void *hid_thread(void *arg)
{
	(void)arg;
	uint8_t cmd[63], buf[128];
	double last_scan = 0, last_hb = 0;

	hb_command(cmd);
	while(!quit)
	{
		double now = now_s();

		if(now - last_scan >= 2.0)
		{
			last_scan = now;
			hid_scan();
		}
		if(now - last_hb >= 1.0)
		{
			last_hb = now;
			for(int i = 0; i < MAX_DEV; ++i)
			{
				if(devs[i].used && devs[i].feature && pad_dev[i] && now - pad_rx[i] < 0.5)
				{
					uint8_t f[64];

					f[0] = 1;
					memcpy(&f[1], cmd, 63);
					if(ioctl(devs[i].fd, HIDIOCSFEATURE(sizeof(f)), f) >= 0)
					{
						hb_ok++;
					}
					else
					{
						hb_fail++;
						devs[i].feature = 0; /* an interface without the settings report */
					}
				}
			}
		}
		struct pollfd pf[MAX_DEV];
		int idx[MAX_DEV], n = 0;

		for(int i = 0; i < MAX_DEV; ++i)
		{
			if(devs[i].used)
			{
				pf[n].fd = devs[i].fd;
				pf[n].events = POLLIN;
				idx[n++] = i;
			}
		}
		if(n == 0)
		{
			usleep(100000);
			continue;
		}
		if(poll(pf, n, 50) <= 0)
		{
			continue;
		}
		for(int k = 0; k < n; ++k)
		{
			if(pf[k].revents & (POLLERR | POLLHUP | POLLNVAL))
			{
				int i = idx[k];

				close(devs[i].fd);
				devs[i].used = 0;
				pad_dev[i] = 0;
				if(active_dev == i)
				{
					active_dev = -1;
					on_stop();
				}
				continue;
			}
			if(pf[k].revents & POLLIN)
			{
				ssize_t got;

				while((got = read(pf[k].fd, buf, sizeof(buf))) > 0)
				{
					hid_report(idx[k], buf, (int)got);
				}
			}
		}
	}
	return NULL;
}

static void hid_start(void)
{
	pthread_t t;
	struct sched_param sp = { .sched_priority = 11 };

	pthread_create(&t, NULL, hid_thread, NULL);
	pthread_setschedparam(t, SCHED_FIFO, &sp); /* only if allowed */
}
#endif

#ifdef _WIN32
static void hid_dump(void)
{
	for(int i = 0; i < MAX_DEV; ++i)
	{
		if(devs[i].used)
		{
			printf("dv %d rd%d dead%d stale%d in%d fe%d/%d base%d rx%ld pad%ld mk%ld id%02x len%d az%04x hb%ld %s\n", i,
			       devs[i].th != NULL, devs[i].dead, devs[i].stale, devs[i].in_len, devs[i].feat_len,
			       devs[i].fe != INVALID_HANDLE_VALUE, devs[i].base_len, dv_rx[i], dv_pad[i], dv_mk[i],
			       dv_id[i] & 0xff, dv_len[i], dv_az[i] & 0xffff, dv_hb[i], devs[i].path);
			printf("dv %d how%d raw", i, dv_hb_how[i]);
			for(int k = 0; k < dv_raw_n[i]; ++k)
			{
				printf(" %02x", dv_raw[i][k]);
			}
			printf("\n");
		}
		dv_rx[i] = dv_pad[i] = dv_mk[i] = 0;
		dv_hb[i] = 0;
	}
}
#else
static void hid_dump(void)
{
	for(int i = 0; i < MAX_DEV; ++i)
	{
		if(devs[i].used)
		{
			printf("dv %d rx%ld pad%ld mk%ld id%02x len%d az%04x %s\n", i, dv_rx[i], dv_pad[i], dv_mk[i], dv_id[i] & 0xff,
			       dv_len[i], dv_az[i] & 0xffff, devs[i].name);
		}
		dv_rx[i] = dv_pad[i] = dv_mk[i] = 0;
	}
}
#endif

static void hid_summary(int *open_n, int *pad_n, int *act, long *marked)
{
	double t = now_s();

	*open_n = *pad_n = 0;
	for(int i = 0; i < MAX_DEV; ++i)
	{
		if(devs[i].used)
		{
			(*open_n)++;
		}
		if(pad_dev[i] && t - pad_rx[i] < 0.5)
		{
			(*pad_n)++;
		}
	}
	*act = active_dev;
	*marked = hid_marked_all;
	hid_marked_all = 0;
}

int main(void)
{
	char line[128];

#ifdef _WIN32
	QueryPerformanceFrequency(&qpf);
	InitializeCriticalSection(&lk);
	timeBeginPeriod(1);
	SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
	if(out_init() != 0)
	{
#ifdef _WIN32
		printf("err cannot start the mouse output\n");
#else
		printf("err /dev/uinput: %s (the udev rule from the installer gives access)\n", strerror(errno));
#endif
		fflush(stdout);
		return 1;
	}
#ifdef _WIN32
	HANDLE th = CreateThread(NULL, 0, out_thread, NULL, 0, NULL);
	(void)th;
#else
	pthread_t th;
	pthread_create(&th, NULL, out_thread, NULL);
	{
		struct sched_param sp = { .sched_priority = 10 };
		pthread_setschedparam(th, SCHED_FIFO, &sp); /* only if allowed; fine without */
	}
#endif
#ifndef DENSIFY_TEST
	hid_start();
#endif
	printf("ok %s\n", backend);
	fflush(stdout);
	while(fgets(line, sizeof(line), stdin))
	{
		int a, b;

		unsigned long ts;
		int n;

		if(line[0] == 'S' && (n = sscanf(line + 1, "%d %d %lu", &a, &b, &ts)) >= 2)
		{
			on_sample(a, b, n == 3, n == 3 ? (uint32_t)ts : 0U);
		}
		else if(line[0] == 'R' && sscanf(line + 1, "%d", &a) == 1)
		{
			rate_hz = a < 100 ? 100 : a > 8000 ? 8000 : a;
		}
		else if(line[0] == 'X')
		{
			on_stop();
		}
		else if(line[0] == 'Q')
		{
			break;
		}
	}
	on_stop();
	quit = 1;
#ifdef _WIN32
	Sleep(20);
	timeEndPeriod(1);
#else
	pthread_join(th, NULL);
#ifdef DENSIFY_TEST
	fprintf(stderr, "sum %ld %ld moves %ld\n", sum_x, sum_y, moves_x);
#else
	if(ufd >= 0)
	{
		ioctl(ufd, UI_DEV_DESTROY);
		close(ufd);
	}
#endif
#endif
	return 0;
}
