/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/toolchain.h>

#include "controller.h"
#include "hwtest.h"

LOG_MODULE_REGISTER(transport);

static enum transport_usb_radio_mode usb_radio_mode;
static K_MUTEX_DEFINE(radio_lifecycle_mutex);

__weak bool transport_usb_attached(void)
{
	return false;
}

__weak bool transport_usb_configured(void)
{
	return false;
}

__weak void transport_ble_deactivate(void)
{
}

__weak int transport_ble_clear_bonds(uint8_t id)
{
	ARG_UNUSED(id);

	return -ENOTSUP;
}

__weak bool transport_ble_connected(void)
{
	return false;
}

__weak void transport_esb_release_inputs(void)
{
}

__weak void transport_esb_deactivate(void)
{
}

__weak bool transport_esb_connected(void)
{
	return false;
}

__weak uint8_t transport_esb_channel(void)
{
	return 0;
}

__weak uint32_t transport_esb_host_frames_received(void)
{
	return 0;
}

__weak uint32_t transport_esb_channel_maps_received(void)
{
	return 0;
}

__weak uint32_t transport_esb_awake_frames_received(void)
{
	return 0;
}

__weak uint32_t transport_esb_polls_received(void)
{
	return 0;
}

__weak uint32_t transport_esb_replies_sent(void)
{
	return 0;
}

__weak uint32_t transport_esb_tx_replaced(void)
{
	return 0;
}

__weak uint32_t transport_esb_tx_full_drops(void)
{
	return 0;
}

__weak uint32_t transport_esb_backend_end_events(void)
{
	return 0;
}

__weak uint32_t transport_esb_backend_crc_ok_events(void)
{
	return 0;
}

__weak uint32_t transport_esb_backend_crc_bad_events(void)
{
	return 0;
}

__weak void transport_ble_debug(uint8_t out[32])
{
	memset(out, 0, 32);
}
__weak void transport_ble_link_debug(uint8_t out[32])
{
	memset(out, 0, 32);
}
__weak void transport_ble_link2_debug(uint8_t out[36])
{
	memset(out, 0, 36);
}
__weak int transport_ble_xbox_pair(void)
{
	return -ENOTSUP;
}
__weak bool transport_ble_xbox_pairing(void)
{
	return false;
}
__weak bool transport_ble_xbox_connected(void)
{
	return false;
}
__weak bool transport_ble_xbox_ready(void)
{
	return false;
}
__weak void transport_ble_set_xinput(const uint8_t rep[20])
{
	ARG_UNUSED(rep);
}
__weak void transport_ble_xbox_diag(uint8_t out[6])
{
	memset(out, 0, 6);
}
__weak void transport_ble_xbox_link(uint8_t out[24])
{
	memset(out, 0, 24);
}
__weak void transport_ble_note(uint8_t type, uint8_t id, int code)
{
	ARG_UNUSED(type);
	ARG_UNUSED(id);
	ARG_UNUSED(code);
}
__weak void transport_ble_events(uint8_t n, uint8_t out[33])
{
	ARG_UNUSED(n);
	memset(out, 0, 33);
}
__weak bool transport_ble_input_held(void)
{
	return false;
}

__weak void transport_esb_rx_debug(uint8_t out[32])
{
	memset(out, 0, 32);
}

__weak uint32_t transport_esb_backend_rx_dropped_events(void)
{
	return 0;
}

__weak bool transport_esb_bond_loaded(void)
{
	return false;
}

__weak int transport_esb_get_debug(struct valve_esb_backend_debug *debug)
{
	ARG_UNUSED(debug);

	return -ENOTSUP;
}

__weak int transport_ble_send_battery_status(const struct controller_battery_report *report)
{
	ARG_UNUSED(report);

	return -ENOTSUP;
}

__weak int transport_ble_send_input_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	ARG_UNUSED(report_id);
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	return -ENOTSUP;
}

