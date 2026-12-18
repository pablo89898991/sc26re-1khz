/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "analog.h"
#include "hwtest.h"
#include "calibration.h"
#include "controller.h"
#include <hal/nrf_power.h>
#include "haptics.h"
#include "imu.h"
#include "olympus.h"
#include "rgbw_led.h"

LOG_MODULE_REGISTER(hardware);

#define HARDWARE_REPORT_POLL_MS 4

struct hardware_button
{
	struct gpio_dt_spec gpio;
	uint32_t report_mask;
};

#define BUTTON_ENTRY(alias, name) \
	{ .gpio = GPIO_DT_SPEC_GET(DT_ALIAS(alias), gpios), \
	  .report_mask = BIT(CONTROLLER_BUTTON_##name) }

static const struct hardware_button buttons[] = {
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_a), okay)
	BUTTON_ENTRY(button_a, A),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_b), okay)
	BUTTON_ENTRY(button_b, B),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_x), okay)
	BUTTON_ENTRY(button_x, X),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_y), okay)
	BUTTON_ENTRY(button_y, Y),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_qam), okay)
	BUTTON_ENTRY(button_qam, QAM),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_right_stick), okay)
	BUTTON_ENTRY(button_right_stick, RIGHT_STICK),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_view), okay)
	/* the board's "button-view" alias is the right button (Menu, three lines): bit 6 */
	BUTTON_ENTRY(button_view, MENU),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_right_paddle1), okay)
	BUTTON_ENTRY(button_right_paddle1, RIGHT_PADDLE1),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_right_paddle2), okay)
	BUTTON_ENTRY(button_right_paddle2, RIGHT_PADDLE2),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_right_shoulder), okay)
	BUTTON_ENTRY(button_right_shoulder, RIGHT_SHOULDER),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_dpad_down), okay)
	BUTTON_ENTRY(button_dpad_down, DPAD_DOWN),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_dpad_right), okay)
	BUTTON_ENTRY(button_dpad_right, DPAD_RIGHT),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_dpad_left), okay)
	BUTTON_ENTRY(button_dpad_left, DPAD_LEFT),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_dpad_up), okay)
	BUTTON_ENTRY(button_dpad_up, DPAD_UP),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_menu), okay)
	/* "button-menu" is the left button (View, two squares): bit 14 */
	BUTTON_ENTRY(button_menu, VIEW),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_left_stick), okay)
	BUTTON_ENTRY(button_left_stick, LEFT_STICK),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_steam), okay)
	BUTTON_ENTRY(button_steam, STEAM),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_left_paddle1), okay)
	BUTTON_ENTRY(button_left_paddle1, LEFT_PADDLE1),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_left_paddle2), okay)
	BUTTON_ENTRY(button_left_paddle2, LEFT_PADDLE2),
#endif
#if DT_NODE_HAS_STATUS(DT_ALIAS(button_left_shoulder), okay)
	BUTTON_ENTRY(button_left_shoulder, LEFT_SHOULDER),
#endif
};
static struct gpio_callback button_callbacks[ARRAY_SIZE(buttons)];
K_SEM_DEFINE(input_changed, 0, 1);
static uint8_t imu_scan_error_logs;

static void button_changed(const struct device *port, struct gpio_callback *callback,
                           gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(callback);
	ARG_UNUSED(pins);
	hardware_signal_input_changed();
}

/*
 * Per-button debounce, as in OFW 6ACFF323 (its "buttons" driver: a change is
 * taken immediately, then the pin is frozen for 16 ms). Without it, contact
 * bounce on release shows up as repeated presses — the "B button repeated
 * press" fix — and the 1 kHz scan here makes bounce far more visible than the
 * stock 250 Hz loop did.
 */
