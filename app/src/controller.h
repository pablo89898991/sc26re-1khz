/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct valve_esb_backend_debug;

enum controller_button
{
	CONTROLLER_BUTTON_A = 0,
	CONTROLLER_BUTTON_B = 1,
	CONTROLLER_BUTTON_X = 2,
	CONTROLLER_BUTTON_Y = 3,
	CONTROLLER_BUTTON_QAM = 4,
	CONTROLLER_BUTTON_RIGHT_STICK = 5,
	CONTROLLER_BUTTON_MENU = 6, /* the right one (three lines); bit 6 of the state report */
	CONTROLLER_BUTTON_RIGHT_PADDLE1 = 7,
	CONTROLLER_BUTTON_RIGHT_PADDLE2 = 8,
	CONTROLLER_BUTTON_RIGHT_SHOULDER = 9,
	CONTROLLER_BUTTON_DPAD_DOWN = 10,
	CONTROLLER_BUTTON_DPAD_RIGHT = 11,
	CONTROLLER_BUTTON_DPAD_LEFT = 12,
	CONTROLLER_BUTTON_DPAD_UP = 13,
	CONTROLLER_BUTTON_VIEW = 14, /* the left one (two squares) */
	CONTROLLER_BUTTON_LEFT_STICK = 15,
	CONTROLLER_BUTTON_STEAM = 16,
	CONTROLLER_BUTTON_LEFT_PADDLE1 = 17,
	CONTROLLER_BUTTON_LEFT_PADDLE2 = 18,
	CONTROLLER_BUTTON_LEFT_SHOULDER = 19,
	CONTROLLER_BUTTON_RIGHT_STICK_TOUCH = 20,
	CONTROLLER_BUTTON_RIGHT_TOUCHPAD_TOUCH = 21,
	CONTROLLER_BUTTON_RIGHT_TOUCHPAD_CLICK = 22,
	CONTROLLER_BUTTON_RIGHT_TRIGGER_CLICK = 23,
	CONTROLLER_BUTTON_LEFT_STICK_TOUCH = 24,
	CONTROLLER_BUTTON_LEFT_TOUCHPAD_TOUCH = 25,
	CONTROLLER_BUTTON_LEFT_TOUCHPAD_CLICK = 26,
	CONTROLLER_BUTTON_LEFT_TRIGGER_CLICK = 27,
	CONTROLLER_BUTTON_RIGHT_GRIP_TOUCH = 28,
	CONTROLLER_BUTTON_LEFT_GRIP_TOUCH = 29,
};

struct controller_report
{
	uint32_t buttons;
	int16_t trigger_left;
	int16_t trigger_right;
	int16_t stick_left_x;
	int16_t stick_left_y;
	int16_t stick_right_x;
	int16_t stick_right_y;
	int16_t touchpad_left_x;
	int16_t touchpad_left_y;
	uint16_t touchpad_left_pressure;
	int16_t touchpad_right_x;
	int16_t touchpad_right_y;
	uint16_t touchpad_right_pressure;
	int16_t accel_x;
	int16_t accel_y;
	int16_t accel_z;
	int16_t gyro_x;
	int16_t gyro_y;
	int16_t gyro_z;
	int16_t gyro_quat_w;
	int16_t gyro_quat_x;
	int16_t gyro_quat_y;
	int16_t gyro_quat_z;
	uint32_t imu_timestamp_us;
	uint32_t pad_frame_us; /* when the trackpad position was read; 0 = no finger (not sent) */
} __packed;

enum controller_charge_state
{
	CONTROLLER_CHARGE_STATE_RESET = 0,
	CONTROLLER_CHARGE_STATE_DISCHARGING = 1,
	CONTROLLER_CHARGE_STATE_CHARGING = 2,
	CONTROLLER_CHARGE_STATE_SOURCE_VALIDATE = 3,
	CONTROLLER_CHARGE_STATE_CHARGING_DONE = 4,
};

