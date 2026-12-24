/* Just enough of Zephyr and nrfx to compile the firmware's haptics on a PC (haptic_test.py). The
 * hardware calls do nothing; the queue hands effects straight to the test. */
#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/types.h>
#define ARG_UNUSED(x) (void)(x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_ASSERT(c, ...) _Static_assert(c, "")
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) MIN(MAX(v, lo), hi)
#define DIV_ROUND_UP(n, d) (((n) + (d)-1) / (d))
#define BIT(n) (1UL << (n))
#define CONTAINER_OF(p, t, f) ((t *)((char *)(p)-offsetof(t, f)))
#define __weak __attribute__((weak))
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define __noinit
#define __fallthrough __attribute__((fallthrough))
#define IS_ENABLED(x) 1
typedef long atomic_t;
typedef long atomic_val_t;
#define ATOMIC_INIT(x) (x)
static inline long atomic_get(const atomic_t *a) { return *a; }
static inline long atomic_set(atomic_t *a, long v) { long o = *a; *a = v; return o; }
static inline long atomic_inc(atomic_t *a) { return (*a)++; }
static inline long atomic_dec(atomic_t *a) { return (*a)--; }
static inline long atomic_add(atomic_t *a, long v) { long o = *a; *a += v; return o; }
static inline long atomic_clear(atomic_t *a) { return atomic_set(a, 0); }
static inline bool atomic_cas(atomic_t *a, long o, long n) { if(*a != o) return false; *a = n; return true; }
static inline uint16_t sys_get_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t sys_get_le32(const uint8_t *p) { return sys_get_le16(p) | (uint32_t)sys_get_le16(p + 2) << 16; }
static inline void sys_put_le16(uint16_t v, uint8_t *p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void sys_put_le32(uint32_t v, uint8_t *p) { sys_put_le16((uint16_t)v, p); sys_put_le16((uint16_t)(v >> 16), p + 2); }
#define LOG_MODULE_REGISTER(...) struct log_dummy
#define LOG_MODULE_DECLARE(...) struct log_dummy
#define LOG_INF(...) ((void)0)
#define LOG_DBG(...) ((void)0)
#define LOG_WRN(...) ((void)0)
#define LOG_ERR(...) ((void)0)
#define LOG_HEXDUMP_INF(...) ((void)0)
typedef int64_t k_timeout_t;
#define K_FOREVER (-1)
#define K_NO_WAIT 0
#define K_MSEC(x) (x)
#define SYS_FOREVER_MS (-1)
static inline uint32_t k_uptime_get_32(void) { return 1000000U; }
static inline int64_t k_uptime_get(void) { return 1000000; }
static inline uint32_t sys_rand32_get(void) { return 1; }
struct k_mutex { int x; };
#define K_MUTEX_DEFINE(n) struct k_mutex n
static inline int k_mutex_lock(struct k_mutex *m, k_timeout_t t) { (void)m; (void)t; return 0; }
static inline int k_mutex_unlock(struct k_mutex *m) { (void)m; return 0; }
static inline void k_sched_lock(void) {}
static inline void k_sched_unlock(void) {}
struct k_sem { int x; };
#define K_SEM_DEFINE(n, a, b) struct k_sem n
static inline void k_sem_give(struct k_sem *s) { (void)s; }
static inline int k_sem_take(struct k_sem *s, k_timeout_t t) { (void)s; (void)t; return -EAGAIN; }
static inline void k_sem_reset(struct k_sem *s) { (void)s; }
struct k_msgq { int x; };
#define K_MSGQ_DEFINE(n, sz, cnt, al) struct k_msgq n
int k_msgq_put(struct k_msgq *q, const void *d, k_timeout_t t);
static inline int k_msgq_get(struct k_msgq *q, void *d, k_timeout_t t) { (void)q; (void)d; (void)t; return -EAGAIN; }
struct k_work;
typedef void (*k_work_handler_t)(struct k_work *);
struct k_work { k_work_handler_t h; };
struct k_work_delayable { struct k_work work; };
struct k_work_q { int x; };
#define K_WORK_DEFINE(n, fn) struct k_work n = { fn }
#define K_WORK_DELAYABLE_DEFINE(n, fn) struct k_work_delayable n = { { fn } }
static inline void k_work_init_delayable(struct k_work_delayable *w, k_work_handler_t h) { w->work.h = h; }
static inline int k_work_submit(struct k_work *w) { (void)w; return 0; }
int k_work_reschedule(struct k_work_delayable *w, k_timeout_t t);
static inline int k_work_schedule(struct k_work_delayable *w, k_timeout_t t) { return k_work_reschedule(w, t); }
static inline int k_work_cancel_delayable(struct k_work_delayable *w) { (void)w; return 0; }
struct k_thread { int x; };
typedef struct k_thread *k_tid_t;
#define K_THREAD_STACK_DEFINE(n, s) uint8_t n[s]
#define K_THREAD_STACK_SIZEOF(n) sizeof(n)
#define K_PRIO_PREEMPT(p) (p)
#define K_FP_REGS 0
#define K_THREAD_DEFINE(...)
#define k_thread_create(...) ((k_tid_t)0)
#define k_thread_name_set(...) ((void)0)
#define k_msleep(x) ((void)0)
#define k_sleep(x) ((void)0)
#define k_busy_wait(x) ((void)0)
struct k_mem_slab { int x; };
#define K_MEM_SLAB_DEFINE(n, a, b, c) struct k_mem_slab n
static inline int k_mem_slab_alloc(struct k_mem_slab *s, void **m, k_timeout_t t) { (void)s; (void)m; (void)t; return -ENOMEM; }
static inline void k_mem_slab_free(struct k_mem_slab *s, void *m) { (void)s; (void)m; }
/* devices */
struct device { int x; };
struct gpio_dt_spec { const struct device *port; int pin; };
#define GPIO_DT_SPEC_GET(...) { 0 }
#define GPIO_DT_SPEC_GET_OR(...) { 0 }
#define DT_NODELABEL(x) x
#define DT_GPIO_CTLR(n, p) 0
#define DT_GPIO_PIN(n, p) 0
#define DT_PROP(n, p) DT_PROP_##p
#define DT_PROP_left_channel 0
#define DT_PROP_right_channel 2
#define DT_PROP_port 0
#define DEVICE_DT_GET(x) NULL
#define device_is_ready(x) 1
#define gpio_pin_set_dt(...) 0
#define gpio_pin_configure_dt(...) 0
#define GPIO_OUTPUT_INACTIVE 0
#define NRF_GPIO_PIN_MAP(a, b) 0
#define NRF_PWM_CHANNEL_COUNT 4
typedef struct { uint16_t group_0, group_1; } nrf_pwm_values_grouped_t;
typedef struct { union { const nrf_pwm_values_grouped_t *p_grouped; const uint16_t *p_raw; } values; uint16_t length; uint32_t repeats, end_delay; } nrf_pwm_sequence_t;
typedef struct { int x; } nrfx_pwm_t;
typedef int nrfx_pwm_event_type_t;
typedef int nrfx_pwm_evt_type_t;
typedef struct { uint32_t output_pins[4]; int base_clock, top_value, load_mode, step_mode, irq_priority; } nrfx_pwm_config_t;
#define NRFX_PWM_INSTANCE(x) { 0 }
#define NRFX_PWM_DEFAULT_CONFIG(...) { { 0 } }
#define NRF_PWM_INST_GET(x) 0
#define NRF_PWM_PIN_NOT_CONNECTED 0
#define NRF_PWM_VALUES_LENGTH(x) 0
enum { NRF_PWM_CLK_16MHz, NRF_PWM_LOAD_GROUPED, NRF_PWM_STEP_AUTO, IRQ_PRIO_LOWEST, NRFX_PWM_FLAG_LOOP,
       NRFX_PWM_FLAG_SIGNAL_END_SEQ0, NRFX_PWM_FLAG_SIGNAL_END_SEQ1, NRFX_PWM_FLAG_NO_EVT_FINISHED,
       NRFX_PWM_EVENT_END_SEQ0, NRFX_PWM_EVENT_END_SEQ1, NRFX_PWM_EVENT_STOPPED, NRFX_PWM_EVENT_FINISHED,
       NRFX_PWM_EVT_END_SEQ0, NRFX_PWM_EVT_END_SEQ1, NRFX_PWM_EVT_STOPPED, NRFX_PWM_EVT_FINISHED };
#define IRQ_CONNECT(...) ((void)0)
#define NRFX_IRQ_NUMBER_GET(x) 0
#define nrfx_pwm_init(...) 0
#define nrfx_pwm_init_check(...) true
#define nrfx_pwm_stop(...) true
#define nrfx_pwm_is_stopped(...) true
#define nrfx_pwm_stopped_check(...) true
#define nrfx_pwm_complex_playback(...) 0
#define nrfx_pwm_simple_playback(...) 0
static inline void nrfx_pwm_irq_handler(void) {}
struct i2s_config { int word_size, channels, format, options, frame_clk_freq; struct k_mem_slab *mem_slab; size_t block_size; int timeout; };
enum { I2S_FMT_DATA_FORMAT_I2S, I2S_FMT_DATA_ORDER_MSB, I2S_FMT_CLK_NF_NB, I2S_OPT_BIT_CLK_CONT, I2S_OPT_BIT_CLK_CONTROLLER,
       I2S_OPT_FRAME_CLK_CONTROLLER, I2S_DIR_TX, I2S_TRIGGER_START, I2S_TRIGGER_STOP, I2S_TRIGGER_DROP, I2S_TRIGGER_DRAIN, I2S_TRIGGER_PREPARE };
#define i2s_configure(...) 0
#define i2s_trigger(...) 0
#define i2s_write(...) 0
