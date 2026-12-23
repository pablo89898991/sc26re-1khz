/* SPDX-License-Identifier: AGPL-3.0-or-later */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <hal/nrf_power.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>

#include "analog.h"
#include "battery.h"
#include "charge_mode.h"
#include "remap.h"
#include "controller.h"
#include "power.h"
#include "puck_interface.h"
#include "rgbw_led.h"
#include "sc26re_cfg.h"
#include "watchdog.h"

LOG_MODULE_REGISTER(charge_mode);

#define CHARGE_MODE_BOOT_WAIT_MS 1500
#define CHARGE_MODE_CHECK_MS 20
#define CHARGE_MODE_LED_STEP_MS 50
/* Valve's 6A4D85E3 puck-off state debounces contact loss for 10 seconds. */
#define CHARGE_MODE_CONTACT_LOST_MS 10000
#define CHARGE_MODE_CONTACT_RESAMPLE_MS 500
#define CHARGE_MODE_STEAM_HOLD_MS 250
#define CHARGE_MODE_FULL_LED_MS 10000

static const struct rgbw_color led_off = { 0, 0, 0, 0 };
static const struct rgbw_color led_dim_amber = { 4, 5, 0, 0 };
static const struct rgbw_color led_peak_amber = { 26, 20, 0, 0 };
static bool charge_contact_latched;
static int64_t charge_contact_last_seen_ms;
static int64_t puck_pilot_last_sample_ms;
/* dock_charge 1: this charge-only mode ignores a USB port that answers like a PC (a charging hub's
 * chip does); only the Steam button or taking the controller off ends it */
static bool dock_hold;

static bool steam_pressed(void)
{
	return (hardware_read_buttons() & BIT(CONTROLLER_BUTTON_STEAM)) != 0U;
}

static bool steam_power_requested(void)
{
	int64_t start;

	if(!steam_pressed())
	{
		return false;
	}

	start = k_uptime_get();
	while(k_uptime_get() - start < CHARGE_MODE_STEAM_HOLD_MS)
	{
		k_msleep(CHARGE_MODE_CHECK_MS);
		watchdog_feed();
		if(!steam_pressed())
		{
			return false;
		}
	}

	return true;
}

static bool puck_pilot_present(void)
{
	bool present;
	int err;

	if(!IS_ENABLED(CONFIG_IBEX_ANALOG_INPUTS))
	{
		return false;
	}

	err = analog_puck_pilot_present(&present);
	if(err)
	{
		LOG_DBG("puck pilot sample failed: %d", err);
		return false;
	}

	return present;
}

static bool puck_contact_present(void)
{
	return puck_interface_active() || puck_pilot_present();
}

static void charge_mode_note_contact(void)
{
	charge_contact_latched = true;
	charge_contact_last_seen_ms = k_uptime_get();
}

static bool charge_mode_live_contact_present(void)
{
	int64_t now;

	if(transport_usb_attached() || puck_interface_active())
	{
		return true;
	}

	now = k_uptime_get();
	if(now - puck_pilot_last_sample_ms < CHARGE_MODE_CONTACT_RESAMPLE_MS)
	{
		return false;
	}

	puck_pilot_last_sample_ms = now;
	return puck_contact_present();
}

static bool charge_mode_contact_present(void)
{
	if(charge_mode_live_contact_present())
	{
		charge_mode_note_contact();
		return true;
	}

	return charge_contact_latched &&
	       k_uptime_get() - charge_contact_last_seen_ms < CHARGE_MODE_CONTACT_LOST_MS;
}

static bool charge_full(void)
{
	struct controller_battery_report report;

	if(battery_get_status(&report))
	{
		return false;
	}

	return report.charge_complete;
}

static enum charge_mode_result charge_mode_check_exit(void)
{
	if(!charge_mode_contact_present())
	{
		LOG_INF("charger removed, powering off");
		power_off_quiet();
	}
	if(transport_usb_configured() && !dock_hold)
	{
		LOG_INF("USB configured, leaving charge-only mode");
		return CHARGE_MODE_USB_CONFIGURED;
	}
	if(steam_power_requested())
	{
		LOG_INF("Steam pressed, leaving charge-only mode");
		return CHARGE_MODE_POWER_ON_RADIO;
	}

	return CHARGE_MODE_SKIPPED;
}