struct controller_battery_report
{
	uint8_t charge_state;
	uint8_t level_percent;
	uint16_t battery_mv;
	uint16_t system_mv;
	uint16_t input_mv;
	uint16_t current_ma;
	uint16_t input_current_ma;
	uint16_t temperature_mc;
	int32_t temperature_estimate_mc;
	uint16_t charger_battery_mv;
	uint16_t source_rating_ma;
	uint16_t requested_input_limit_ma;
	uint16_t effective_input_limit_ma;
	uint16_t requested_vbat_target_mv;
	uint16_t requested_vin_min_mv;
	uint16_t observed_vin_min_mv;
	uint32_t sample_age_ms;
	uint8_t charger_type;
	uint8_t status_flags;
	uint8_t ntc_raw;
	uint8_t current_raw;
	uint8_t fuel_gauge_state;
	uint8_t fault_status;
	uint8_t power_status;
	uint8_t reg17_status;
	bool charge_complete;
	bool valid;
} __packed;

enum radio_personality
{
	RADIO_PERSONALITY_BLE,
	RADIO_PERSONALITY_ESB,
};

int hardware_init(void);
void hardware_read_report(struct controller_report *report);
void hardware_wait_for_change(void);
void hardware_signal_input_changed(void);
/* latest full state built by the report loop (the IMU thread sends it with each new sample) */
void hardware_store_state(const struct controller_report *report);
bool hardware_load_state(struct controller_report *report);
uint32_t hardware_read_buttons(void);
/* Bluetooth boot chord (B + RB right slot, B + LB left slot), decided in main.c and handed to
 * the Bluetooth transport in GPREGRET[1], also across the reboot into Bluetooth mode:
 * 0xC0 | pair << 1 | slot. hardware_take_ble_request() reads and clears it. */
#define HARDWARE_BLE_REQUEST(slot, pair, xbox) \
	(0xC0U | ((xbox) ? 4U : 0U) | ((pair) ? 2U : 0U) | ((uint8_t)(slot) & 1U))
#define HARDWARE_BLE_REQUEST_VALID(v) (((v) & 0xF8U) == 0xC0U)
/* xbox: X + RB / X + LB held: pair the slot's Xbox pad (v51.20) */
bool hardware_take_ble_request(uint8_t *slot, bool *pair, bool *xbox);
void hardware_haptic_pulse(void);
int hardware_haptic_tone(uint32_t frequency_hz, uint32_t duration_ms);

int transport_init(void);
int transport_send(const struct controller_report *report);
int transport_send_battery_status(const struct controller_battery_report *report);
int transport_send_input_report(uint8_t report_id, const uint8_t *data, size_t len);
/* ms since every mouse / keyboard report left the radio queue (INT32_MAX on USB) */
int32_t transport_input_idle_ms(void);
uint8_t transport_link_kind(void);
int32_t transport_esb_input_idle_ms(void);
/* mouse / keyboard reports still waiting in the radio queue, where a new mouse report
 * may merge into one of them (ESB); 0 where nothing merges (USB, Bluetooth) */
int transport_input_queued(void);
int transport_esb_input_queued(void);
int32_t transport_ble_input_idle_ms(void);
void transport_radio_deactivate(void);

enum transport_usb_radio_mode
{
	TRANSPORT_USB_RADIO_OFF,
	TRANSPORT_USB_RADIO_VBUS_CHARGE,
	TRANSPORT_USB_RADIO_DIAGNOSTIC,
};

#define TRANSPORT_BLE_ID_ALL UINT8_MAX
int transport_ble_init(void);
int transport_ble_send(const struct controller_report *report);
int transport_ble_send_battery_status(const struct controller_battery_report *report);
int transport_ble_send_input_report(uint8_t report_id, const uint8_t *data, size_t len);
void transport_ble_deactivate(void);
int transport_ble_clear_bonds(uint8_t id);
bool transport_ble_connected(void);
bool transport_ble_pairing_window_open(void);
/* The Xbox pad over Bluetooth (v51.20): a second link from the same PC on the slot's own
 * Xbox identity (Microsoft VID / PID, xinputhid), next to the Steam pad */
