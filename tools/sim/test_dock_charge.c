/* v51.23 dock_charge: the real app/src/charge_mode.c, start decisions on chargers, hubs, PCs and the Puck.
 * gcc -Wall -Iinc -I../../app/src -include zephyr/kernel.h -o /tmp/t test_dock_charge.c && /tmp/t */
#include <setjmp.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#ifndef IS_ENABLED
#define IS_ENABLED(x) 0
#endif
#define K_WORK_DELAYABLE_DEFINE(name, fn) int name
#define K_MSEC(x) (x)
#define k_work_reschedule(w, t) ((void)(w))
static int64_t now;
static int32_t k_msleep(int32_t ms) { now += ms; return 0; }
#include "../../app/src/charge_mode.c"

static jmp_buf out;
enum { REBOOT = 100, OFF, STAYS };
/* the world: times in ms, -1 never */
static int64_t frame_at, vbus_at, conf_at, steam_from, steam_to, gone_at;
static bool puck, raw, m_charge, m_cont; static uint32_t why; static int16_t opt;
int64_t k_uptime_get(void) { if(now > 60000) longjmp(out, STAYS); return now; }
uint32_t k_uptime_get_32(void) { return (uint32_t)now; }
static bool in(int64_t from) { return from >= 0 && now >= from; }
bool transport_usb_attached(void) { return in(vbus_at) && !in(gone_at); }
bool transport_usb_configured(void) { return in(conf_at) && !in(gone_at); }
uint32_t hardware_read_buttons(void) { return in(steam_from) && now < steam_to ? BIT(CONTROLLER_BUTTON_STEAM) : 0U; }
bool puck_interface_active(void) { return puck || in(frame_at); }
bool puck_interface_frame_within(uint32_t ms) { (void)ms; return puck || in(frame_at); }
int analog_puck_pilot_present(bool *p) { *p = false; return 0; }
int battery_get_status(struct controller_battery_report *r) { memset(r, 0, sizeof(*r)); return 0; }
bool power_take_charge_only(void) { bool v = m_charge; m_charge = false; return v; }
bool power_take_continue_wireless(void) { bool v = m_cont; m_cont = false; return v; }
void power_mark_charge_only(void) { m_charge = true; }
uint32_t power_boot_reset_reason(void) { return why; }
bool power_boot_steam_raw(void) { return raw; }
void power_boot_gpio_latches(uint32_t l[2]) { l[0] = l[1] = 0; }
void power_off_quiet(void) { longjmp(out, OFF); }
void sys_reboot(int t) { (void)t; longjmp(out, REBOOT); }
void rgbw_led_set(struct rgbw_color c) { (void)c; }
struct rgbw_color rgbw_led_get(void) { return (struct rgbw_color){ 0 }; }
bool sc26re_cfg_initialised = true; int16_t sc26re_cfg_values[SC26RE_CFG_COUNT];
int16_t sc26re_cfg_get_slow(enum sc26re_cfg_id id) { return sc26re_cfg_values[id]; }

static void world(int o) { now = 2000; vbus_at = 0; conf_at = 2300; frame_at = steam_from = steam_to = gone_at = -1; boot_dock_usb_since = 0; puck = raw = m_charge = m_cont = false; why = 0; opt = (int16_t)o;
	charge_contact_latched = false; boot_dock_armed = boot_dock_usb = dock_hold = false; }
static int go(void)
{
	sc26re_cfg_values[SC26RE_CFG_DOCK_CHARGE] = opt;
	int j = setjmp(out);
	return j ? j : (int)charge_mode_run_if_needed();
}
static int poll_10s(void)
{
	int j = setjmp(out);
	if(j) return j;
	for(int i = 0; i < 1800; ++i) { now += 10; charge_mode_boot_poll(false); }
	return 0;
}
static int bad, n;
static void ck(const char *name, int got, int want) { ++n; bad += got != want; printf("%s %s (%d, expected %d)\n", got == want ? "PASS" : "FAIL", name, got, want); }

int main(void)
{
	world(0); ck("0: hub that answers: starts, as before", go(), CHARGE_MODE_USB_CONFIGURED);
	world(1); ck("1: hub that answers: only charges", go(), STAYS);
	world(1); conf_at = 1000; ck("1: hub answered before the decision", go(), STAYS);
	world(1); conf_at = -1; ck("1: plain charger: only charges", go(), STAYS);
	world(0); conf_at = -1; ck("0: plain charger: only charges, as before", go(), STAYS);
	world(1); steam_from = 9000; steam_to = 9600; ck("1: Steam pressed later: starts", go(), CHARGE_MODE_POWER_ON_RADIO);
	world(1); gone_at = 9000; ck("1: taken off: switches off", go(), OFF);
	world(1); raw = true; ck("1: switched on with Steam on a PC cable: starts", go(), CHARGE_MODE_USB_CONFIGURED);
	world(1); why = POWER_RESETREAS_OFF_Msk; ck("1: woken by the Steam pin: starts", go(), CHARGE_MODE_USB_CONFIGURED);
	world(1); why = POWER_RESETREAS_SREQ_Msk; ck("1: restart after flashing: starts", go(), CHARGE_MODE_USB_CONFIGURED);
	world(1); why = POWER_RESETREAS_DOG_Msk; ck("1: restart by the watchdog: starts", go(), CHARGE_MODE_USB_CONFIGURED);
	world(1); why = POWER_RESETREAS_SREQ_Msk; m_cont = true; ck("1: continue wireless: starts", go(), CHARGE_MODE_POWER_ON_RADIO);
	world(1); vbus_at = conf_at = -1; puck = true; ck("1: the Puck: only charges", go(), STAYS);
	/* the USB supply shows up only after the decision */
	world(1); vbus_at = 4000; conf_at = 4000; ck("1: late supply: goes on starting", go(), CHARGE_MODE_SKIPPED);
	ck("1: ... then restarts to charge", poll_10s(), REBOOT); why = POWER_RESETREAS_SREQ_Msk; now = 2000; vbus_at = 0; conf_at = 2300;
	ck("1: ... and only charges", go(), STAYS);
	world(0); vbus_at = 4000; conf_at = 4000; go(); ck("0: late supply: stays on, as before", poll_10s(), 0);
	world(1); raw = true; vbus_at = 4000; conf_at = 4000; go(); ck("1: on with Steam, cable plugged in later: stays on", poll_10s(), 0);
	/* the Puck (v51.24): power first, its first frame a little later. A restart in between leaves the
	 * frame unanswered and the Puck cuts the power: never before a frame, and at the same time as with 0 */
	for(int late = 20; late <= 2500; late += 620)
	{
		int64_t at[2];

		for(int o = 0; o < 2; ++o)
		{
			world(o); vbus_at = 11000; conf_at = -1; frame_at = 11000 + late; go();
			at[o] = poll_10s() == REBOOT ? now : -1;
		}
		ck("Puck: restarts only after its first frame", at[1] >= 11000 + late, 1);
		ck("Puck: as with 0", at[1] == at[0], 1);
	}
	world(1); vbus_at = 11000; conf_at = 11200; go(); ck("1: late hub without frames: restarts", poll_10s(), REBOOT);
	ck("1: ... 3 s after its power", now >= 14000 && now < 14100, 1);
	world(1); vbus_at = 11000; gone_at = 11500; conf_at = -1; go(); ck("1: a short power pulse alone: no restart", poll_10s(), 0);
	printf("\n%d passed, %d failed\n", n - bad, bad);
	return bad != 0;
}