static uint8_t lerp8(uint8_t from, uint8_t to, uint32_t num, uint32_t denom)
{
	uint32_t value;

	if(denom == 0U || num >= denom)
	{
		return to;
	}

	value = (uint32_t)from * (denom - num) + (uint32_t)to * num;
	return (uint8_t)(value / denom);
}

static void charge_led_set(const struct rgbw_color color)
{
#if CONFIG_IBEX_RGBW_LED
	rgbw_led_set(color);
#else
	ARG_UNUSED(color);
#endif
}

static enum charge_mode_result charge_mode_delay(uint32_t duration_ms)
{
	for(uint32_t elapsed = 0; elapsed < duration_ms; elapsed += CHARGE_MODE_CHECK_MS)
	{
		enum charge_mode_result result = charge_mode_check_exit();

		if(result != CHARGE_MODE_SKIPPED)
		{
			return result;
		}

		k_msleep(MIN(CHARGE_MODE_CHECK_MS, duration_ms - elapsed));
		watchdog_feed();
	}

	return CHARGE_MODE_SKIPPED;
}

static enum charge_mode_result charge_led_fade(const struct rgbw_color from,
                                               const struct rgbw_color to, uint32_t duration_ms)
{
	for(uint32_t elapsed = 0; elapsed <= duration_ms; elapsed += CHARGE_MODE_LED_STEP_MS)
	{
		struct rgbw_color color = {
			.r = lerp8(from.r, to.r, elapsed, duration_ms),
			.g = lerp8(from.g, to.g, elapsed, duration_ms),
			.b = lerp8(from.b, to.b, elapsed, duration_ms),
			.w = lerp8(from.w, to.w, elapsed, duration_ms),
		};
		enum charge_mode_result result;

		charge_led_set(color);
		result = charge_mode_delay(MIN(CHARGE_MODE_LED_STEP_MS, duration_ms - elapsed));
		if(result != CHARGE_MODE_SKIPPED)
		{
			return result;
		}
	}

	return CHARGE_MODE_SKIPPED;
}

static enum charge_mode_result charge_led_breathe_once(void)
{
#define DO_STEP(x) do { result = x; if(result != CHARGE_MODE_SKIPPED) { return result; } } while(0)
	enum charge_mode_result result;

	DO_STEP(charge_led_fade(led_off, led_dim_amber, 200));
	DO_STEP(charge_led_fade(led_dim_amber, led_peak_amber, 1600));
	DO_STEP(charge_led_fade(led_peak_amber, led_dim_amber, 1600));
	return charge_led_fade(led_dim_amber, led_off, 200);
#undef DO_STEP
}

static enum charge_mode_result wait_for_usb_or_steam(void)
{
	int64_t deadline = k_uptime_get() + CHARGE_MODE_BOOT_WAIT_MS;

	while(k_uptime_get() < deadline)
	{
		if(!transport_usb_attached())
		{
			return CHARGE_MODE_SKIPPED;
		}
		if(transport_usb_configured())
		{
			return CHARGE_MODE_USB_CONFIGURED;
		}
		k_msleep(CHARGE_MODE_CHECK_MS);
		watchdog_feed();
	}

	return steam_power_requested() ? CHARGE_MODE_POWER_ON_RADIO : CHARGE_MODE_SKIPPED;
}

/* why the last start went the way it did (sc26re/dock, diagnosis): 1 continue-wireless flag,
 * 2 no USB / Puck contact, 3 USB path, 4 Steam held, 5 left charge-only mode */
static uint8_t cm_why, cm_result;

static enum charge_mode_result cm_note(uint8_t why, enum charge_mode_result r)
{
	cm_why = why;
	cm_result = (uint8_t)r;
	return r;
}

/* diagnosis (v51.5 test 3): what the controller sees in its first seconds, every 200 ms, one
 * nibble each: b0 VBUS, b1 Puck UART bytes, b2 a valid Puck frame within 1 s, b3 charger power */
#define BOOT_TRACE_STEP_MS 200
#define BOOT_TRACE_SAMPLES 80
static uint8_t boot_trace[BOOT_TRACE_SAMPLES / 2];
static uint8_t boot_steam_decision;
static uint8_t boot_trace_n, boot_trace_decision_at, boot_steam_init, boot_steam_init_at;