__weak int transport_usb_send_battery_status(const struct controller_battery_report *report)
{
	ARG_UNUSED(report);

	return -ENOTSUP;
}

__weak int transport_usb_send_input_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	ARG_UNUSED(report_id);
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	return -ENOTSUP;
}

__weak int transport_esb_send_battery_status(const struct controller_battery_report *report)
{
	ARG_UNUSED(report);

	return -ENOTSUP;
}

__weak int32_t transport_esb_input_idle_ms(void)
{
	return INT32_MAX;
}

__weak int32_t transport_ble_input_idle_ms(void)
{
	return INT32_MAX;
}

static bool transport_usb_reports_suppressed(void);

/* which link the mouse / keyboard reports take: 0 USB, 1 Bluetooth, 2 Puck (ESB), 3 none */
uint8_t transport_link_kind(void)
{
	if(IS_ENABLED(CONFIG_IBEX_USB_HID) && !transport_usb_reports_suppressed() && transport_usb_configured())
	{
		return 0U;
	}
	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		return 1U;
	}
	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		return 2U;
	}
	return 3U;
}

/* ms since every mouse / keyboard report left the radio queue (USB: always) */
int32_t transport_input_idle_ms(void)
{
	if(IS_ENABLED(CONFIG_IBEX_USB_HID) && !transport_usb_reports_suppressed() && transport_usb_configured())
	{
		return INT32_MAX;
	}
	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		return transport_ble_input_idle_ms();
	}
	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		return transport_esb_input_idle_ms();
	}
	return INT32_MAX;
}

int transport_input_queued(void)
{
	if(IS_ENABLED(CONFIG_IBEX_USB_HID) && !transport_usb_reports_suppressed() && transport_usb_configured())
	{
		return 0;
	}
	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		return transport_esb_input_queued();
	}
	return 0;
}

__weak int transport_esb_input_queued(void)
{
	return 0;
}

__weak int transport_esb_send_input_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	ARG_UNUSED(report_id);
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	return -ENOTSUP;
}

static bool transport_usb_radio_allowed_locked(void)
{
	return usb_radio_mode != TRANSPORT_USB_RADIO_OFF;
}

static int transport_start_radio_locked(void)
{
	int err;

	/* USB may have entered radio-off mode while transport initialization was pending. */
	if(transport_usb_attached() && !transport_usb_radio_allowed_locked())
	{
		return 0;
	}

	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		err = transport_ble_init();
		if(err)
		{
			return err;
		}
	}

	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		err = transport_esb_init();
		if(err)
		{
			return err;
		}
	}

	return 0;
}

bool transport_usb_radio_allowed(void)
{
	bool allowed;

	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	allowed = transport_usb_radio_allowed_locked();
	k_mutex_unlock(&radio_lifecycle_mutex);
	return allowed;
}

static bool transport_usb_reports_suppressed(void)
{
	bool suppressed;

	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	suppressed = usb_radio_mode == TRANSPORT_USB_RADIO_DIAGNOSTIC;
	k_mutex_unlock(&radio_lifecycle_mutex);
	return suppressed;
}

bool transport_usb_state_reports_allowed(void)
{
	return IS_ENABLED(CONFIG_IBEX_USB_HID) && transport_usb_configured() &&
	       !transport_usb_reports_suppressed();
}

static bool transport_usb_radio_mode_valid(enum transport_usb_radio_mode mode)
{
	return mode == TRANSPORT_USB_RADIO_OFF ||
	       mode == TRANSPORT_USB_RADIO_VBUS_CHARGE ||
	       mode == TRANSPORT_USB_RADIO_DIAGNOSTIC;
}

const char *transport_usb_radio_mode_name(void)
{
	enum transport_usb_radio_mode mode;

	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	mode = usb_radio_mode;
	k_mutex_unlock(&radio_lifecycle_mutex);

	switch(mode)
	{
		case TRANSPORT_USB_RADIO_OFF:
			return "off";
		case TRANSPORT_USB_RADIO_VBUS_CHARGE:
			return "vbus-charge";
		case TRANSPORT_USB_RADIO_DIAGNOSTIC:
			return "diagnostic";
		default:
			return "unknown";
	}
}

