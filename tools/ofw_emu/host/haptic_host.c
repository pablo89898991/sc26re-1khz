/* The firmware's haptics (haptics.c and the output driver, as they are) for haptic_test.py. */
#include "config.h"
#include "stub.h"
#include "../../../app/src/haptics.c"


int16_t sc26re_cfg_values[SC26RE_CFG_COUNT];
bool sc26re_cfg_initialised = true;
int16_t ibex_setting_values[256];
const int8_t sc26re_cfg_registry_map[256];
#define settings ibex_setting_values
static struct k_work_delayable *timer;
static k_timeout_t timer_ms;

bool sc26re_cfg_registry_override(uint8_t id, int16_t *v) { (void)id; (void)v; return false; }
int ibex_settings_register_callback(ibex_setting_changed_cb_t cb) { (void)cb; return 0; }
int k_msgq_put(struct k_msgq *q, const void *d, k_timeout_t t)
{
	(void)q; (void)t;
	return haptics_backend_effect(d);
}
int k_work_reschedule(struct k_work_delayable *w, k_timeout_t t) { timer = w; timer_ms = t; return 1; }

void host_driver_reset(void);
void host_reset(int stock)
{
	host_driver_reset();
	memset(settings, 0, sizeof(ibex_setting_values));
	settings[SETTING_HAPTICS_ENABLED] = 1;
	for(size_t i = 0; i < ARRAY_SIZE(haptics_script_states); i++) haptics_script_states[i].active = false;
	sc26re_cfg_values[SC26RE_CFG_HAPTIC_STOCK] = (int16_t)stock;
	atomic_set(&haptics_ready, 1);
	atomic_set(&haptics_script_work_ready, 1);
	timer = NULL;
	both_later_work.work.h = both_later_handler;
	for(size_t i = 0; i < ARRAY_SIZE(haptics_script_states); i++) haptics_script_states[i].work.work.h = haptics_script_work_handler;
}
void host_setting(int id, int v) { settings[id] = (int16_t)v; if(id == SETTING_HAPTIC_MASTER_GAIN_DB) haptics_backend_set_master_gain_db((int16_t)v); }
int host_report(int id, const uint8_t *d, int n) { return haptics_handle_output_report((uint8_t)id, d, (size_t)n); }
/* a trackpad's own ticks and clicks (firmware's keyboard/mouse mode) */
void host_pad(int right, int pressed, int touched, int x, int y) { haptics_touchpad_update(right, pressed, touched, (int16_t)x, (int16_t)y); }
/* script steps: run the pending one, return ms until the next (-1 = none) */
int host_timer(void)
{
	struct k_work_delayable *w = timer;

	if(w == NULL) return -1;
	timer = NULL;
	w->work.h(&w->work);
	return timer ? (int)timer_ms : -1;
}
int host_timer_ms(void) { return timer ? (int)timer_ms : -1; }
/* rest of the firmware, not used by these tests */
int16_t sc26re_cfg_get_slow(enum sc26re_cfg_id id) { return sc26re_cfg_values[id]; }
uint8_t valve_settings_haptic_boot_level(void) { return 0; }
bool transport_usb_attached(void) { return true; }
bool valve_settings_active_wireless_transport(uint8_t *t) { (void)t; return false; }