void charge_mode_note_boot_buttons(void)
{
	boot_steam_init = steam_pressed() ? 1U : 0U;
	boot_steam_init_at = (uint8_t)MIN(k_uptime_get() / 10, 255);
}

static void boot_trace_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(boot_trace_work, boot_trace_fn);

static void boot_trace_fn(struct k_work *work)
{
	struct controller_battery_report b;
	uint8_t v = 0;

	ARG_UNUSED(work);
	if(boot_trace_n >= BOOT_TRACE_SAMPLES)
	{
		return;
	}
	v |= transport_usb_attached() ? 1U : 0U;
	v |= puck_interface_active() ? 2U : 0U;
	v |= puck_interface_frame_within(1000) ? 4U : 0U;
	v |= battery_get_status(&b) == 0 && b.charger_type != 0U ? 8U : 0U;
	boot_trace[boot_trace_n / 2] |= (uint8_t)(v << ((boot_trace_n & 1U) * 4U));
	boot_trace_n++;
	k_work_reschedule(&boot_trace_work, K_MSEC(BOOT_TRACE_STEP_MS));
}

size_t charge_mode_boot_trace(uint8_t *out, size_t cap)
{
	size_t n = MIN(cap, sizeof(boot_trace) + 5U);

	if(n < 5U)
	{
		return 0;
	}
	out[0] = boot_trace_n;
	out[1] = boot_trace_decision_at;
	out[2] = boot_steam_init;
	out[3] = boot_steam_init_at;
	out[4] = boot_steam_decision;
	memcpy(&out[5], boot_trace, n - 5U);
	if(cap >= n + 9U)
	{
		uint32_t l[2];

		power_boot_gpio_latches(l);
		out[n] = power_boot_steam_raw() ? 1U : 0U;
		sys_put_le32(l[0], &out[n + 1U]);
		sys_put_le32(l[1], &out[n + 5U]);
		n += 9U;
	}
	return n;
}

/* v51.5: a start with no USB and no Puck yet may still be the Puck waking an "off" controller.
 * If the Puck's frames arrive within the first seconds and nobody has touched the controller,
 * restart straight into charge-only mode. Any input (Steam included) keeps it running. */
#define BOOT_DOCK_WINDOW_MS 25000
static bool boot_dock_armed;
/* a USB supply counts as a charger after this long without a Puck frame. The Puck switches its power
 * on just before its first frame: restarting at once (v51.23) left that frame unanswered, the Puck
 * cut the power, the controller switched off and the Puck woke it again, every ~23 s */
#define BOOT_DOCK_USB_MS 3000
static int64_t boot_dock_usb_since;
static bool boot_dock_usb; /* dock_charge: a USB supply that shows up in that window counts too */

/* dock_charge: did a charger start this "off" controller? Not after a restart (flashing, a radio
 * switch, a crash: it was running) and not when Steam was the one that woke it */
static bool woken_by_charger(void)
{
	const uint32_t not_charger = POWER_RESETREAS_SREQ_Msk | POWER_RESETREAS_DOG_Msk |
	                             POWER_RESETREAS_LOCKUP_Msk | POWER_RESETREAS_OFF_Msk;

	return (power_boot_reset_reason() & not_charger) == 0U && !power_boot_steam_raw();
}

void charge_mode_boot_poll(bool activity)
{
	if(!boot_dock_armed)
	{
		return;
	}
	if(!transport_usb_attached() || puck_interface_frame_within(1000))
	{
		boot_dock_usb_since = 0;
	}
	else if(boot_dock_usb && !activity && k_uptime_get() <= BOOT_DOCK_WINDOW_MS)
	{
		if(boot_dock_usb_since == 0)
		{
			boot_dock_usb_since = k_uptime_get();
		}
		if(k_uptime_get() - boot_dock_usb_since < BOOT_DOCK_USB_MS)
		{
			return;
		}
		LOG_WRN("woken by a USB charger, untouched: restarting into charge-only mode");
		power_mark_charge_only();
		sys_reboot(SYS_REBOOT_COLD);
	}
	if(activity || k_uptime_get() > BOOT_DOCK_WINDOW_MS || transport_usb_configured())
	{
		boot_dock_armed = false;
		return;
	}
	if(puck_interface_frame_within(1000))
	{
		LOG_WRN("woken on the Puck, untouched: restarting into charge-only mode");
		power_mark_charge_only();
		sys_reboot(SYS_REBOOT_COLD);
	}
}

