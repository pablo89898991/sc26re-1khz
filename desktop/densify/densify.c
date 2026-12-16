/*
 * sc26re-densify: moves the mouse cursor from the controller's gyro mouse at a steady rate of its
 * own (1000 / 2000 / 4000 Hz), filling the time between the controller's reports from the last
 * speed, like Steam Input's gyro_prediction. Started by the SC26RE-1kHz Companion app.
 *
 * stdin, one command per line:
 *   R <hz>        output rate (100..8000)
 *   S <x> <y>     the controller's running totals of gyro mouse counts (int16, wrapping), as a
 *                 report arrived; the time of arrival is taken here
 *   X             the gyro mouse stopped (or the totals are no longer sent): stop, forget the speed
 *   Q             quit (stdin closing quits too)
 * stdout: "ok <backend>" once ready, "err <text>" on failure; "st <reports/s> <moves/s>" every second.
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
static double target[2];      /* unwrapped totals (counts) */
static double vel[2];         /* counts per second, from the last two reports */
static double t_last;         /* arrival of the last report */
static double interval = 0.002; /* last report interval (s) */
static double emitted[2];     /* counts already given to the OS (whole counts) */
static long n_reports, n_moves;

/* ---- output ---- */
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
	double t;

	LOCK();
	if(have)
	{
		t = now_s();
		/* run ahead on the last speed for at most one report interval (8 ms at most) */
		double ahead = t - t_last;
		double cap = interval < 0.008 ? interval : 0.008;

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
			double want = target[i] + vel[i] * ahead;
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
		n_moves++;
	}
}

static void on_sample(int x, int y)
{
	double t = now_s();

	LOCK();
	n_reports++;
	if(!have)
	{
		/* first totals: the start, nothing to move yet */
		have = 1;
		last_raw[0] = (int16_t)x;
		last_raw[1] = (int16_t)y;
		target[0] = emitted[0] = 0;
		target[1] = emitted[1] = 0;
		vel[0] = vel[1] = 0;
		t_last = t;
		UNLOCK();
		return;
	}
	double dt = t - t_last;
	int16_t r[2] = { (int16_t)x, (int16_t)y };

	for(int i = 0; i < 2; ++i)
	{
		int16_t step = (int16_t)(r[i] - last_raw[i]); /* wrap-safe */

		last_raw[i] = r[i];
		target[i] += step;
		/* speed from this report; a long gap (no movement, link busy) means no speed */
		vel[i] = (dt > 0.0001 && dt < 0.02) ? step / dt : 0;
	}
	if(dt > 0.0001 && dt < 0.02)
	{
		interval = dt;
	}
	t_last = t;
	UNLOCK();
}

static void on_stop(void)
{
	LOCK();
	/* finish the sum exactly, then forget */
	int d0 = 0, d1 = 0;

	if(have)
	{
		d0 = (int)floor(target[0] - emitted[0] + 0.5);
		d1 = (int)floor(target[1] - emitted[1] + 0.5);
	}
	have = 0;
	vel[0] = vel[1] = 0;
	UNLOCK();
	if(d0 || d1)
	{
		out_move(d0, d1);
	}
}

/* ---- output thread: a steady rate ---- */
#ifdef _WIN32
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
		next += 1.0 / rate_hz;
		double wait = next - now_s();

		if(wait < -0.01)
		{
			next = now_s(); /* fell far behind (sleep, load): no burst to catch up */
		}
		else if(wait > 0.0003 && tm)
		{
			LARGE_INTEGER due;

			due.QuadPart = -(LONGLONG)((wait - 0.0002) * 1e7); /* 100 ns units, relative */
			SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
			WaitForSingleObject(tm, 20);
		}
		while(now_s() < next)
		{
			YieldProcessor(); /* the last fraction of a ms */
		}
		tick();
		if(now_s() - last_st >= 1.0)
		{
			last_st = now_s();
			printf("st %ld %ld\n", n_reports, n_moves);
			fflush(stdout);
			n_reports = n_moves = 0;
		}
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
		if(now_s() - last_st >= 1.0)
		{
			last_st = now_s();
			printf("st %ld %ld\n", n_reports, n_moves);
			fflush(stdout);
			n_reports = n_moves = 0;
		}
	}
	return NULL;
}
#endif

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
	printf("ok %s\n", backend);
	fflush(stdout);
	while(fgets(line, sizeof(line), stdin))
	{
		int a, b;

		if(line[0] == 'S' && sscanf(line + 1, "%d %d", &a, &b) == 2)
		{
			on_sample(a, b);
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
