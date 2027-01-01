/* Steam's haptics while a trigger is pulled: only haptics that come with a movement of the trigger are
 * its own and go where trig_haptic says. Build and run: see build.yml ("Trigger haptics"). */
#include "config.h"
#define k_uptime_get_32 stub_uptime_get_32
#define k_uptime_get stub_uptime_get
#include "stub.h"
#undef k_uptime_get_32
#undef k_uptime_get
static int64_t now_ms = 1000000;
static inline uint32_t k_uptime_get_32(void) { return (uint32_t)now_ms; }
static inline int64_t k_uptime_get(void) { return now_ms; }
#include "../../../app/src/haptics.c"

int16_t sc26re_cfg_values[SC26RE_CFG_COUNT];
bool sc26re_cfg_initialised = true;
int16_t ibex_setting_values[256];
const int8_t sc26re_cfg_registry_map[256];
static struct haptics_effect last;
static int n_fx, fails;

bool sc26re_cfg_registry_override(uint8_t id, int16_t *v) { (void)id; (void)v; return false; }
int ibex_settings_register_callback(ibex_setting_changed_cb_t cb) { (void)cb; return 0; }
int k_msgq_put(struct k_msgq *q, const void *d, k_timeout_t t) { (void)q; (void)t; last = *(const struct haptics_effect *)d; n_fx++; return 0; }
int k_work_reschedule(struct k_work_delayable *w, k_timeout_t t) { (void)w; (void)t; return 1; }
int16_t sc26re_cfg_get_slow(enum sc26re_cfg_id id) { return sc26re_cfg_values[id]; }
uint8_t valve_settings_haptic_boot_level(void) { return 0; }
bool transport_usb_attached(void) { return true; }
bool valve_settings_active_wireless_transport(uint8_t *t) { (void)t; return false; }

#define PADS (HAPTICS_CHANNEL_LEFT_0 | HAPTICS_CHANNEL_RIGHT_0)
#define GRIPS (HAPTICS_CHANNEL_LEFT_1 | HAPTICS_CHANNEL_RIGHT_1)
static int lt, rt;
static void run(int ms) { while(ms-- > 0) { now_ms++; haptics_trigger_update((int16_t)lt, (int16_t)rt); } }
/* pct of travel, in ms */
static void pull(int *t, int pct, int ms) { int a = *t, b = 32767 * pct / 100; for(int i = 1; i <= ms; i++) { *t = a + (b - a) * i / ms; run(1); } }
static void steam(int side, int type, int db) { uint8_t d[63] = { (uint8_t)side, (uint8_t)type, (uint8_t)(int8_t)db }; n_fx = 0; memset(&last, 0, sizeof(last)); (void)haptics_handle_output_report(ID_OUT_REPORT_HAPTIC_COMMAND, d, sizeof(d)); }
static void expect(const char *what, int ch, int db)
{
	bool ok = n_fx == 1 && last.channels == ch && (db == 99 || last.gain_db == db);
	printf("%s %s: effects %d, channels 0x%x (want 0x%x), %d dB\n", ok ? "ok  " : "FAIL", what, n_fx, last.channels, ch, last.gain_db);
	fails += !ok;
}
int main(void)
{
	enum { L = 0, R = 1 };
	ibex_setting_values[SETTING_HAPTICS_ENABLED] = 1;
	atomic_set(&haptics_ready, 1);
	sc26re_cfg_values[SC26RE_CFG_TRIG_FW_POINT] = 85;
	int padR = haptics_command_channels(R), padL = haptics_command_channels(L);
	printf("sides: 0 -> 0x%x, 1 -> 0x%x\n", padL, padR);
	int *tr = padR == HAPTICS_CHANNEL_RIGHT_0 ? &rt : &lt;
	int grip = padR == HAPTICS_CHANNEL_RIGHT_0 ? HAPTICS_CHANNEL_RIGHT_1 : HAPTICS_CHANNEL_LEFT_1;

	run(500); steam(R, HAPTIC_TYPE_CLICK, 0); expect("no trigger: stick click", padR, 0);
	for(int type = HAPTIC_TYPE_TICK; type <= HAPTIC_TYPE_CLICK; type++)
	{
		const char *n = type == HAPTIC_TYPE_TICK ? "tick" : "click"; char s[80];
		int plain;
		*tr = 0; run(500); steam(R, type, 0); plain = last.gain_db;
		pull(tr, 100, 60); run(20); steam(R, type, 0); snprintf(s, 80, "full pull, Steam's trigger %s", n); expect(s, grip, 99);
		run(400); steam(R, type, 0); snprintf(s, 80, "trigger held full, stick %s", n); expect(s, padR, plain);
		run(5000); steam(R, type, 0); snprintf(s, 80, "trigger held 5 s, stick %s", n); expect(s, padR, plain);
		steam(L, type, 0); snprintf(s, 80, "the other side's %s", n); expect(s, padL, plain);
		pull(tr, 0, 60); run(20); steam(R, type, 0); snprintf(s, 80, "let go, Steam's trigger %s", n); expect(s, grip, 99);
		run(400); steam(R, type, 0); snprintf(s, 80, "after letting go, stick %s", n); expect(s, padR, plain);
	}
	/* a slow pull still counts as moving all the way */
	*tr = 0; run(500); pull(tr, 50, 3000); steam(R, HAPTIC_TYPE_CLICK, 0); expect("slow pull (17 %/s), Steam's trigger click", grip, 99);
	/* held half way by a finger that trembles by 1 % */
	for(int i = 0; i < 1000; i++) { *tr = 16383 + ((i / 20) % 2 ? 160 : -160); run(1); }
	steam(R, HAPTIC_TYPE_CLICK, 0); expect("held half way, trembling finger, stick click", padR, 0);
	/* trig_haptic 1: the trackpads, always */
	sc26re_cfg_values[SC26RE_CFG_TRIG_HAPTIC] = 1; *tr = 0; run(500); pull(tr, 100, 60); steam(R, HAPTIC_TYPE_CLICK, 0); expect("trig_haptic 1, full pull", padR, 0);
	sc26re_cfg_values[SC26RE_CFG_TRIG_HAPTIC] = 0;
	/* the firmware's own full pull haptic: once per pull, on the grip, none while held */
	sc26re_cfg_values[SC26RE_CFG_TRIG_FW_HAPTIC] = 2; *tr = 0; run(500); n_fx = 0; pull(tr, 100, 60); run(3000);
	expect("the firmware's full pull haptic, once", grip, 99);
	steam(R, HAPTIC_TYPE_CLICK, 0); expect("then held: stick click", padR, 0);
	printf("%d failed\n", fails);
	return fails != 0;
}