enum charge_mode_result charge_mode_run_if_needed(void)
{
	if(boot_trace_n == 0U)
	{
		boot_trace_fn(NULL); /* sample 0: the decision's own view */
	}
	boot_trace_decision_at = (uint8_t)MIN(k_uptime_get() / 10, 255); /* x10 ms */
	boot_steam_decision = steam_pressed() ? 1U : 0U;

	int64_t charge_complete_since_ms = 0;
	enum charge_mode_result result;
	bool charge_complete = false;
	bool puck_contact;
	bool usb_attached;

	bool forced = power_take_charge_only();
	bool dock_only = sc26re_cfg_get(SC26RE_CFG_DOCK_CHARGE) == 1 && (forced || woken_by_charger());

	usb_attached = transport_usb_attached();
	puck_contact = puck_contact_present();
	if(power_take_continue_wireless() && (usb_attached || puck_contact) &&
	   !transport_usb_configured())
	{
		LOG_INF("Continue wireless operation (%s)", usb_attached ? "USB" : "PUCK");
		return cm_note(1, CHARGE_MODE_POWER_ON_RADIO);
	}
	if(!usb_attached && !puck_contact && !forced)
	{
		/* an "off" controller is woken by the charger chip, from the Steam button or from
		 * the Puck's first power pulse, and both look the same here; the Puck then stays
		 * silent for ~11 s (measured). Watch the first seconds: see charge_mode_boot_poll */
		boot_dock_armed = true;
		boot_dock_usb = dock_only;
		return cm_note(2, CHARGE_MODE_SKIPPED);
	}
	charge_mode_note_contact();
	dock_hold = dock_only;

	if(usb_attached && !puck_contact && !forced && !dock_only)
	{
		result = wait_for_usb_or_steam();
		if(result != CHARGE_MODE_SKIPPED)
		{
			return cm_note(3, result);
		}
		if(!transport_usb_attached() || transport_usb_configured())
		{
			return cm_note(3, transport_usb_configured() ? CHARGE_MODE_USB_CONFIGURED : CHARGE_MODE_SKIPPED);
		}
	}
	else if(steam_power_requested())
	{
		return cm_note(4, CHARGE_MODE_POWER_ON_RADIO);
	}

	LOG_INF("%s; entering charge-only mode",
	        usb_attached ? "USB VBUS did not enumerate" : "puck contact detected");

	for(;;)
	{
		if(!charge_complete && charge_full())
		{
			charge_complete = true;
			charge_complete_since_ms = k_uptime_get();
		}

		if(charge_complete)
		{
			struct rgbw_color color = led_off;

			if(k_uptime_get() - charge_complete_since_ms < CHARGE_MODE_FULL_LED_MS)
			{
				color = led_peak_amber;
			}

			charge_led_set(color);
			result = charge_mode_delay(250);
		}
		else
		{
			result = charge_led_breathe_once();
		}

		if(result != CHARGE_MODE_SKIPPED)
		{
			charge_led_set(led_off);
			return cm_note(5, result);
		}
	}
}

#if CONFIG_IBEX_DOCK_CHARGE_LED
/*
 * Running controller placed on the Puck: show the same amber "breathing" charge animation
 * the charge-only mode uses (OFW-style), steady amber for 10 s once full, then the normal LED.
 * Lifting the controller restores whatever the LED showed before.
 */
#define DOCK_LED_STEP_MS 20
#define DOCK_LED_LOST_MS 2000
#define DOCK_LED_PERIOD_MS 3600U

/* v51.4 test 25: amber between half and full charge-light level, never off (the old fade to
 * off every 3.6 s read as a blink), the red / green ratio kept so the trough isn't green */
static const struct rgbw_color dock_led_low = { 13, 10, 0, 0 };