int transport_set_usb_radio_mode(enum transport_usb_radio_mode mode)
{
	enum transport_usb_radio_mode old_mode;
	bool was_allowed;
	int err = 0;

	if(!transport_usb_radio_mode_valid(mode))
	{
		return -EINVAL;
	}

	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	if(mode == TRANSPORT_USB_RADIO_VBUS_CHARGE && transport_usb_configured())
	{
		mode = TRANSPORT_USB_RADIO_OFF;
	}

	old_mode = usb_radio_mode;
	was_allowed = transport_usb_radio_allowed_locked();

	if(old_mode == mode)
	{
		goto out;
	}

	usb_radio_mode = mode;
	if(!transport_usb_attached())
	{
		goto out;
	}

	if(transport_usb_radio_allowed_locked())
	{
		if(usb_radio_mode == TRANSPORT_USB_RADIO_DIAGNOSTIC)
		{
			LOG_WRN("USB radio diagnostic mode enabled; USB HID reports suppressed");
		}
		else if(usb_radio_mode == TRANSPORT_USB_RADIO_VBUS_CHARGE)
		{
			LOG_INF("allowing radio while charger VBUS is attached");
		}

		if(!was_allowed)
		{
			err = transport_start_radio_locked();
			if(err)
			{
				usb_radio_mode = old_mode;
			}
		}
	}
	else
	{
		LOG_INF("USB radio mode disabled");
		if(was_allowed)
		{
			transport_ble_deactivate();
			transport_esb_deactivate();
		}
	}

out:
	k_mutex_unlock(&radio_lifecycle_mutex);
	return err;
}

void transport_enter_usb_mode(void)
{
	radio_personality_cancel_pending_persist();
	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);

	if(usb_radio_mode == TRANSPORT_USB_RADIO_DIAGNOSTIC)
	{
		k_mutex_unlock(&radio_lifecycle_mutex);
		return;
	}

	if(usb_radio_mode == TRANSPORT_USB_RADIO_VBUS_CHARGE)
	{
		LOG_INF("USB configured; leaving charger VBUS radio mode");
		usb_radio_mode = TRANSPORT_USB_RADIO_OFF;
	}

	/* the Puck keeps the last keyboard and mouse report it got: a key held now would stay down at
	 * the PC, its release goes over the cable (v51.23). Bluetooth: the PC lets go by itself. */
	transport_esb_release_inputs();
	transport_ble_deactivate();
	transport_esb_deactivate();
	k_mutex_unlock(&radio_lifecycle_mutex);
}

void transport_radio_deactivate(void)
{
	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	transport_ble_deactivate();
	transport_esb_deactivate();
	k_mutex_unlock(&radio_lifecycle_mutex);
}

int transport_init(void)
{
	int err;

	if(IS_ENABLED(CONFIG_IBEX_USB_HID))
	{
		err = transport_usb_init();
		if(err)
		{
			return err;
		}
	}

	k_mutex_lock(&radio_lifecycle_mutex, K_FOREVER);
	if(transport_usb_attached() && !transport_usb_radio_allowed_locked())
	{
		LOG_INF("USB attached, leaving radio transports inactive");
		err = 0;
	}
	else
	{
		err = transport_start_radio_locked();
	}
	k_mutex_unlock(&radio_lifecycle_mutex);
	return err;
}