uint32_t hardware_read_buttons(void)
{
	static uint32_t stable;
	static int64_t locked_until[ARRAY_SIZE(buttons)];
	int64_t now = k_uptime_get();
	uint32_t pressed = stable;

	/* each GPIO port read once a pass (logical values, like gpio_pin_get_dt): reading every
	 * button on its own took the GreenPAK expander's lock 15 times a pass (v51.22) */
	const struct device *port_dev[3] = { NULL, NULL, NULL };
	gpio_port_value_t port_val[3] = { 0, 0, 0 };
	bool port_ok[3] = { false, false, false };

	for(size_t i = 0; i < ARRAY_SIZE(buttons); ++i)
	{
		uint32_t mask = buttons[i].report_mask;
		const struct device *dev = buttons[i].gpio.port;
		size_t p = 0;

		while(p < ARRAY_SIZE(port_dev) && port_dev[p] != NULL && port_dev[p] != dev)
		{
			p++;
		}
		bool raw;

		if(p < ARRAY_SIZE(port_dev))
		{
			if(port_dev[p] == NULL)
			{
				port_dev[p] = dev;
				port_ok[p] = gpio_port_get(dev, &port_val[p]) == 0;
			}
			raw = port_ok[p] && (port_val[p] & BIT(buttons[i].gpio.pin)) != 0U;
		}
		else
		{
			raw = gpio_pin_get_dt(&buttons[i].gpio) > 0; /* more ports than expected */
		}

		if(CONFIG_IBEX_BUTTON_DEBOUNCE_MS == 0)
		{
			pressed = raw ? (pressed | mask) : (pressed & ~mask);
			continue;
		}
		if(now < locked_until[i] || raw == ((stable & mask) != 0U))
		{
			continue;
		}
		pressed = raw ? (pressed | mask) : (pressed & ~mask);
		locked_until[i] = now + CONFIG_IBEX_BUTTON_DEBOUNCE_MS;
	}
	stable = pressed;

	return pressed;
}

int hardware_init(void)
{
	int err;

	if(IS_ENABLED(CONFIG_SETTINGS) && IS_ENABLED(CONFIG_BOARD_STEAM_CONTROLLER_IBEX))
	{
		(void)calibration_import_imu_from_valve_storage();
	}

	for(size_t i = 0; i < ARRAY_SIZE(buttons); ++i)
	{
		if(!gpio_is_ready_dt(&buttons[i].gpio))
		{
			LOG_ERR("button %u GPIO is not ready", i);
			return -ENODEV;
		}

		err = gpio_pin_configure_dt(&buttons[i].gpio, GPIO_INPUT);
		if(err)
		{
			return err;
		}

		err = gpio_pin_interrupt_configure_dt(&buttons[i].gpio, GPIO_INT_EDGE_BOTH);
		if(err)
		{
			return err;
		}

		gpio_init_callback(&button_callbacks[i], button_changed, BIT(buttons[i].gpio.pin));
		err = gpio_add_callback(buttons[i].gpio.port, &button_callbacks[i]);
		if(err)
		{
			return err;
		}
	}

	err = imu_init();
	if(err)
	{
		LOG_WRN("IMU unavailable: %d", err);
	}

#if CONFIG_IBEX_ANALOG_INPUTS
	err = analog_init();
	if(err)
	{
		LOG_WRN("analog inputs unavailable: %d", err);
	}
#endif

	err = haptics_init();
	if(err)
	{
		LOG_WRN("haptics unavailable: %d", err);
	}

#if CONFIG_IBEX_OLYMPUS
	err = olympus_init();
	if(err)
	{
		LOG_WRN("Olympus touchpads unavailable: %d", err);
	}
#endif

#if CONFIG_IBEX_RGBW_LED
	err = rgbw_led_init();
	if(err)
	{
		LOG_WRN("RGBW LED unavailable: %d", err);
	}
#endif

	return 0;
}

void hardware_read_report(struct controller_report *report)
{
	memset(report, 0, sizeof(*report));

	HWT_T(hwt_h);
	report->buttons = hardware_read_buttons();
	HWT_ACC_NEXT(HWT_ACC_BUTTONS, hwt_h);
	HWT_SEG(HWT_SEG_BUTTONS);

	int err = imu_read_report(report);

	HWT_SEG(HWT_SEG_IMU);
	haptics_gyro_update(report->gyro_x, report->gyro_y, report->gyro_z);
	HWT_SEG(HWT_SEG_HAPTICS);
	if(err && imu_scan_error_logs < 8)
	{
		imu_scan_error_logs++;
		LOG_WRN("IMU scan failed: %d", err);
	}

#if CONFIG_IBEX_IMU_DEBUG_IN_QUAT
	uint32_t scan_t0 = k_cycle_get_32();
#endif
	HWT_ACC_NEXT(HWT_ACC_N, hwt_h); /* restart the clock (slot out of range: not counted) */
#if CONFIG_IBEX_ANALOG_INPUTS
	if(analog_read_report(report) != 0)
	{
		LOG_WRN("Ibex analog scan failed");
	}
#endif
	HWT_ACC(HWT_ACC_ANALOG, hwt_h);

	HWT_SEG(HWT_SEG_ANALOG);
#if CONFIG_IBEX_OLYMPUS
	olympus_read_report(report);
#endif
	HWT_SEG(HWT_SEG_OLYMPUS);
#if CONFIG_IBEX_IMU_DEBUG_IN_QUAT
	imu_debug_note_scan_us(k_cyc_to_us_floor32(k_cycle_get_32() - scan_t0));
#endif
}