static struct rgbw_color dock_led_breathe(uint32_t t)
{
	t %= DOCK_LED_PERIOD_MS;
	if(t < DOCK_LED_PERIOD_MS / 2U)
	{
		return (struct rgbw_color){ lerp8(dock_led_low.r, led_peak_amber.r, t, DOCK_LED_PERIOD_MS / 2U),
		                            lerp8(dock_led_low.g, led_peak_amber.g, t, DOCK_LED_PERIOD_MS / 2U),
		                            0, 0 };
	}
	t -= DOCK_LED_PERIOD_MS / 2U;
	return (struct rgbw_color){ lerp8(led_peak_amber.r, dock_led_low.r, t, DOCK_LED_PERIOD_MS / 2U),
	                            lerp8(led_peak_amber.g, dock_led_low.g, t, DOCK_LED_PERIOD_MS / 2U), 0, 0 };
}

static bool dock_led_docked;
static struct rgbw_color dock_led_saved; /* the colour under the charge light */

struct rgbw_color charge_mode_led_base_get(void)
{
	return dock_led_docked ? dock_led_saved : rgbw_led_get();
}

void charge_mode_led_base_set(struct rgbw_color c)
{
	if(dock_led_docked)
	{
		dock_led_saved = c; /* the charge light stays, this shows once lifted (or after full) */
	}
	else
	{
		rgbw_led_set(c);
	}
}

/* sc26re/dock (v51.4 test 15): on the Puck for the LED, Puck link frames, pilot contact */
void charge_mode_dock_debug(uint8_t out[5])
{
	out[3] = cm_why;
	out[4] = cm_result;
	out[0] = dock_led_docked ? 1U : 0U;
	out[1] = puck_interface_active() ? 1U : 0U;
	out[2] = puck_pilot_present() ? 1U : 0U;
}

bool charge_mode_dock_led_active(void)
{
	return dock_led_docked;
}

void charge_mode_dock_led_poll(void)
{
	static int64_t last_step, last_sample, last_seen, docked_since, full_since;
	bool docked = dock_led_docked;
	int64_t now = k_uptime_get();

	if(now - last_step < DOCK_LED_STEP_MS)
	{
		return;
	}
	last_step = now;

	/* v51.4 test 24: only valid Puck frames (or the pilot) count; off the Puck stray bytes on the
	 * open contacts kept the link "up" and the charge light on (measured) */
	if(now - last_sample >= CHARGE_MODE_CONTACT_RESAMPLE_MS ||
	   puck_interface_frame_within(DOCK_LED_LOST_MS))
	{
		last_sample = now;
		if(puck_interface_frame_within(DOCK_LED_LOST_MS) || puck_pilot_present())
		{
			last_seen = now;
		}
	}

	bool contact = last_seen != 0 && now - last_seen < DOCK_LED_LOST_MS;

	/* v51.4 test 22: the Puck's link starts talking only 10-15 s after the controller lands
	 * (measured), its power reaches the charger at once: power in without a USB host also
	 * means "on the Puck" (a wall charger on the cable shows the charge light too) */
	if(!contact && !transport_usb_configured())
	{
		struct controller_battery_report b;

		contact = battery_get_status(&b) == 0 && b.charger_type != 0U;
	}

	if(contact && !docked)
	{
		docked = dock_led_docked = true;
		docked_since = now;
		full_since = 0;
		dock_led_saved = rgbw_led_get();
		LOG_INF("on the Puck: charge LED");
	}
	else if(!contact && docked)
	{
		docked = dock_led_docked = false;
		rgbw_led_set(dock_led_saved);
		/* the remapper's profile colour wins over the snapshot (Steam or a profile switch may
		 * have changed the LED while it lay on the Puck) */
		remap_led_refresh();
		LOG_INF("off the Puck: LED restored");
		return;
	}
	if(!docked)
	{
		return;
	}

	if(charge_full())
	{
		if(full_since == 0)
		{
			full_since = now;
		}
		if(now - full_since < CHARGE_MODE_FULL_LED_MS)
		{
			rgbw_led_set_unscaled(led_peak_amber);
		}
		else
		{
			rgbw_led_set(dock_led_saved);
			remap_led_refresh();
		}
		return;
	}
	full_since = 0;
	rgbw_led_set_unscaled(dock_led_breathe((uint32_t)(now - docked_since)));
}
#else
void charge_mode_dock_led_poll(void)
{
}

bool charge_mode_dock_led_active(void)
{
	return false;
}

struct rgbw_color charge_mode_led_base_get(void)
{
	return rgbw_led_get();
}

void charge_mode_led_base_set(struct rgbw_color c)
{
	rgbw_led_set(c);
}
#endif
