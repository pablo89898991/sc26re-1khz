/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Hardware test of the remapper (test builds only, CONFIG_IBEX_HWTEST).
 *
 * The test page loads a short script of input frames into RAM and starts it.
 * For the script's length the report loop replaces the controller's own
 * inputs (buttons, triggers, sticks, trackpads; motion zeroed) with the
 * script's, and records every change of the remapper's output (the same
 * values as the page's output monitor) with its time. The page reads the
 * record back and the simulator, built from the same remap.c, plays the same
 * script: any difference is a bug.
 *
 * RAM only, nothing is stored. It uses the remapper's profile staging buffer
 * (free between profile uploads; an upload ends the test). A script runs at
 * most 10 s and stops at once when the physical Steam button is pressed.
 */
#ifndef HWTEST_H_
#define HWTEST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "controller.h"

/* step: u16 ms, u32 buttons, i16 trig[2], i16 sticks[4], pads lx ly lp rx ry rp, gyro[3], accel[3] */
#define HWT_STEP_SIZE 42U
#define HWT_MAX_STEPS 32U
/* entry: u16 ms, mouse buttons, shift groups, kbd[8], Steam pad buttons u32, xbox u32, dx i32, dy i32,
 * wheel i16, Xbox LT RT u8, Xbox sticks i8[4] (/256), absolute cursor x y u16, haptic count, active profile,
 * Steam pad lsx lsy rsx rsy
 * lt rt i16 */
#define HWT_ENTRY_SIZE 54U
#define HWT_MAX_MS 10000U
#define HWT_MOVE_MS 50     /* mouse / wheel movement alone: logged at most this often */

/* report loop: before anything reads the inputs / after the remapper and the Xbox output */
void hwtest_apply(struct controller_report *r, int64_t now_ms);
void hwtest_log(const struct controller_report *r, int64_t now_ms);
bool hwtest_running(void);
/* the pad report shows a pad at rest (not with the firmware test's live flag) */
bool hwtest_pad_quiet(void);

/* feature settings: SET sc26re/hwt, GET sc26re/hwt_st and sc26re/hwt_log */
int hwtest_set(const uint8_t *v, size_t len);
bool hwtest_read(const char *path, uint8_t *buf, size_t capacity, size_t *len);

/* remap.c: its profile staging buffer while no upload uses it (NULL when busy); any upload
 * ends the test */
uint8_t *remap_hwtest_buffer(size_t *size);
void remap_hwtest_release(void);
/* a run ended: the remapper lets go of everything it holds (keys, toggles, mouse) */
void remap_hwtest_ended(void);
void remap_hwtest_started(void);
/* main loop timing (us): hardware_read_report incl. its wait, remap_process, the time since the last pass */
void hwtest_perf(uint32_t read_us, uint32_t remap_us, uint32_t gap_us);
/* report loop by stage (sc26re/perf3, perf3m): the time since the previous mark goes to stage i */
enum
{
	HWT_SEG_TAIL, HWT_SEG_BUTTONS, HWT_SEG_IMU, HWT_SEG_HAPTICS, HWT_SEG_ANALOG, HWT_SEG_OLYMPUS, HWT_SEG_PRE,
	HWT_SEG_REMAP, HWT_SEG_POST, HWT_SEG_RATE, HWT_SEG_SEND, HWT_SEG_LIZARD, HWT_SEG_WAIT, HWT_SEG_N
};
void hwtest_seg(int i);
#ifdef CONFIG_IBEX_HWTEST_PERF
#define HWT_SEG(i) hwtest_seg(i)
#else
#define HWT_SEG(i) ((void)0)
#endif
/* code sections timed with the cycle counter (sc26re/hwacc/<page>, hwtest builds) */
enum
{
	HWT_ACC_ESB_SEND, HWT_ACC_ESB_QUEUE, HWT_ACC_RADIO_ISR, HWT_ACC_IMU_PRE, HWT_ACC_IMU_READ, HWT_ACC_IMU_PROC,
	HWT_ACC_IMU_GM, HWT_ACC_IMU_OUT, HWT_ACC_TP_DECODE, HWT_ACC_TP_REST, HWT_ACC_ANALOG, HWT_ACC_BUTTONS,
	HWT_ACC_LIZARD, HWT_ACC_REMAP, HWT_ACC_ADC, HWT_ACC_N
};
void hwtest_acc(int slot, uint32_t cycles);
#ifdef CONFIG_IBEX_HWTEST_PERF
#define HWT_T(v) uint32_t v = hwtest_dwt()
#define HWT_ACC(slot, v) hwtest_acc(slot, hwtest_dwt() - (v))
#define HWT_ACC_NEXT(slot, v) do { uint32_t hwt_now_ = hwtest_dwt(); hwtest_acc(slot, hwt_now_ - (v)); (v) = hwt_now_; } while(0)
#else
#define HWT_T(v) ((void)0)
#define HWT_ACC(slot, v) ((void)0)
#define HWT_ACC_NEXT(slot, v) ((void)0)
#endif
/* a trackpad frame: DWT cycles in the I2C read and in its processing (sc26re/tptime) */
void hwtest_tp(uint32_t read_cyc, uint32_t proc_cyc);
/* threads whose CPU time sc26re/tusage/<n> reports (hwtest builds with CONFIG_THREAD_RUNTIME_STATS) */
struct k_thread;
void hwtest_thread(const char *name, struct k_thread *t);
#ifdef CONFIG_IBEX_HWTEST_PERF
#define HWT_THREAD(name, t) hwtest_thread(name, t)
#else
#define HWT_THREAD(name, t) ((void)0)
#endif
uint32_t hwtest_dwt(void);

void hwtest_buffer_lost(void);

#endif