/*
 * Fast links: wait until a fixed-period deadline instead of "period after the
 * scan finished", so the loop keeps ~1 kHz even when no gyro sample wakes it
 * (IMU switched off by the host). A wake-up from the IMU/trackpad still
 * returns early.
 */
static void wait_until_deadline(uint32_t period_us)
{
	static k_ticks_t deadline;
	k_ticks_t period = MAX(k_us_to_ticks_ceil64(period_us), 1);
	k_ticks_t now = k_uptime_ticks();

	if(deadline == 0 || deadline - now > 2 * period)
	{
		deadline = now + period; /* first pass (or the clock moved): a new grid */
	}
	else if(now - deadline > 2 * period)
	{
		deadline = now; /* far behind (a long stall): go on from here */
	}
	if(deadline > now)
	{
		(void)k_sem_take(&input_changed, K_TIMEOUT_ABS_TICKS(deadline));
	}
	else
	{
		/*
		 * The pass ran past its slot. Until v51.18 the grid started anew here, a whole
		 * period after "now": a pass a few us too long cost a full period, and over the
		 * Puck (passes ~1.1-1.3 ms) the loop fell into a 2-3 ms rhythm whenever some code
		 * shifted it a little - up to a quarter of the reports (v51.19 tests 4-7, where
		 * twenty instructions moved the rate by 4%). Now the grid stays and the next pass
		 * starts at once, after the threads of the same priority that are ready (the
		 * radio's event thread) had their turn; a wake-up given meanwhile is taken. (A
		 * one-tick sleep here cost the gyro-on Puck link ~15%: v51.19 test 9.)
		 */
		k_yield();
		(void)k_sem_take(&input_changed, K_NO_WAIT);
	}
	now = k_uptime_ticks();
	if(now >= deadline)
	{
		deadline += period;
	}
}

void hardware_wait_for_change(void)
{
	if(transport_usb_configured())
	{
		wait_until_deadline(CONFIG_IBEX_USB_REPORT_POLL_US);
		return;
	}
	if(transport_esb_connected())
	{
		wait_until_deadline(CONFIG_IBEX_ESB_REPORT_POLL_US);
		return;
	}
	if(transport_ble_connected())
	{
		/* Bluetooth: every millisecond like the Puck. A motion sensor sample does not wake
		 * the loop (only buttons and the stick/pad frames do), so with the 4 ms wait below
		 * the gyro went out at 250 samples/s however much the link could take. The
		 * Bluetooth side spreads and limits what it sends (transport_ble.c). */
		wait_until_deadline(1000U);
		return;
	}
	(void)k_sem_take(&input_changed, K_MSEC(HARDWARE_REPORT_POLL_MS));
}

static struct controller_report last_state;
static bool last_state_valid;
static struct k_spinlock last_state_lock;

void hardware_store_state(const struct controller_report *report)
{
	k_spinlock_key_t key = k_spin_lock(&last_state_lock);

	last_state = *report;
	last_state_valid = true;
	k_spin_unlock(&last_state_lock, key);
}

bool hardware_load_state(struct controller_report *report)
{
	k_spinlock_key_t key = k_spin_lock(&last_state_lock);
	bool valid = last_state_valid;

	if(valid)
	{
		*report = last_state;
	}
	k_spin_unlock(&last_state_lock, key);
	return valid;
}

void hardware_signal_input_changed(void)
{
	k_sem_give(&input_changed);
}

bool hardware_take_ble_request(uint8_t *slot, bool *pair, bool *xbox)
{
	uint8_t v = (uint8_t)nrf_power_gpregret_get(NRF_POWER, 1);

	nrf_power_gpregret_set(NRF_POWER, 1, 0);
	if(!HARDWARE_BLE_REQUEST_VALID(v))
	{
		return false;
	}
	*slot = v & 1U;
	*pair = (v & 2U) != 0U;
	*xbox = (v & 4U) != 0U;
	return true;
}