int transport_send(const struct controller_report *report)
{
	int ble_err = -ENOTSUP;
	int usb_err = -ENOTSUP;
	int esb_err = -ENOTSUP;

	if(IS_ENABLED(CONFIG_IBEX_USB_HID))
	{
		if(!transport_usb_reports_suppressed())
		{
			usb_err = transport_usb_send(report);
			if(transport_usb_configured())
			{
				return usb_err;
			}
		}
	}

	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		ble_err = transport_ble_send(report);
	}

	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		esb_err = transport_esb_send(report);
	}

	if(usb_err == 0 || ble_err == 0 || esb_err == 0)
	{
		return 0;
	}
	if(usb_err != -ENOTSUP && usb_err != -ENOTCONN && usb_err != -EAGAIN && usb_err != -EBUSY)
	{
		return usb_err;
	}
	if(ble_err != -ENOTSUP && ble_err != -ENOTCONN && ble_err != -EAGAIN && ble_err != -EBUSY)
	{
		return ble_err;
	}
	if(esb_err != -ENOTSUP && esb_err != -ENOTCONN)
	{
		return esb_err;
	}

	return -ENOTCONN;
}

int transport_send_battery_status(const struct controller_battery_report *report)
{
	int ble_err = -ENOTSUP;
	int usb_err = -ENOTSUP;
	int esb_err = -ENOTSUP;

	if(IS_ENABLED(CONFIG_IBEX_USB_HID))
	{
		if(!transport_usb_reports_suppressed())
		{
			usb_err = transport_usb_send_battery_status(report);
			if(transport_usb_configured())
			{
				return usb_err;
			}
		}
	}

	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		ble_err = transport_ble_send_battery_status(report);
	}

	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		esb_err = transport_esb_send_battery_status(report);
	}

	if(usb_err == 0 || ble_err == 0 || esb_err == 0)
	{
		return 0;
	}
	if(usb_err != -ENOTSUP && usb_err != -ENOTCONN && usb_err != -EAGAIN && usb_err != -EBUSY)
	{
		return usb_err;
	}
	if(ble_err != -ENOTSUP && ble_err != -ENOTCONN && ble_err != -EAGAIN && ble_err != -EBUSY)
	{
		return ble_err;
	}
	if(esb_err != -ENOTSUP && esb_err != -ENOTCONN)
	{
		return esb_err;
	}

	return -ENOTCONN;
}

int transport_send_input_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	int ble_err = -ENOTSUP;
	int usb_err = -ENOTSUP;
	int esb_err = -ENOTSUP;

	if(data == NULL || len == 0)
	{
		return -EINVAL;
	}
#ifdef CONFIG_IBEX_HWTEST
	if(hwtest_running())
	{
		/* remapper hardware test: its keys, clicks and mouse moves never reach the PC (they
		 * typed into whatever window had focus); the remapper takes them as sent */
		return 0;
	}
#endif

	if(IS_ENABLED(CONFIG_IBEX_USB_HID) && !transport_usb_reports_suppressed())
	{
		usb_err = transport_usb_send_input_report(report_id, data, len);
		if(transport_usb_configured())
		{
			return usb_err;
		}
	}

	if(IS_ENABLED(CONFIG_IBEX_BLE) && radio_personality_get() == RADIO_PERSONALITY_BLE)
	{
		ble_err = transport_ble_send_input_report(report_id, data, len);
	}

	if(IS_ENABLED(CONFIG_IBEX_ESB) && radio_personality_get() == RADIO_PERSONALITY_ESB)
	{
		esb_err = transport_esb_send_input_report(report_id, data, len);
	}

	if(usb_err == 0 || ble_err == 0 || esb_err == 0)
	{
		return 0;
	}
	if(usb_err != -ENOTSUP && usb_err != -ENOTCONN && usb_err != -EAGAIN && usb_err != -EBUSY)
	{
		return usb_err;
	}
	if(ble_err != -ENOTSUP && ble_err != -ENOTCONN && ble_err != -EAGAIN && ble_err != -EBUSY)
	{
		return ble_err;
	}
	if(esb_err != -ENOTSUP && esb_err != -ENOTCONN && esb_err != -EAGAIN && esb_err != -EBUSY)
	{
		return esb_err;
	}

	return -ENOTCONN;
}