int transport_ble_xbox_pair(void);             /* open its pairing window (60 s) */
bool transport_ble_xbox_pairing(void);         /* the window is open */
bool transport_ble_xbox_connected(void);       /* its link is up */
bool transport_ble_xbox_ready(void);           /* up, encrypted and subscribed */
void transport_ble_set_xinput(const uint8_t rep[20]); /* the USB Xbox 360 report */
void transport_ble_xbox_diag(uint8_t out[6]);  /* sent (le16), fails (le16), rumble writes (le16) */
void transport_ble_xbox_link(uint8_t out[24]); /* sc26re/xblink */
void transport_ble_note(uint8_t type, uint8_t id, int code); /* sc26re/bleev/<n> */
void transport_ble_events(uint8_t n, uint8_t out[33]);
/* Bluetooth pairing diagnostics (sc26re/bledbg) */
void transport_ble_debug(uint8_t out[32]);
void transport_ble_link_debug(uint8_t out[32]);
void transport_ble_link2_debug(uint8_t out[36]);
/* Bluetooth held the last input report back (pacing): send the state again */
bool transport_ble_input_held(void);

bool transport_usb_attached(void);
void transport_usb_feature_debug(uint8_t out[28]);
/* Puck radio frames received / dropped by kind (sc26re/esbdbg) */
void transport_esb_rx_debug(uint8_t out[32]);
bool transport_usb_configured(void);
int transport_set_usb_radio_mode(enum transport_usb_radio_mode mode);
bool transport_usb_radio_allowed(void);
const char *transport_usb_radio_mode_name(void);
void transport_enter_usb_mode(void);
int transport_usb_init(void);
int transport_usb_send(const struct controller_report *report);
/* USB host attached and state reports go to it (not the diagnostic radio mode) */
bool transport_usb_state_reports_allowed(void);
int transport_usb_send_battery_status(const struct controller_battery_report *report);
int transport_usb_send_input_report(uint8_t report_id, const uint8_t *data, size_t len);

int transport_esb_init(void);
int transport_esb_send(const struct controller_report *report);
int transport_esb_send_battery_status(const struct controller_battery_report *report);
int transport_esb_send_input_report(uint8_t report_id, const uint8_t *data, size_t len);
void transport_esb_deactivate(void);
/* before the cable takes over: keys and mouse buttons up at the PC behind the Puck (at most 40 ms) */
void transport_esb_release_inputs(void);
bool transport_esb_connected(void);
uint8_t transport_esb_channel(void);
uint32_t transport_esb_host_frames_received(void);
uint32_t transport_esb_channel_maps_received(void);
uint32_t transport_esb_awake_frames_received(void);
uint32_t transport_esb_polls_received(void);
uint32_t transport_esb_replies_sent(void);
uint32_t transport_esb_backend_end_events(void);
uint32_t transport_esb_backend_crc_ok_events(void);
uint32_t transport_esb_backend_crc_bad_events(void);
uint32_t transport_esb_backend_rx_dropped_events(void);
/* reports replaced by a newer one before the Puck took them / dropped on a full queue */
uint32_t transport_esb_tx_replaced(void);
uint32_t transport_esb_tx_full_drops(void);
bool transport_esb_bond_loaded(void);
int transport_esb_provision_bond(uint8_t slot, uint32_t proteus_uuid, uint32_t ibex_uuid,
                                 const char *serial);
int transport_esb_get_debug(struct valve_esb_backend_debug *debug);

void radio_personality_init(void);
enum radio_personality radio_personality_get(void);
const char *radio_personality_name(void);
void radio_personality_reboot_into(enum radio_personality personality);
void radio_personality_reboot_into_after(enum radio_personality personality, uint32_t delay_ms);
void radio_personality_remember(enum radio_personality personality);
void radio_personality_persist_after(enum radio_personality personality, uint32_t delay_ms);
void radio_personality_cancel_pending_persist(void);
