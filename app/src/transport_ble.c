/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/random/random.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include "controller.h"
#include "haptics.h"
#include "lizard.h"
#include "sdl/controller_structs.h"
#include "olympus.h"
#include "triton_state_report.h"
#include "valve_feature.h"
#include "valve_hid_report_map.h"
#include "valve_identity.h"
#include "sc26re_cfg.h"
#include "boot_guard.h"
#include "ble_xbox.h"

#if defined(CONFIG_BT_BAS)
#include <zephyr/bluetooth/services/bas.h>
#endif

LOG_MODULE_REGISTER(transport_ble);

#define VALVE_DEVICE_NAME_PREFIX "Steam Ctrl (BT) "
#define VALVE_IDENTITY_COUNT 3
#define VALVE_MOUSE_INPUT_ATTR 4
#define VALVE_KEYBOARD_INPUT_ATTR 8
#define VALVE_PRIMARY_INPUT_ATTR 12
#define VALVE_BATTERY_INPUT_ATTR 16
#define VALVE_BLE_STATE_INPUT_ATTR 24
#define BLE_LIZARD_INPUT_QUEUE_DEPTH 16
#define BLE_LIZARD_INPUT_MAX_SIZE 8
#define BLE_DISCONNECT_RETRY_DELAY_MS 100
#define BLE_ADVERTISING_RETRY_DELAY_MS 1000

BUILD_ASSERT(CONFIG_BT_ID_MAX >= VALVE_IDENTITY_COUNT,
             "CONFIG_BT_ID_MAX must be at least as large as VALVE_IDENTITY_COUNT");
BUILD_ASSERT(IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST),
             "BLE peer authorization requires the filter accept list");
BUILD_ASSERT(IS_ENABLED(CONFIG_BT_SMP_APP_PAIRING_ACCEPT),
             "BLE pairing must be controlled by the application");
BUILD_ASSERT(!IS_ENABLED(CONFIG_BT_SMP_ALLOW_UNAUTH_OVERWRITE),
             "unauthenticated BLE peers must not overwrite existing bonds");
/* the Steam pad's link and the Xbox pad's link (v51.20) */
BUILD_ASSERT(CONFIG_BT_MAX_CONN == 2, "one Steam pad link and one Xbox pad link");
/* identities 1 / 2: the Steam pad of the right / left slot; 3 / 4: their Xbox pads */
#define XBOX_ID_BASE 3U
BUILD_ASSERT(CONFIG_BT_ID_MAX >= 5, "identities 3 and 4 are the slots' Xbox pads");

enum
{
	HIDS_INPUT = 0x01,
	HIDS_OUTPUT = 0x02,
	HIDS_FEATURE = 0x03,
	HIDS_REMOTE_WAKE = BIT(0),
	HIDS_NORMALLY_CONNECTABLE = BIT(1),
};

enum
{
	BLE_SUBSCRIPTION_MOUSE = BIT(0),
	BLE_SUBSCRIPTION_KEYBOARD = BIT(1),
	BLE_SUBSCRIPTION_PRIMARY = BIT(2),
	BLE_SUBSCRIPTION_BATTERY = BIT(3),
	BLE_SUBSCRIPTION_STATE = BIT(4),
};

struct hids_info
{
	uint16_t version;
	uint8_t country_code;
	uint8_t flags;
} __packed;

struct valve_report
{
	uint8_t id;
	uint8_t type;
	uint8_t size;
	uint8_t data[VALVE_FEATURE_REPORT_SIZE];
};

struct ble_lizard_input_entry
{
	uint8_t id;
	bool state; /* keyboard report or mouse buttons change (not movement only) */
	uint8_t len;
	uint8_t data[BLE_LIZARD_INPUT_MAX_SIZE];
};

#define VALVE_REPORT(name, report_id, report_type, report_size) \
	static struct valve_report name = { \
		.id = report_id, \
		.type = report_type, \
		.size = report_size, \
	}

static struct hids_info hids_info = {
	.version = 0x0101,
	.flags = HIDS_REMOTE_WAKE | HIDS_NORMALLY_CONNECTABLE,
};
static uint8_t protocol_mode = 1;
static uint8_t control_point;
static uint8_t input_sequence;
static bool ble_started;
static bool ble_settings_loaded;
static bool ble_pairing_mode_initialized;
static bool ble_pairing_chime_played;
static bool ble_restart_after_recycle;
static bool ble_advertising_suspended;
static uint8_t ble_identity;
static uint8_t ble_slot;          /* 0 right, 1 left */
static bool ble_slot_from_chord;
static bool ble_slot_cleared;
static bool xbox_pair_at_start;
static int64_t ble_pairing_deadline_ms;
static struct bt_conn *active_conn;
/*
 * The Xbox pad (v51.20): the slot's own identity (3 right, 4 left) bonded with the same PC as
 * the slot's Steam pad (Zephyr patch 0014), a second link next to the Steam one. It
 * advertises only while the slot's Steam pad is connected (one advertiser at a time), to its
 * bond only, or to anyone in its pairing window (X + RB / X + LB, the remapper's button).
 */
#define XBOX_PAIRING_MS 60000
static struct bt_conn *xbox_conn;
static bool xbox_adv_on;
static atomic_t xbox_pairing;
static int64_t xbox_pairing_deadline_ms;
static uint8_t xbox_in[BLE_XBOX_IN_SIZE] = { 0x00, 0x80, 0xFF, 0x7F, 0x00, 0x80, 0xFF, 0x7F };
static uint8_t xbox_out[BLE_XBOX_OUT_SIZE];
static bool xbox_dirty = true;
static bool xbox_ready;
static int64_t xbox_ready_checked_ms;
static uint32_t xbox_interval_us = 10000U;
static atomic_t xbox_in_flight;
static atomic_t xbox_tx_gen;
static uint32_t xbox_last_sent_us;
static uint16_t xbox_sent_n, xbox_fail_n, xbox_rumble_n;
static uint32_t xbox_unstuck;
static int xbox_notify_err;
static uint8_t xbox_rumble_last[2];
static bool xbox_rumbling;
/* the Xbox link's interval in 1.25 ms: 10 ms. Both links at 7.5 ms met in every interval and
 * the Steam pad got one report per event, 133/s; with the Xbox link at 10 ms ~380/s (v51.20
 * test 21) */
#define XBOX_INTERVAL_UNITS 8U
/* the Steam pad's subscriptions are its own link's (with two links the CCC callback only says
 * when any link changes, test 11): read per link, every 20 ms or after a change */
static atomic_t ble_subs_stale;
static int64_t ble_subs_at_ms;
static uint32_t ble_subscriptions;
static bool ble_disconnect_pending;
static atomic_t ble_pairing_allowed;
/* sc26re/bledbg: why pairing fails (v51.12 BT pairing report) */
/*
 * Input reports go out without blocking and without piling up. bt_gatt_notify() from the
 * report loop waited (K_FOREVER) for an ATT buffer: the loop ran at the link's pace and up to
 * 8 reports could sit queued, the newest one sent last. Now at most ble_tx_depth reports are
 * in flight; the depth follows what the host takes in one connection event (the completions
 * that come in together), and the reports are spread over the interval instead of going out
 * back to back right after an event.
 */
#define BLE_TX_DEPTH_MAX 6U
#define BLE_TX_GROW_RUN 40U
#define BLE_TX_BURST_GAP_US 1500U /* completions closer than this belong to one event */
static atomic_t ble_tx_in_flight;
/* bumped at every connection: a completion from an earlier connection (it can come after the
 * reset) must not take one off this connection's count, or it goes below zero and, read as
 * unsigned, holds every report back for good: the pad froze after reconnecting */
static atomic_t ble_tx_gen;
static uint32_t blelink2_unstuck;
static uint32_t blelink2_nobuf; /* no ATT buffer free: the report waited for the next pass */
/* Zephyr patch 0013: notifications from this thread take no ATT buffer wait. The report loop
 * blocked (K_FOREVER) when the buffers were all queued for the radio, up to seconds with Windows
 * busy elsewhere, and the bootloader watchdog or the stall detector fired (v51.20 test 2, BT
 * fwtest drops in v51.19) */
extern k_tid_t bt_att_nowait_thread;
static struct k_spinlock ble_tx_lock; /* the burst state: completions come from the BT thread */
static bool ble_input_held; /* the last report was held back: the loop sends it again */
static uint8_t ble_tx_depth = 2U;
static uint8_t ble_tx_burst, ble_tx_burst_max;
static uint16_t ble_tx_clear_run;
static uint32_t ble_tx_last_down_us;
static uint32_t ble_tx_last_done_us, ble_tx_last_sent_us;
static uint32_t ble_tx_interval_us = 7500U;
/* sc26re/blelink2 */
static uint32_t blelink2_done, blelink2_paced, blelink2_full, blelink2_burst_sum, blelink2_bursts;
static uint32_t blelink2_last_interval_us;
static uint16_t blelink2_last_tx_len;
static uint8_t blelink2_last_phy;
static uint8_t blelink2_phy_requests, blelink2_phy_updates; /* asked for 2M, PHY changes */
static uint32_t blelink2_lizard_sent, blelink2_lizard_held; /* mouse and keyboard */

static uint32_t ble_now_us(void)
{
	return (uint32_t)k_ticks_to_us_floor64(k_uptime_ticks());
}

static void ble_tx_burst_end(void)
{
	if(ble_tx_burst == 0U)
	{
		return;
	}
	blelink2_burst_sum += ble_tx_burst;
	blelink2_bursts++;
	ble_tx_burst_max = MAX(ble_tx_burst_max, ble_tx_burst);
	ble_tx_burst = 0U;
}

static void ble_tx_done(struct bt_conn *conn, void *user_data)
{
	uint32_t now = ble_now_us();

	k_spinlock_key_t key = k_spin_lock(&ble_tx_lock);

	ARG_UNUSED(conn);
	if((uintptr_t)user_data != (uintptr_t)atomic_get(&ble_tx_gen))
	{
		k_spin_unlock(&ble_tx_lock, key);
		return; /* from an earlier connection */
	}
	if(ble_tx_burst != 0U && now - ble_tx_last_done_us > BLE_TX_BURST_GAP_US)
	{
		ble_tx_burst_end();
	}
	if(atomic_get(&ble_tx_in_flight) > 0)
	{
		(void)atomic_dec(&ble_tx_in_flight);
	}
	ble_tx_burst++;
	ble_tx_last_done_us = now;
	blelink2_done++;
	k_spin_unlock(&ble_tx_lock, key);
}

static void ble_state_done(void);

static void ble_lizard_state_tx_done(struct bt_conn *conn, void *user_data)
{
	ble_state_done();
	ble_tx_done(conn, user_data);
}

static void ble_tx_reset(void)
{
	(void)atomic_inc(&ble_tx_gen);
	atomic_set(&ble_tx_in_flight, 0);
	ble_tx_depth = 2U;
	ble_tx_burst = 0U;
	ble_tx_clear_run = 0U;
}

/* one input report, or -EAGAIN when it should wait (the report loop just goes on) */
static int ble_notify_input(struct bt_conn *conn, const struct bt_gatt_attr *attr, const uint8_t *data,
                            uint16_t len, bool buttons_changed)
{
	struct bt_gatt_notify_params params = {
		.attr = attr,
		.data = data,
		.len = len,
		.func = ble_tx_done,
		.user_data = (void *)(uintptr_t)atomic_get(&ble_tx_gen),
	};
	uint32_t now = ble_now_us();
	k_spinlock_key_t key = k_spin_lock(&ble_tx_lock);
	int err;

	if(ble_tx_burst != 0U && now - ble_tx_last_done_us > BLE_TX_BURST_GAP_US)
	{
		ble_tx_burst_end();
	}
	k_spin_unlock(&ble_tx_lock, key);
	/* spread the reports over the interval; a button change goes at once. Checked first: a
	 * report that is simply not due yet says nothing about the link (with the loop running
	 * every millisecond, counting those as "full" pulled the depth down to 1: 204 reports/s) */
	if(!buttons_changed && now - ble_tx_last_sent_us < ble_tx_interval_us / ble_tx_depth)
	{
		blelink2_paced++;
		ble_input_held = true;
		return -EAGAIN;
	}
	/*
	 * The depth follows the host: reports still in flight when the next one is due mean the
	 * host takes fewer per event than we offer (they would go out one interval late): one
	 * less, at most every 100 ms. A long run without that: try one more.
	 */
	if(atomic_get(&ble_tx_in_flight) > 0 && atomic_get(&ble_tx_in_flight) >= (atomic_val_t)ble_tx_depth &&
	   now - ble_tx_last_done_us > 250000U && now - ble_tx_last_sent_us > 250000U)
	{
		/* nothing came back for 250 ms at 7.5-50 ms intervals: a lost completion, not a busy
		 * host. Start counting again instead of holding the reports back for good. */
		atomic_set(&ble_tx_in_flight, 0);
		blelink2_unstuck++;
	}
	if(atomic_get(&ble_tx_in_flight) >= (atomic_val_t)ble_tx_depth)
	{
		blelink2_full++;
		ble_tx_clear_run = 0U;
		/* only while the host is still taking reports (a completion within two intervals):
		 * then it takes fewer per event than offered. A host that stops for a while (Windows
		 * answering the page's feature reports, a scan) took the depth down to 1 within half a
		 * second, and climbing back took seconds: 41-250 reports/s instead of ~480 */
		if(ble_tx_depth > 1U && now - ble_tx_last_down_us > 100000U &&
		   now - ble_tx_last_done_us < 2U * ble_tx_interval_us)
		{
			ble_tx_depth--;
			ble_tx_last_down_us = now;
		}
		ble_input_held = true;
		return -EAGAIN;
	}
	(void)atomic_inc(&ble_tx_in_flight);
	boot_crumb(20);
	err = bt_gatt_notify_cb(conn, &params);
	boot_crumb(21);
	if(err)
	{
		(void)atomic_dec(&ble_tx_in_flight);
		if(err == -ENOMEM)
		{
			blelink2_nobuf++;
			ble_input_held = true;
			return -EAGAIN;
		}
		return err;
	}
	ble_tx_last_sent_us = now;
	ble_input_held = false;
	/* a run without a full check: try one more (about 0.1 s at the usual rates; was 200 sends,
	 * up to 1.5 s per step at depth 1) */
	if(++ble_tx_clear_run >= BLE_TX_GROW_RUN)
	{
		ble_tx_clear_run = 0U;
		ble_tx_depth = MIN(ble_tx_depth + 1U, BLE_TX_DEPTH_MAX);
	}
	return 0;
}

bool transport_ble_input_held(void)
{
	return ble_input_held && active_conn != NULL;
}

/* sc26re/blelink: what the host gives us and how many reports get through */
static uint32_t blelink_ok, blelink_busy, blelink_err, blelink_active_ms;
static uint32_t ble_last_buttons;
static int64_t blelink_last_ms;

static void blelink_note_link(struct bt_conn *conn)
{
	struct bt_conn_info info;

	if(bt_conn_get_info(conn, &info) == 0)
	{
		blelink2_last_interval_us = info.le.interval_us;
		ble_tx_interval_us = MAX(info.le.interval_us, 1250U);
		blelink2_last_tx_len = info.le.data_len->tx_max_len;
		blelink2_last_phy = info.le.phy->tx_phy;
	}
}

static void blelink_count(int err)
{
	int64_t now = k_uptime_get();

	if(err == 0)
	{
		blelink_ok++;
	}
	else if(err == -ENOMEM || err == -EAGAIN || err == -ENOBUFS)
	{
		blelink_busy++;
	}
	else
	{
		blelink_err++;
	}
	if(blelink_last_ms != 0 && now - blelink_last_ms < 100)
	{
		blelink_active_ms += (uint32_t)(now - blelink_last_ms);
	}
	blelink_last_ms = now;
}

static uint32_t bledbg_accept, bledbg_rejected, bledbg_failed, bledbg_complete;
static uint8_t bledbg_last_reason = 0xFF, bledbg_chord;
static uint32_t input_no_subscription_logs;
static uint32_t input_notify_error_logs;
static uint32_t input_42_reports_sent;
static uint32_t input_45_reports_sent;
K_MSGQ_DEFINE(lizard_input_queue, sizeof(struct ble_lizard_input_entry),
              BLE_LIZARD_INPUT_QUEUE_DEPTH, 1);
static atomic_t lizard_input_queue_draining;
/*
 * Keyboard / mouse-button reports waiting or on their way (queued, or handed to
 * the stack and not yet sent), and when the last one went on air. The remapper
 * waits for this before a release, so a press and its release never share a
 * connection event (a press of 0 ms at the PC).
 */
static atomic_t ble_state_pending;
static int64_t ble_state_left_ms;
static uint8_t ble_last_mouse_buttons;

static void ble_state_done(void)
{
	ble_state_left_ms = k_uptime_get();
	if(atomic_get(&ble_state_pending) > 0) /* a late callback after a reset */
	{
		(void)atomic_dec(&ble_state_pending);
	}
}

int32_t transport_ble_input_idle_ms(void)
{
	int64_t idle = atomic_get(&ble_state_pending) > 0 ? 0 : k_uptime_get() - ble_state_left_ms;

	return (int32_t)MIN(idle, (int64_t)INT32_MAX);
}
/* Lock lifecycle before state when both are needed. active_conn owns one reference. */
static K_MUTEX_DEFINE(ble_state_mutex);
static K_MUTEX_DEFINE(ble_lifecycle_mutex);
static void ble_pairing_expiry_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(ble_pairing_expiry_work, ble_pairing_expiry_handler);
/* the Xbox pad (below) */
static bool xbox_on_connected(struct bt_conn *conn);
static bool xbox_on_disconnected(struct bt_conn *conn);
static void xbox_adv_stop_locked(void);
static void link_check_soon(void);
static void xbox_eval_fn(struct k_work *work);
static K_WORK_DEFINE(xbox_eval_work, xbox_eval_fn);
static void xbox_fast_param_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(xbox_fast_param_work, xbox_fast_param_fn);
static void xbox_send(void);
static struct k_work_delayable xbox_pairing_expiry_work;

VALVE_REPORT(input_40, 0x40, HIDS_INPUT, 5);
VALVE_REPORT(input_41, 0x41, HIDS_INPUT, 8);
VALVE_REPORT(input_42, ID_TRITON_CONTROLLER_STATE, HIDS_INPUT, 53);
VALVE_REPORT(input_43, 0x43, HIDS_INPUT, 14);
VALVE_REPORT(input_44, 0x44, HIDS_INPUT, 5);
VALVE_REPORT(input_45, ID_TRITON_CONTROLLER_STATE_BLE, HIDS_INPUT, 45);
VALVE_REPORT(output_80, ID_OUT_REPORT_HAPTIC_RUMBLE, HIDS_OUTPUT, 9);
VALVE_REPORT(output_81, ID_OUT_REPORT_HAPTIC_PULSE, HIDS_OUTPUT, 7);
VALVE_REPORT(output_82, ID_OUT_REPORT_HAPTIC_COMMAND, HIDS_OUTPUT, 3);
VALVE_REPORT(output_83, ID_OUT_REPORT_HAPTIC_LFO_TONE, HIDS_OUTPUT, 9);
VALVE_REPORT(output_84, ID_OUT_REPORT_HAPTIC_LOG_SWEEP, HIDS_OUTPUT, 8);
VALVE_REPORT(output_85, ID_OUT_REPORT_HAPTIC_SCRIPT, HIDS_OUTPUT, 3);
VALVE_REPORT(output_86, 0x86, HIDS_OUTPUT, 3);
VALVE_REPORT(output_87, 0x87, HIDS_OUTPUT, 63);
VALVE_REPORT(output_88, 0x88, HIDS_OUTPUT, 63);
VALVE_REPORT(output_89, 0x89, HIDS_OUTPUT, 63);
VALVE_REPORT(feature_01, 0x01, HIDS_FEATURE, VALVE_FEATURE_REPORT_SIZE);

static uint8_t valve_ble_hid_report_map[VALVE_HID_REPORT_MAP_SIZE];

static bool conn_is_xbox(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return conn != NULL && bt_conn_get_info(conn, &info) == 0 && info.id >= XBOX_ID_BASE;
}

static uint8_t conn_id(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return (conn != NULL && bt_conn_get_info(conn, &info) == 0) ? info.id : 0xFFU;
}

/* Zephyr patch 0014: a slot's Steam pad and Xbox pad bond the same PC */
bool bt_id_peer_shared(uint8_t id_a, uint8_t id_b)
{
	return (id_a == 1U && id_b == 3U) || (id_a == 3U && id_b == 1U) ||
	       (id_a == 2U && id_b == 4U) || (id_a == 4U && id_b == 2U);
}

/* the GAP device name the Xbox pad's link reads */
const char *bt_gap_conn_name(struct bt_conn *conn)
{
	return conn_is_xbox(conn) ? "Xbox Wireless Controller" : NULL;
}

/* the diagnostic event log (sc26re/bleev/<n>, diagnostic builds) */
enum
{
	BLEEV_CONN = 1,      /* code: HCI error (0 = up) */
	BLEEV_DISC = 2,      /* code: reason */
	BLEEV_PARAM = 3,     /* code: interval (1.25 ms), bit 15 latency */
	BLEEV_PHY = 4,       /* code: tx PHY */
	BLEEV_DLE = 5,       /* code: tx length */
	BLEEV_SEC = 6,       /* code: level | err << 8 */
	BLEEV_DLE_REQ = 7,   /* code: return value */
	BLEEV_PHY_REQ = 8,
	BLEEV_PARAM_REQ = 9,
	BLEEV_XADV = 10,     /* code: bt_le_adv_start(), bit 14 pairing */
	BLEEV_XADV_STOP = 11,
	BLEEV_XPAIR = 12,    /* code: bt_unpair() of the Xbox identity */
	BLEEV_SAVE = 13,     /* code: settings save error */
	BLEEV_FAL = 14,      /* code: filter list error */
	BLEEV_SAVE_SLOW = 15,/* code: ms */
	BLEEV_XUNSTUCK = 16, /* code: count */
};
#ifdef CONFIG_SC26RE_DIAG
static struct
{
	uint32_t ms;
	uint8_t type, id;
	int16_t code;
} bleev[48], bleev_first[16];
static uint16_t bleev_n;
static uint8_t bleev_first_n;

void transport_ble_note(uint8_t type, uint8_t id, int code)
{
	unsigned int key = irq_lock();
	uint8_t i = (uint8_t)(bleev_n++ % ARRAY_SIZE(bleev));

	bleev[i].ms = k_uptime_get_32();
	bleev[i].type = type;
	bleev[i].id = id;
	bleev[i].code = (int16_t)CLAMP(code, INT16_MIN, INT16_MAX);
	if(bleev_first_n < ARRAY_SIZE(bleev_first))
	{
		bleev_first[bleev_first_n++] = bleev[i];
	}
	irq_unlock(key);
}

/* blocks 0..11: the last 48 events, oldest first; 12..15: the first 16 since power-on.
 * [0] events so far (max 255); per event le32 uptime ms, type, identity, le16 code */
void transport_ble_events(uint8_t n, uint8_t out[33])
{
	unsigned int key = irq_lock();
	uint16_t total = bleev_n;

	memset(out, 0, 33);
	out[0] = (uint8_t)MIN(total, 255U);
	for(uint8_t k = 0; k < 4U; k++)
	{
		uint8_t *o = &out[1 + 8 * k];
		const void *e = NULL;

		if(n < 12U)
		{
			uint8_t idx = (uint8_t)(4U * n + k);

			if(total >= 48U || idx < total)
			{
				e = &bleev[((total >= 48U ? total : 0U) + idx) % 48U];
			}
		}
		else if(n < 16U)
		{
			uint8_t f = (uint8_t)(4U * (n - 12U) + k);

			if(f < bleev_first_n)
			{
				e = &bleev_first[f];
			}
		}
		if(e != NULL)
		{
			const struct
			{
				uint32_t ms;
				uint8_t type, id;
				int16_t code;
			} *v = e;

			sys_put_le32(v->ms, &o[0]);
			o[4] = v->type;
			o[5] = v->id;
			sys_put_le16((uint16_t)v->code, &o[6]);
		}
	}
	irq_unlock(key);
}
#define BLE_NOTE(t, id, code) transport_ble_note((t), (id), (code))
#else
#define BLE_NOTE(t, id, code) ((void)(code))
#endif

extern const struct bt_gatt_service_static hog_service;

/* the Steam pad link's subscriptions (input reports 0x40 0x41 0x42 0x43 0x45) */
static uint32_t ble_conn_subscriptions(struct bt_conn *conn)
{
	static const struct
	{
		uint8_t attr;
		uint32_t bit;
	} subs[] = {
		{ VALVE_MOUSE_INPUT_ATTR, BIT(0) },   { VALVE_KEYBOARD_INPUT_ATTR, BIT(1) },
		{ VALVE_PRIMARY_INPUT_ATTR, BIT(2) }, { VALVE_BATTERY_INPUT_ATTR, BIT(3) },
		{ VALVE_BLE_STATE_INPUT_ATTR, BIT(4) },
	};
	uint32_t v = 0U;

	/* the stored subscriptions hold from the connection on; until the link is encrypted again
	 * nothing may go (as in v51.19, where they arrived with the encryption): the reports sent
	 * meanwhile were refused (keyboard reports refused, fwtest test 27) */
	if(bt_conn_get_security(conn) < BT_SECURITY_L2)
	{
		return 0U;
	}
	for(size_t i = 0; i < ARRAY_SIZE(subs); i++)
	{
		if(bt_gatt_is_subscribed(conn, &hog_service.attrs[subs[i].attr], BT_GATT_CCC_NOTIFY))
		{
			v |= subs[i].bit;
		}
	}
	return v;
}

struct ble_connection_snapshot
{
	struct bt_conn *conn;
	uint32_t subscriptions;
};

static struct ble_connection_snapshot ble_connection_snapshot_take(void)
{
	struct ble_connection_snapshot snapshot = { 0 };

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(ble_started && !ble_advertising_suspended && !ble_disconnect_pending && active_conn != NULL)
	{
		snapshot.conn = bt_conn_ref(active_conn);
		if(atomic_cas(&ble_subs_stale, 1, 0) || k_uptime_get() - ble_subs_at_ms >= 20)
		{
			uint32_t subs = ble_conn_subscriptions(active_conn);

			if(subs != ble_subscriptions)
			{
				BLE_NOTE(19, conn_id(active_conn), (int)subs); /* the Steam link's subscriptions */
			}
			ble_subscriptions = subs;
			ble_subs_at_ms = k_uptime_get();
		}
		snapshot.subscriptions = ble_subscriptions;
	}
	k_mutex_unlock(&ble_state_mutex);
	return snapshot;
}

static bool ble_conn_is_bonded(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return conn != NULL &&
	       bt_conn_get_info(conn, &info) == 0 &&
	       info.type == BT_CONN_TYPE_LE &&
	       bt_le_bond_exists(info.id, info.le.dst);
}

static bool ble_peer_is_authorized(struct bt_conn *conn)
{
	bool active;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	active =
	    ble_started && !ble_advertising_suspended && !ble_disconnect_pending && active_conn == conn;
	k_mutex_unlock(&ble_state_mutex);

	return active && ble_conn_is_bonded(conn);
}

static ssize_t read_static(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset)
{
	size_t size = 1;

	if(attr->user_data == valve_ble_hid_report_map)
	{
		if(conn_is_xbox(conn))
		{
			/* the Xbox pad's link: the Xbox Wireless Controller's report map */
			return bt_gatt_attr_read(conn, attr, buf, len, offset, ble_xbox_report_map,
			                         ble_xbox_report_map_size);
		}
		size = sizeof(valve_ble_hid_report_map);
	}
	else if(attr->user_data == &hids_info)
	{
		size = sizeof(hids_info);
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data, size);
}

static ssize_t read_report_impl(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset)
{
	struct valve_report *report = attr->user_data;

	if(conn_is_xbox(conn))
	{
		/* the Xbox pad: report 0x42's characteristic carries its input report 1, 0x80's its
		 * output report 3; the others are not in its report map */
		if(report == &input_42)
		{
			return bt_gatt_attr_read(conn, attr, buf, len, offset, xbox_in, sizeof(xbox_in));
		}
		if(report == &output_80)
		{
			return bt_gatt_attr_read(conn, attr, buf, len, offset, xbox_out, sizeof(xbox_out));
		}
		if(report == &feature_01)
		{
			return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
		}
		return bt_gatt_attr_read(conn, attr, buf, len, offset, report->data, 0);
	}
	if(report == &feature_01 && !ble_peer_is_authorized(conn))
	{
		return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, report->data, report->size);
}

static ssize_t read_report_ref(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                               uint16_t len, uint16_t offset)
{
	const struct valve_report *report = attr->user_data;

	if(conn_is_xbox(conn) && (report == &input_42 || report == &output_80))
	{
		const uint8_t ref[2] = { report == &input_42 ? BLE_XBOX_IN_ID : BLE_XBOX_OUT_ID,
		                         report->type };

		return bt_gatt_attr_read(conn, attr, buf, len, offset, ref, sizeof(ref));
	}
	return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data, 2);
}

static void handle_output_report(const struct valve_report *report)
{
	int err = haptics_handle_output_report(report->id, report->data, report->size);

	if(err && err != -ENOTSUP && err != -ENODEV && err != -EBUSY)
	{
		LOG_WRN("BLE output report 0x%02x rejected: %d", report->id, err);
	}
}

static ssize_t write_report_impl(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
                            uint16_t len, uint16_t offset, uint8_t flags)
{
	struct valve_report *report = attr->user_data;
	bool feature = report->type == HIDS_FEATURE;

	if(conn_is_xbox(conn))
	{
		uint8_t big, small;

		/* the Xbox pad's link: only its rumble (output report 3) */
		if(report != &output_80)
		{
			return BT_GATT_ERR(BT_ATT_ERR_WRITE_NOT_PERMITTED);
		}
		if(offset != 0U || len != BLE_XBOX_OUT_SIZE)
		{
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		memcpy(xbox_out, buf, len);
		xbox_rumble_n++;
		ble_xbox_rumble(xbox_out, &big, &small);
		/* the same rumble again (Windows repeats it) is not played again */
		if(big != xbox_rumble_last[0] || small != xbox_rumble_last[1] ||
		   ((big | small) != 0U && !xbox_rumbling))
		{
			xbox_rumble_last[0] = big;
			xbox_rumble_last[1] = small;
			xbox_rumbling = (big | small) != 0U;
			haptics_xinput_rumble(big, small);
		}
		return len;
	}
	if(feature && !ble_peer_is_authorized(conn))
	{
		return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
	}

	if(flags & (BT_GATT_WRITE_FLAG_PREPARE | BT_GATT_WRITE_FLAG_EXECUTE))
	{
		return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
	}
	if(offset != 0U)
	{
		LOG_WRN("reject: rpt=0x%02x offset=%u", report->id, offset);
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if((feature && (len == 0U || len > report->size)) || (!feature && len != report->size))
	{
		LOG_WRN("reject: rpt=0x%02x len=%u expected%s=%u", report->id, len, feature ? "<" : "",
		        report->size);
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	if(feature)
	{
		const uint8_t *request = buf;

		LOG_DBG("direct feature request: opcode 0x%02x, length %u", request[0], len);
		LOG_HEXDUMP_DBG(request, MIN(len, 40), "feature request");
		if(!valve_feature_take_heartbeat(buf, len))
		{
			valve_feature_respond(VALVE_FEATURE_LINK_BLE, buf, len, feature_01.data,
			                      sizeof(feature_01.data));
		}
		return len;
	}

	memcpy(report->data, buf, len);
	handle_output_report(report);
	return len;
}

/* diagnostic: every error answer to the PC, with the attribute and the link (test 26) */
#define BLEEV_GATT_ERR 17 /* code: handle | att error << 12 (low 4 bits of the error kept) */
static ssize_t read_report(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset)
{
	ssize_t r = read_report_impl(conn, attr, buf, len, offset);

	if(r < 0)
	{
		BLE_NOTE(BLEEV_GATT_ERR, conn_id(conn),
		         (int)(bt_gatt_attr_get_handle(attr) | ((-r) & 0x0F) << 12));
	}
	return r;
}

static ssize_t write_report(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                            const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ssize_t r = write_report_impl(conn, attr, buf, len, offset, flags);

	if(r < 0)
	{
		BLE_NOTE(BLEEV_GATT_ERR, conn_id(conn),
		         (int)(bt_gatt_attr_get_handle(attr) | ((-r) & 0x0F) << 12));
	}
	return r;
}

static ssize_t write_byte(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
                          uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);

	if(flags & (BT_GATT_WRITE_FLAG_PREPARE | BT_GATT_WRITE_FLAG_EXECUTE))
	{
		return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
	}
	if(offset != 0)
	{
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if(len != 1)
	{
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	*(uint8_t *)attr->user_data = *(const uint8_t *)buf;
	return len;
}

static uint32_t ble_report_subscription(const struct valve_report *report)
{
	if(report == &input_40)
	{
		return BLE_SUBSCRIPTION_MOUSE;
	}
	if(report == &input_41)
	{
		return BLE_SUBSCRIPTION_KEYBOARD;
	}
	if(report == &input_42)
	{
		return BLE_SUBSCRIPTION_PRIMARY;
	}
	if(report == &input_43)
	{
		return BLE_SUBSCRIPTION_BATTERY;
	}
	if(report == &input_45)
	{
		return BLE_SUBSCRIPTION_STATE;
	}
	return 0;
}

static void input_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	struct valve_report *report = attr[-1].user_data;
	uint32_t subscription = ble_report_subscription(report);
	bool enabled = value == BT_GATT_CCC_NOTIFY;

	if(subscription != 0U)
	{
		/* any link changed: the snapshot reads the Steam link's own state again */
		atomic_set(&ble_subs_stale, 1);
	}
	if(enabled && (report == &input_40 || report == &input_41))
	{
		lizard_transport_reset();
	}
	LOG_INF("BLE report 0x%02x notifications %s", report->id, enabled ? "enabled" : "disabled");
}

#define VALVE_INPUT(report) \
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT, \
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, \
			       BT_GATT_PERM_READ_ENCRYPT, read_report, NULL, \
			       &report), \
	BT_GATT_CCC(input_ccc_changed, \
		    BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT), \
	BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ, \
			   read_report_ref, NULL, &report)

#define VALVE_OUTPUT(report) \
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT, \
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | \
				   BT_GATT_CHRC_WRITE_WITHOUT_RESP, \
			       BT_GATT_PERM_READ_ENCRYPT | \
				   BT_GATT_PERM_WRITE_ENCRYPT, \
			       read_report, write_report, &report), \
	BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ, \
			   read_report_ref, NULL, &report)

#define VALVE_OUTPUT_WNR(report) \
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT, \
			       BT_GATT_CHRC_READ | \
				   BT_GATT_CHRC_WRITE_WITHOUT_RESP, \
			       BT_GATT_PERM_READ_ENCRYPT | \
				   BT_GATT_PERM_WRITE_ENCRYPT, \
			       read_report, write_report, &report), \
	BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ, \
			   read_report_ref, NULL, &report)

#define VALVE_FEATURE(report) VALVE_OUTPUT(report)

// clang-format off
BT_GATT_SERVICE_DEFINE(hog_service,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_HIDS),
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_PROTOCOL_MODE,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT,
			       read_static, write_byte, &protocol_mode),
	VALVE_INPUT(input_40),
	VALVE_INPUT(input_41),
	VALVE_INPUT(input_42),
	VALVE_INPUT(input_43),
	VALVE_INPUT(input_44),
	VALVE_INPUT(input_45),
	VALVE_OUTPUT(output_80),
	VALVE_OUTPUT(output_81),
	VALVE_OUTPUT(output_82),
	VALVE_OUTPUT(output_83),
	VALVE_OUTPUT(output_84),
	VALVE_OUTPUT(output_85),
	VALVE_OUTPUT(output_86),
	VALVE_OUTPUT(output_87),
	VALVE_OUTPUT_WNR(output_88),
	VALVE_OUTPUT(output_89),
	VALVE_FEATURE(feature_01),
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT_MAP, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_static, NULL,
			       valve_ble_hid_report_map),
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_INFO, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_static, NULL, &hids_info),
	BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_CTRL_POINT,
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE_ENCRYPT, NULL, write_byte,
			       &control_point));
// clang-format on

/*
 * Device Information, per link: the Steam pad's link reads Valve's, the Xbox pad's Microsoft's
 * (Windows picks the Xbox driver by this VID / PID). Zephyr's DIS has one set for all links.
 */
static char dis_serial[24];

static ssize_t dis_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                        uint16_t len, uint16_t offset)
{
	const bool xbox = conn_is_xbox(conn);
	const char *str;

	switch((uintptr_t)attr->user_data)
	{
		case 1:
			str = xbox ? "Xbox Wireless Controller" : "Steam Controller";
			break;
		case 2:
			str = xbox ? "Microsoft" : "Valve Corporation";
			break;
		case 3:
		{
			uint8_t pnp[7] = { 0x02 }; /* USB vendor IDs */

			sys_put_le16(xbox ? BLE_XBOX_VID : 0x28DEU, &pnp[1]);
			sys_put_le16(xbox ? BLE_XBOX_PID : 0x1303U, &pnp[3]);
			sys_put_le16(xbox ? BLE_XBOX_VER : 0x0100U, &pnp[5]);
			return bt_gatt_attr_read(conn, attr, buf, len, offset, pnp, sizeof(pnp));
		}
		default:
			str = xbox ? "3039373130303637313034303231" : dis_serial;
			break;
	}
	return bt_gatt_attr_read(conn, attr, buf, len, offset, str, strlen(str));
}

// clang-format off
BT_GATT_SERVICE_DEFINE(dis_service,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DIS),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MODEL_NUMBER, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       dis_read, NULL, (void *)1),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_MANUFACTURER_NAME, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       dis_read, NULL, (void *)2),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_PNP_ID, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       dis_read, NULL, (void *)3),
	BT_GATT_CHARACTERISTIC(BT_UUID_DIS_SERIAL_NUMBER, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       dis_read, NULL, (void *)4));
// clang-format on

static struct valve_report *ble_lizard_report(uint8_t report_id, uint8_t *attr_index,
                                              uint32_t *subscription)
{
	switch(report_id)
	{
		case 0x40:
			*attr_index = VALVE_MOUSE_INPUT_ATTR;
			*subscription = BLE_SUBSCRIPTION_MOUSE;
			return &input_40;
		case 0x41:
			*attr_index = VALVE_KEYBOARD_INPUT_ATTR;
			*subscription = BLE_SUBSCRIPTION_KEYBOARD;
			return &input_41;
		default:
			return NULL;
	}
}

static void ble_lizard_input_queue_reset(void)
{
	struct ble_lizard_input_entry entry;

	while(k_msgq_get(&lizard_input_queue, &entry, K_NO_WAIT) == 0)
	{
	}
	/* disconnected: nothing is on its way any more (sent callbacks may never come) */
	atomic_set(&ble_state_pending, 0);
	ble_state_left_ms = k_uptime_get();
}

static int ble_lizard_input_queue_drain(struct bt_conn *conn, uint32_t subscriptions)
{
	int result = 0;

	if(!atomic_cas(&lizard_input_queue_draining, 0, 1))
	{
		return 0;
	}

	for(;;)
	{
		struct ble_lizard_input_entry entry;
		struct valve_report *report;
		uint32_t subscription = 0;
		uint8_t attr_index = 0;
		int err;

		if(k_msgq_peek(&lizard_input_queue, &entry) != 0)
		{
			break;
		}

		report = ble_lizard_report(entry.id, &attr_index, &subscription);
		if(report == NULL || entry.len != report->size || (subscriptions & subscription) == 0U)
		{
			err = -ENOTCONN;
		}
		else
		{
			struct bt_gatt_notify_params np = {
				.attr = &hog_service.attrs[attr_index],
				.data = report->data,
				.len = report->size,
				/* keys and clicks: on air starts the release spacing */
				.func = entry.state ? ble_lizard_state_tx_done : ble_tx_done,
				.user_data = (void *)(uintptr_t)atomic_get(&ble_tx_gen),
			};

			/* mouse and keyboard share the reports in flight with the pad reports and go
			 * first; with the budget used up they wait in the queue (never block the loop) */
			if(atomic_get(&ble_tx_in_flight) >= (atomic_val_t)ble_tx_depth)
			{
				blelink2_lizard_held++;
				result = -EAGAIN;
				break;
			}
			memcpy(report->data, entry.data, entry.len);
			(void)atomic_inc(&ble_tx_in_flight);
			boot_crumb(22);
			err = bt_gatt_notify_cb(conn, &np);
			boot_crumb(23);
			if(err)
			{
				(void)atomic_dec(&ble_tx_in_flight);
			}
			else
			{
				blelink2_lizard_sent++;
			}
		}

		if(err == -ENOMEM)
		{
			result = -EAGAIN;
			break;
		}

		(void)k_msgq_get(&lizard_input_queue, &entry, K_NO_WAIT);
		if(entry.state && err)
		{
			ble_state_done(); /* dropped: nothing on its way */
		}
		if(err)
		{
			result = err;
		}
		else
		{
			result = 0;
		}
	}

	atomic_clear(&lizard_input_queue_draining);
	return result;
}

static uint8_t advertising_flags;
static const struct bt_data advertising[] = {
	BT_DATA(BT_DATA_FLAGS, &advertising_flags, sizeof(advertising_flags)),
	BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE, 0xc4, 0x03),
	BT_DATA_BYTES(BT_DATA_TX_POWER, 0x06),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL),
	              BT_UUID_16_ENCODE(BT_UUID_BAS_VAL)),
	BT_DATA_BYTES(BT_DATA_MANUFACTURER_DATA, 0x5d, 0x05),
};

struct ble_filter_context
{
	size_t count;
	int err;
};

static bool ble_pairing_window_open(void)
{
	return atomic_get(&ble_pairing_allowed) != 0 && k_uptime_get() < ble_pairing_deadline_ms;
}

static void add_bond_to_filter(const struct bt_bond_info *info, void *user_data)
{
	struct ble_filter_context *context = user_data;

	if(context->err != 0)
	{
		return;
	}
	context->err = bt_le_filter_accept_list_add(&info->addr);
	if(context->err == 0)
	{
		context->count++;
	}
}

static bool ble_advertising_allowed(void)
{
	bool allowed;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	allowed = ble_started && !ble_advertising_suspended && active_conn == NULL;
	k_mutex_unlock(&ble_state_mutex);
	return allowed;
}

static int ble_start_advertising_locked(void)
{
	struct ble_filter_context filter = { 0 };
	bool pairing;
	uint32_t options = BT_LE_ADV_OPT_CONN;
	const char *device_name = bt_get_name();
	int err;

	if(!ble_advertising_allowed())
	{
		return 0;
	}
	xbox_adv_stop_locked(); /* one advertiser: the Steam pad's comes first */
	pairing = ble_pairing_window_open();

	err = bt_le_filter_accept_list_clear();
	if(err)
	{
		LOG_ERR("failed to clear BLE filter accept list: %d", err);
		return err;
	}

	if(pairing)
	{
		advertising_flags = BT_LE_AD_LIMITED | BT_LE_AD_NO_BREDR;
		LOG_INF("advertising in physical-chord pairing mode");
		if(!ble_pairing_chime_played)
		{
			ble_pairing_chime_played = true;
			(void)haptics_play_system_sound(HAPTICS_SOUND_PAIRING);
		}
	}
	else
	{
		bt_foreach_bond(ble_identity, add_bond_to_filter, &filter);
		if(filter.err)
		{
			LOG_ERR("failed to populate BLE filter accept list: %d", filter.err);
			return filter.err;
		}
		if(filter.count == 0U)
		{
			LOG_INF("BLE idle: no bond and no A+B boot pairing chord");
			return 0;
		}
		advertising_flags = BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR;
		options |= BT_LE_ADV_OPT_FILTER_CONN | BT_LE_ADV_OPT_FILTER_SCAN_REQ;
		LOG_INF("advertising to %u bonded peer(s)", (unsigned int)filter.count);
	}

	struct bt_le_adv_param adv_param =
	    BT_LE_ADV_PARAM_INIT(options, BT_GAP_ADV_FAST_INT_MIN_2, BT_GAP_ADV_FAST_INT_MAX_2, NULL);
	const struct bt_data scan_response[] = {
		BT_DATA(BT_DATA_NAME_COMPLETE, device_name, strlen(device_name)),
	};

	adv_param.id = ble_identity;
	return bt_le_adv_start(&adv_param, advertising, ARRAY_SIZE(advertising), scan_response,
	                       ARRAY_SIZE(scan_response));
}

static void ble_stop_advertising_locked(void)
{
	(void)bt_le_adv_stop();
}

static void remember_bond(const struct bt_bond_info *info, void *user_data)
{
	ARG_UNUSED(info);
	*(bool *)user_data = true;
}

static bool identity_has_bond(uint8_t id)
{
	bool has_bond = false;

	bt_foreach_bond(id, remember_bond, &has_bond);
	return has_bond;
}

/* Bluetooth slots: right = identity 1, left = identity 2 (Valve's identities; 0 is unused).
 * The boot chord picks the slot, otherwise the slot used last (sc26re/bt_slot). */
static int select_valve_identity(uint8_t *selected_id)
{
	bt_addr_le_t identities[CONFIG_BT_ID_MAX];
	size_t identity_count = ARRAY_SIZE(identities);
	uint8_t id;

	bt_id_get(identities, &identity_count);
	/* 0 unused, 1 / 2 the slots' Steam pads, 3 / 4 their Xbox pads */
	while(identity_count < XBOX_ID_BASE + 2U)
	{
		int created = bt_id_create(NULL, NULL);

		if(created < 0)
		{
			return created;
		}
		identity_count++;
	}

	id = 1U + ble_slot;
	if(!ble_slot_from_chord && !identity_has_bond(id) && identity_has_bond(3U - id))
	{
		/* a bond from before the slots (or from the stock firmware) on the other identity */
		id = 3U - id;
	}
	*selected_id = id;
	LOG_INF("Bluetooth slot %s (identity %u)", id == 1U ? "right" : "left", id);
	return 0;
}

#if defined(CONFIG_BT_SMP)
#if defined(CONFIG_BT_SMP_APP_PAIRING_ACCEPT)
static enum bt_security_err ble_pairing_accept_cb(struct bt_conn *conn,
                                                  const struct bt_conn_pairing_feat *const feat)
{
	ARG_UNUSED(feat);

	bledbg_accept++;
	if(conn_is_xbox(conn))
	{
		/* the Xbox pad pairs in its own window only */
		return transport_ble_xbox_pairing() ? BT_SECURITY_ERR_SUCCESS
		                                    : BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}
	if(!ble_pairing_window_open())
	{
		bledbg_rejected++;
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}
	return BT_SECURITY_ERR_SUCCESS;
}

static const struct bt_conn_auth_cb ble_auth_cb = {
	.pairing_accept = ble_pairing_accept_cb,
};
#endif

static void ble_pairing_complete_cb(struct bt_conn *conn, bool bonded)
{
	struct bt_conn_info info;

	bledbg_complete++;
	if(conn_is_xbox(conn))
	{
		if(bonded)
		{
			atomic_set(&xbox_pairing, 0);
			(void)k_work_cancel_delayable(&xbox_pairing_expiry_work);
			(void)haptics_play_system_sound(HAPTICS_SOUND_PAIRED);
		}
		return;
	}

	if(bt_conn_get_info(conn, &info) == 0)
	{
		LOG_DBG("pairing complete: id=%u bonded=%u", info.id, bonded);
	}
	else
	{
		LOG_DBG("pairing complete: bonded=%u", bonded);
	}
	if(bonded)
	{
		atomic_clear(&ble_pairing_allowed);
		(void)k_work_cancel_delayable(&ble_pairing_expiry_work);
		LOG_INF("BLE pairing complete; future connections restricted to bonds");
		(void)haptics_play_system_sound(HAPTICS_SOUND_PAIRED);
	}
}

static void ble_pairing_failed_cb(struct bt_conn *conn, enum bt_security_err reason)
{
	BLE_NOTE(18, conn_id(conn), reason); /* pairing failed */
	struct bt_conn_info info;

	bledbg_failed++;
	bledbg_last_reason = (uint8_t)reason;

	if(bt_conn_get_info(conn, &info) == 0)
	{
		LOG_WRN("pairing failed: id=%u reason=%u (%s)", info.id, reason,
		        bt_security_err_to_str(reason));
	}
	else
	{
		LOG_WRN("pairing failed: reason=%u (%s)", reason, bt_security_err_to_str(reason));
	}
}

static struct bt_conn_auth_info_cb ble_auth_info_cb = {
	.pairing_complete = ble_pairing_complete_cb,
	.pairing_failed = ble_pairing_failed_cb,
};

static int register_auth_callbacks(void)
{
	static bool auth_registered;
	static bool auth_info_registered;
	int err;

#if defined(CONFIG_BT_SMP_APP_PAIRING_ACCEPT)
	if(!auth_registered)
	{
		err = bt_conn_auth_cb_register(&ble_auth_cb);
		if(err)
		{
			return err;
		}
		auth_registered = true;
	}
#endif

	if(!auth_info_registered)
	{
		err = bt_conn_auth_info_cb_register(&ble_auth_info_cb);
		if(err && err != -EALREADY)
		{
			return err;
		}

		auth_info_registered = true;
	}
	return 0;
}
#else
static int register_auth_callbacks(void)
{
	return 0;
}
#endif

static int set_ble_identity_strings(void)
{
	char device_name[CONFIG_BT_DEVICE_NAME_MAX + 1];
	const char *serial = valve_identity_serial(VALVE_IDENTITY_UNIT_SERIAL);
	int err;

	snprintk(device_name, sizeof(device_name), VALVE_DEVICE_NAME_PREFIX "%s", serial);
	err = bt_set_name(device_name);
	if(err)
	{
		return err;
	}

	strncpy(dis_serial, serial, sizeof(dis_serial) - 1U);

	return 0;
}

static void ble_mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
                                struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);

	if(err)
	{
		LOG_WRN("ATT MTU exchange failed: 0x%02x", err);
		return;
	}

	LOG_DBG("ATT MTU exchanged: %u", bt_gatt_get_mtu(conn));
}

static struct bt_gatt_exchange_params mtu_exchange_params = {
	.func = ble_mtu_exchange_cb,
};

static int ble_request_disconnect(struct bt_conn *conn)
{
	int err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	if(err == -ENOTCONN)
	{
		return 0;
	}
	return err;
}

static void ble_disconnect_retry_handler(struct k_work *work)
{
	struct bt_conn *conn = NULL;
	int err = 0;

	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(ble_disconnect_pending && active_conn != NULL)
	{
		conn = bt_conn_ref(active_conn);
	}
	k_mutex_unlock(&ble_state_mutex);

	if(conn != NULL)
	{
		err = ble_request_disconnect(conn);
		bt_conn_unref(conn);
	}
	k_mutex_unlock(&ble_lifecycle_mutex);

	if(err)
	{
		(void)k_work_reschedule(k_work_delayable_from_work(work),
		                        K_MSEC(BLE_DISCONNECT_RETRY_DELAY_MS));
	}
}

K_WORK_DELAYABLE_DEFINE(ble_disconnect_retry_work, ble_disconnect_retry_handler);

static void ble_disconnect_or_retry(struct bt_conn *conn)
{
	int err = ble_request_disconnect(conn);

	if(err)
	{
		LOG_WRN("BLE disconnect request failed: %d; retrying", err);
		(void)k_work_reschedule(&ble_disconnect_retry_work, K_MSEC(BLE_DISCONNECT_RETRY_DELAY_MS));
	}
}

/*
 * Request fast connection parameters as soon as a central connects.
 * The default connection interval chosen by Linux/BlueZ is typically
 * 30-50 ms, which is visibly laggy for HID input.
 */
static void ble_connected_cb(struct bt_conn *conn, uint8_t err)
{
	struct bt_conn_info info;
	struct bt_conn *old_conn = NULL;
	struct bt_conn *new_conn;
	bool accepted;

	BLE_NOTE(BLEEV_CONN, conn_id(conn), err);
	if(err)
	{
		k_mutex_lock(&ble_state_mutex, K_FOREVER);
		ble_restart_after_recycle = ble_started;
		xbox_adv_on = false; /* it may have been the Xbox pad's advertising */
		k_mutex_unlock(&ble_state_mutex);
		(void)k_work_submit(&xbox_eval_work);
		return;
	}
	if(xbox_on_connected(conn))
	{
		return; /* the Xbox pad's link */
	}

	new_conn = bt_conn_ref(conn);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	accepted = ble_started && !ble_advertising_suspended && !ble_disconnect_pending;
	if(accepted)
	{
		old_conn = active_conn;
		active_conn = new_conn;
		new_conn = NULL;
		ble_disconnect_pending = false;
		ble_restart_after_recycle = false;
	}
	else if(active_conn == NULL)
	{
		active_conn = new_conn;
		new_conn = NULL;
		ble_subscriptions = 0;
		ble_disconnect_pending = true;
	}
	k_mutex_unlock(&ble_state_mutex);

	if(!accepted)
	{
		ble_disconnect_or_retry(conn);
		if(new_conn != NULL)
		{
			bt_conn_unref(new_conn);
		}
		return;
	}
	if(old_conn != NULL)
	{
		bt_conn_unref(old_conn);
	}

	if(bt_conn_get_info(conn, &info) == 0)
	{
		LOG_INF("connected: CI=%u us (%u.%03u ms)", info.le.interval_us, info.le.interval_us / 1000,
		        info.le.interval_us % 1000);
	}

	ble_tx_reset();
	atomic_set(&ble_subs_stale, 1);
	/* 7.5 ms, 65 B packets and 2M: link_check_fn, once encryption has settled */
	int ret;

	ret = bt_gatt_exchange_mtu(conn, &mtu_exchange_params);
	if(ret)
	{
		LOG_WRN("ATT MTU exchange request failed: %d", ret);
	}
	link_check_soon();
	(void)k_work_submit(&xbox_eval_work); /* the Xbox pad may come in now */
}

static void ble_param_updated_cb(struct bt_conn *conn, uint16_t interval, uint16_t latency,
                                 uint16_t timeout)
{
	LOG_INF("conn params updated: CI=%u (%u.%02u ms) lat=%u to=%u", interval, interval * 125 / 100,
	        (interval * 125) % 100, latency, timeout);
	BLE_NOTE(BLEEV_PARAM, conn_id(conn), interval | (latency ? 0x8000 : 0));
	if(conn_is_xbox(conn) && (interval != XBOX_INTERVAL_UNITS || latency != 0U))
	{
		(void)k_work_reschedule(&xbox_fast_param_work, K_NO_WAIT);
	}
}

#if defined(CONFIG_BT_SMP)
static void ble_security_changed_cb(struct bt_conn *conn, bt_security_t level,
                                    enum bt_security_err err)
{
	struct bt_conn_info info;

	BLE_NOTE(BLEEV_SEC, conn_id(conn), level | (err << 8));
	if(!err)
	{
		link_check_soon(); /* the link's requests 1 s after the last encryption start */
	}
	if(bt_conn_get_info(conn, &info) == 0)
	{
		if(err)
		{
			LOG_WRN("security failed: id=%u level=%u err=%u (%s)", info.id, level, err,
			        bt_security_err_to_str(err));
		}
		else
		{
			LOG_DBG("security changed: id=%u level=%u", info.id, level);
		}
	}
	else if(err)
	{
		LOG_WRN("security failed: level=%u err=%u (%s)", level, err, bt_security_err_to_str(err));
	}
	else
	{
		LOG_DBG("security changed: level=%u", level);
	}
}
#endif

static void ble_disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	struct bt_conn *detached = NULL;

	LOG_INF("disconnected (reason 0x%02x)", reason);
	BLE_NOTE(BLEEV_DISC, conn_id(conn), reason);
	if(xbox_on_disconnected(conn))
	{
		return;
	}
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(active_conn == conn)
	{
		detached = active_conn;
		active_conn = NULL;
		ble_subscriptions = 0;
		ble_disconnect_pending = false;
		ble_restart_after_recycle = ble_started;
	}
	k_mutex_unlock(&ble_state_mutex);

	if(detached != NULL)
	{
		bt_conn_unref(detached);
		ble_lizard_input_queue_reset();
	}
	(void)k_work_submit(&xbox_eval_work); /* no Steam pad: no Xbox pad advertising */
}

static void ble_restart_advertising_handler(struct k_work *work)
{
	bool restart;
	bool retry;
	int err;

	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	restart = ble_started &&
	          ble_restart_after_recycle &&
	          !ble_advertising_suspended &&
	          active_conn == NULL;
	if(restart)
	{
		ble_restart_after_recycle = false;
	}
	k_mutex_unlock(&ble_state_mutex);

	if(!restart)
	{
		k_mutex_unlock(&ble_lifecycle_mutex);
		return;
	}
	err = ble_start_advertising_locked();
	if(err == -EALREADY)
	{
		err = 0;
	}
	if(err)
	{
		LOG_ERR("failed to restart BLE advertising: %d", err);
		k_mutex_lock(&ble_state_mutex, K_FOREVER);
		retry = ble_started && !ble_advertising_suspended && active_conn == NULL;
		if(retry)
		{
			ble_restart_after_recycle = true;
		}
		k_mutex_unlock(&ble_state_mutex);
	}
	else
	{
		retry = false;
	}
	k_mutex_unlock(&ble_lifecycle_mutex);

	if(retry)
	{
		(void)k_work_reschedule(k_work_delayable_from_work(work),
		                        K_MSEC(BLE_ADVERTISING_RETRY_DELAY_MS));
	}
}

K_WORK_DELAYABLE_DEFINE(ble_restart_advertising_work, ble_restart_advertising_handler);

static void ble_pairing_expiry_handler(struct k_work *work)
{
	struct bt_conn *conn = NULL;
	bool retry = false;
	int err = 0;

	ARG_UNUSED(work);

	if(!atomic_cas(&ble_pairing_allowed, 1, 0))
	{
		return;
	}
	LOG_INF("BLE pairing window expired");

	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(ble_started && !ble_advertising_suspended && active_conn != NULL)
	{
		conn = bt_conn_ref(active_conn);
	}
	k_mutex_unlock(&ble_state_mutex);

	if(conn != NULL && !ble_conn_is_bonded(conn))
	{
		k_mutex_lock(&ble_state_mutex, K_FOREVER);
		if(ble_started && !ble_advertising_suspended && active_conn == conn)
		{
			ble_disconnect_pending = true;
		}
		k_mutex_unlock(&ble_state_mutex);
		LOG_INF("disconnecting unbonded peer at pairing-window expiry");
		ble_disconnect_or_retry(conn);
	}
	else if(conn == NULL)
	{
		ble_stop_advertising_locked();
		err = ble_start_advertising_locked();
		if(err == -EALREADY)
		{
			err = 0;
		}
		if(err)
		{
			LOG_ERR("failed to enter bonded advertising after pairing expiry: %d", err);
			k_mutex_lock(&ble_state_mutex, K_FOREVER);
			retry = ble_started && !ble_advertising_suspended && active_conn == NULL;
			if(retry)
			{
				ble_restart_after_recycle = true;
			}
			k_mutex_unlock(&ble_state_mutex);
		}
	}
	if(conn != NULL)
	{
		bt_conn_unref(conn);
	}
	k_mutex_unlock(&ble_lifecycle_mutex);

	if(retry)
	{
		(void)k_work_reschedule(&ble_restart_advertising_work,
		                        K_MSEC(BLE_ADVERTISING_RETRY_DELAY_MS));
	}
}


/* ---- the Xbox pad over Bluetooth (v51.20) ---- */

static uint8_t xbox_identity(void)
{
	return (uint8_t)(ble_identity + 2U); /* 1 -> 3, 2 -> 4 */
}

static bool xbox_wanted(void)
{
	return sc26re_cfg_get(SC26RE_CFG_PAD_OUT) != 0;
}

bool transport_ble_xbox_pairing(void)
{
	return atomic_get(&xbox_pairing) != 0 && k_uptime_get() < xbox_pairing_deadline_ms;
}

bool transport_ble_xbox_connected(void)
{
	return xbox_conn != NULL;
}

bool transport_ble_xbox_ready(void)
{
	return xbox_conn != NULL && xbox_ready;
}

static const struct bt_data xbox_advertising[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
	BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE, 0xc4, 0x03),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL)),
};
static const char xbox_name[] = "Xbox Wireless Controller";

/* lifecycle mutex held */
static void xbox_adv_stop_locked(void)
{
	if(xbox_adv_on)
	{
		int err = bt_le_adv_stop();

		BLE_NOTE(BLEEV_XADV_STOP, xbox_identity(), err);
		xbox_adv_on = false;
	}
}

/* lifecycle mutex held: advertise the Xbox pad when its slot's Steam pad is connected, it is
 * not, and it is paired (to its bond only) or in its pairing window (to anyone) */
static void xbox_adv_update_locked(void)
{
	struct ble_filter_context filter = { 0 };
	const bool pairing = transport_ble_xbox_pairing();
	uint32_t options = BT_LE_ADV_OPT_CONN;
	bool steam_up, have_xbox;
	int err;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	steam_up = ble_started && !ble_advertising_suspended && !ble_disconnect_pending &&
	           active_conn != NULL;
	have_xbox = xbox_conn != NULL;
	k_mutex_unlock(&ble_state_mutex);
	if(!steam_up || have_xbox || !(pairing || xbox_wanted()))
	{
		xbox_adv_stop_locked();
		return;
	}
	if(xbox_adv_on)
	{
		return;
	}
	if(!pairing && !identity_has_bond(xbox_identity()))
	{
		return; /* checked every second: no radio command while there is nothing to do */
	}
	err = bt_le_filter_accept_list_clear();
	if(err)
	{
		BLE_NOTE(BLEEV_FAL, xbox_identity(), err);
		return;
	}
	if(!pairing)
	{
		bt_foreach_bond(xbox_identity(), add_bond_to_filter, &filter);
		if(filter.err || filter.count == 0U)
		{
			BLE_NOTE(BLEEV_FAL, xbox_identity(), filter.err);
			return;
		}
		options |= BT_LE_ADV_OPT_FILTER_CONN | BT_LE_ADV_OPT_FILTER_SCAN_REQ;
	}

	struct bt_le_adv_param param =
	    BT_LE_ADV_PARAM_INIT(options, BT_GAP_ADV_FAST_INT_MIN_2, BT_GAP_ADV_FAST_INT_MAX_2, NULL);
	const struct bt_data scan_response[] = {
		BT_DATA(BT_DATA_NAME_COMPLETE, xbox_name, sizeof(xbox_name) - 1U),
	};

	param.id = xbox_identity();
	err = bt_le_adv_start(&param, xbox_advertising, ARRAY_SIZE(xbox_advertising), scan_response,
	                      ARRAY_SIZE(scan_response));
	BLE_NOTE(BLEEV_XADV, param.id, err | (pairing ? 0x4000 : 0));
	if(err == 0)
	{
		xbox_adv_on = true;
	}
}

static void xbox_eval_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	xbox_adv_update_locked();
	k_mutex_unlock(&ble_lifecycle_mutex);
}

static void xbox_mtu_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	ARG_UNUSED(params);
}

/* the callback is required: an exchange without one crashed in the response (test 11) */
static struct bt_gatt_exchange_params xbox_mtu_params = {
	.func = xbox_mtu_done,
};

static bool xbox_on_connected(struct bt_conn *conn)
{
	bool accepted;

	if(!conn_is_xbox(conn))
	{
		return false;
	}
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	xbox_adv_on = false; /* a connection ends the advertising */
	accepted = ble_started && !ble_advertising_suspended && xbox_conn == NULL &&
	           conn_id(conn) == xbox_identity();
	if(accepted)
	{
		xbox_conn = bt_conn_ref(conn);
		(void)atomic_inc(&xbox_tx_gen);
		atomic_set(&xbox_in_flight, 0);
		xbox_ready = false;
		xbox_ready_checked_ms = 0;
		xbox_dirty = true;
	}
	k_mutex_unlock(&ble_state_mutex);
	if(!accepted)
	{
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return true;
	}
	/* 10 ms, 65 B and 2M once encryption has settled (link_check_fn) */
	(void)bt_gatt_exchange_mtu(conn, &xbox_mtu_params);
	link_check_soon();
	return true;
}

static bool xbox_on_disconnected(struct bt_conn *conn)
{
	struct bt_conn *detached = NULL;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn == conn)
	{
		detached = xbox_conn;
		xbox_conn = NULL;
		xbox_ready = false;
		atomic_set(&xbox_in_flight, 0);
	}
	k_mutex_unlock(&ble_state_mutex);
	if(detached == NULL)
	{
		return false;
	}
	bt_conn_unref(detached);
	if(xbox_rumbling)
	{
		/* the game's rumble must not stay on */
		xbox_rumbling = false;
		xbox_rumble_last[0] = xbox_rumble_last[1] = 0U;
		haptics_xinput_rumble(0, 0);
	}
	(void)k_work_submit(&xbox_eval_work);
	return true;
}

static void xbox_tx_done(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	if((uintptr_t)user_data == (uintptr_t)atomic_get(&xbox_tx_gen))
	{
		atomic_set(&xbox_in_flight, 0);
	}
}

/* the report loop: the Xbox pad's report, one in flight */
static void xbox_send(void)
{
	struct bt_conn *conn = NULL;
	uint32_t now = ble_now_us();
	int64_t now_ms = k_uptime_get();
	int err;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn != NULL)
	{
		conn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	if(conn == NULL)
	{
		xbox_ready = false;
		return;
	}
	if(!xbox_ready || now_ms - xbox_ready_checked_ms >= 20)
	{
		/* the subscription is stored with the bond and holds from the connection on; the
		 * report goes only once the link is encrypted again (test 16: 15 refusals) */
		struct bt_conn_info info;

		xbox_ready_checked_ms = now_ms;
		xbox_ready = bt_conn_get_security(conn) >= BT_SECURITY_L2 &&
		             bt_gatt_is_subscribed(conn, &hog_service.attrs[VALVE_PRIMARY_INPUT_ATTR],
		                                   BT_GATT_CCC_NOTIFY);
		if(bt_conn_get_info(conn, &info) == 0)
		{
			xbox_interval_us = info.le.interval_us;
		}
	}
	if(!xbox_ready)
	{
		goto out;
	}
	/* a completion that never came (test 13: 1 report sent, then none): after 300 ms the
	 * report goes again; a late completion carries an old generation and is ignored */
	if(atomic_get(&xbox_in_flight) != 0 && now - xbox_last_sent_us > 300000U)
	{
		(void)atomic_inc(&xbox_tx_gen);
		atomic_set(&xbox_in_flight, 0);
		xbox_dirty = true;
		xbox_unstuck++;
		BLE_NOTE(BLEEV_XUNSTUCK, xbox_identity(), (int)MIN(xbox_unstuck, 32767U));
	}
	if(atomic_get(&xbox_in_flight) != 0 || !xbox_dirty)
	{
		goto out;
	}
	/* one report per connection event: the link takes several per event, and with the sticks
	 * moving that was ~400 Xbox reports a second next to the Steam pad's ~380, which choked the
	 * PC's Bluetooth until Windows dropped the Steam link (test 25: lag after a minute of play;
	 * test 22, paced, played without lag) */
	if(now - xbox_last_sent_us < MAX(xbox_interval_us, 2500U) - 1000U)
	{
		goto out;
	}
	{
		struct bt_gatt_notify_params params = {
			.attr = &hog_service.attrs[VALVE_PRIMARY_INPUT_ATTR],
			.data = xbox_in,
			.len = sizeof(xbox_in),
			.func = xbox_tx_done,
			.user_data = (void *)(uintptr_t)atomic_get(&xbox_tx_gen),
		};

		atomic_set(&xbox_in_flight, 1);
		err = bt_gatt_notify_cb(conn, &params);
		if(err)
		{
			atomic_set(&xbox_in_flight, 0);
			xbox_fail_n++;
			xbox_notify_err = err;
		}
		else
		{
			xbox_dirty = false;
			xbox_last_sent_us = now;
			xbox_sent_n++;
		}
	}
out:
	bt_conn_unref(conn);
}

void transport_ble_set_xinput(const uint8_t rep[20])
{
	uint8_t in[BLE_XBOX_IN_SIZE];

	bt_att_nowait_thread = k_current_get();
	ble_xbox_from_xinput(rep, in);
	if(memcmp(in, xbox_in, sizeof(in)) != 0)
	{
		memcpy(xbox_in, in, sizeof(in));
		xbox_dirty = true;
	}
	xbox_send();
}

/* Windows moved the Xbox pad's link to up to 43.75 ms now and then and the pad lagged by up to
 * a second (test 5): ask for its 10 ms again, at most every 2 s */
static void xbox_fast_param_fn(struct k_work *work)
{
	static int64_t last_ms;
	const struct bt_le_conn_param fast =
	    BT_LE_CONN_PARAM_INIT(XBOX_INTERVAL_UNITS, XBOX_INTERVAL_UNITS, 0, 400);
	struct bt_conn *conn = NULL;
	int64_t now = k_uptime_get();

	if(now - last_ms < 2000)
	{
		(void)k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(2000 - (now - last_ms)));
		return;
	}
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn != NULL)
	{
		conn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	if(conn == NULL)
	{
		return;
	}
	if(bt_conn_get_security(conn) >= BT_SECURITY_L2)
	{
		last_ms = now;
		BLE_NOTE(BLEEV_PARAM_REQ, conn_id(conn), bt_conn_le_param_update(conn, &fast));
	}
	bt_conn_unref(conn);
}

/*
 * 7.5 ms (the Xbox pad 10 ms), 65 B packets and 2M, asked for 1 s after encryption has
 * settled, again every 3 s until they are there. Asked for at the connection they now and then
 * met the PC's second encryption start (key refresh) and stayed unanswered, and every later
 * procedure on both links queued behind them (tests 17-19).
 */
static uint8_t link_check_left;

static void link_check_one(struct bt_conn *conn)
{
	struct bt_conn_info info;
	uint16_t units;

	if(conn == NULL || bt_conn_get_info(conn, &info) != 0 || info.state != BT_CONN_STATE_CONNECTED ||
	   info.security.level < BT_SECURITY_L2)
	{
		return;
	}
	units = info.id >= XBOX_ID_BASE ? XBOX_INTERVAL_UNITS : 6U;
	if(info.le.interval_us != units * 1250U)
	{
		const struct bt_le_conn_param p = BT_LE_CONN_PARAM_INIT(units, units, 0, 400);

		BLE_NOTE(BLEEV_PARAM_REQ, info.id, bt_conn_le_param_update(conn, &p));
	}
	if(info.le.data_len->tx_max_len < CONFIG_BT_BUF_ACL_TX_SIZE)
	{
		const struct bt_conn_le_data_len_param dl = {
			.tx_max_len = CONFIG_BT_BUF_ACL_TX_SIZE,
			.tx_max_time = BT_GAP_DATA_TIME_MAX,
		};

		BLE_NOTE(BLEEV_DLE_REQ, info.id, bt_conn_le_data_len_update(conn, &dl));
	}
	if(info.le.phy->tx_phy != BT_GAP_LE_PHY_2M)
	{
		blelink2_phy_requests++;
		BLE_NOTE(BLEEV_PHY_REQ, info.id, bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M));
	}
}

static void link_check_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(link_check_work, link_check_fn);

static void link_check_fn(struct k_work *work)
{
	struct bt_conn *c[2] = { NULL, NULL };

	ARG_UNUSED(work);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(active_conn != NULL)
	{
		c[0] = bt_conn_ref(active_conn);
	}
	if(xbox_conn != NULL)
	{
		c[1] = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	for(int i = 0; i < 2; i++)
	{
		if(c[i] != NULL)
		{
			link_check_one(c[i]);
			bt_conn_unref(c[i]);
		}
	}
	if(link_check_left > 0U)
	{
		link_check_left--;
		(void)k_work_reschedule(&link_check_work, K_SECONDS(3));
	}
}

static void link_check_soon(void)
{
	link_check_left = 5U;
	(void)k_work_reschedule(&link_check_work, K_MSEC(1000));
}

static void xbox_pairing_expiry_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	atomic_set(&xbox_pairing, 0);
	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	xbox_adv_stop_locked();
	xbox_adv_update_locked(); /* back to its bond, if it has one */
	k_mutex_unlock(&ble_lifecycle_mutex);
}
static K_WORK_DELAYABLE_DEFINE(xbox_pairing_expiry_work, xbox_pairing_expiry_fn);

static void xbox_pair_fn(struct k_work *work)
{
	struct bt_conn *conn = NULL;

	ARG_UNUSED(work);
	/* pairing the Xbox pad asks for it: Pad output "Steam Controller" becomes "Steam + Xbox
	 * 360" (test 12 advertised nothing with Pad output left on the Steam pad only) */
	if(sc26re_cfg_get(SC26RE_CFG_PAD_OUT) == 0)
	{
		(void)sc26re_cfg_set(SC26RE_CFG_PAD_OUT, 2, true);
	}
	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn != NULL)
	{
		conn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	xbox_adv_stop_locked();
	if(conn != NULL)
	{
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
	}
	/* the slot's Xbox pad starts over: its old pairing goes (the Steam pad's stays) */
	BLE_NOTE(BLEEV_XPAIR, xbox_identity(), bt_unpair(xbox_identity(), NULL));
	xbox_pairing_deadline_ms = k_uptime_get() + XBOX_PAIRING_MS;
	atomic_set(&xbox_pairing, 1);
	(void)k_work_reschedule(&xbox_pairing_expiry_work, K_MSEC(XBOX_PAIRING_MS));
	xbox_adv_update_locked(); /* or when the Steam pad connects / the old link is gone */
	k_mutex_unlock(&ble_lifecycle_mutex);
}
static K_WORK_DEFINE(xbox_pair_work, xbox_pair_fn);

int transport_ble_xbox_pair(void)
{
	if(!ble_started)
	{
		return -ENOTCONN;
	}
	(void)k_work_submit(&xbox_pair_work);
	return 0;
}

/* sc26re/rmp_diag (xinput_diag): sent, failed (le16), rumble writes (le16) */
void transport_ble_xbox_diag(uint8_t out[6])
{
	sys_put_le16(xbox_sent_n, &out[0]);
	sys_put_le16(xbox_fail_n, &out[2]);
	sys_put_le16(xbox_rumble_n, &out[4]);
}

/* sc26re/xblink: [0] up, [1] identity, [2] tx PHY, [3] security, [4] interval us, [8] tx
 * length, [10] key size, [12] MTU, [14] in flight, [15] last notify error, [16] notify fails,
 * [20] completions recovered */
void transport_ble_xbox_link(uint8_t out[24])
{
	struct bt_conn *conn = NULL;
	struct bt_conn_info info;

	memset(out, 0, 24);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn != NULL)
	{
		conn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	if(conn != NULL)
	{
		if(bt_conn_get_info(conn, &info) == 0)
		{
			out[0] = 1U;
			out[1] = info.id;
			out[2] = info.le.phy->tx_phy;
			out[3] = (uint8_t)info.security.level;
			sys_put_le32(info.le.interval_us, &out[4]);
			sys_put_le16(info.le.data_len->tx_max_len, &out[8]);
			out[10] = info.security.enc_key_size;
		}
		sys_put_le16(bt_gatt_get_mtu(conn), &out[12]);
		bt_conn_unref(conn);
	}
	out[14] = (uint8_t)atomic_get(&xbox_in_flight);
	out[15] = (uint8_t)(int8_t)xbox_notify_err;
	sys_put_le32(xbox_fail_n, &out[16]);
	sys_put_le32(xbox_unstuck, &out[20]);
}

static void ble_recycled_cb(void)
{
	(void)k_work_reschedule(&ble_restart_advertising_work, K_NO_WAIT);
	(void)k_work_submit(&xbox_eval_work);
}

bool transport_ble_connected(void)
{
	bool connected;

	boot_crumb(30);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	boot_crumb(31);
	connected =
	    ble_started && !ble_advertising_suspended && !ble_disconnect_pending && active_conn != NULL;
	k_mutex_unlock(&ble_state_mutex);
	return connected;
}

static void ble_data_len_cb(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	BLE_NOTE(BLEEV_DLE, conn_id(conn), info->tx_max_len);
}

static void ble_phy_updated_cb(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
	BLE_NOTE(BLEEV_PHY, conn_id(conn), param->tx_phy);
	blelink2_phy_updates++;
	blelink2_last_phy = param->tx_phy;
	LOG_INF("PHY tx %u rx %u", param->tx_phy, param->rx_phy);
}

BT_CONN_CB_DEFINE(ble_conn_cbs) = {
	.connected = ble_connected_cb,
	.disconnected = ble_disconnected_cb,
	.recycled = ble_recycled_cb,
	.le_param_updated = ble_param_updated_cb,
	.le_phy_updated = ble_phy_updated_cb,
	.le_data_len_updated = ble_data_len_cb,
#if defined(CONFIG_BT_SMP)
	.security_changed = ble_security_changed_cb,
#endif
};

int transport_ble_init(void)
{
	uint8_t selected_id;
	bool retry_advertising;
	int64_t pairing_delay_ms;
	int err = 0;

	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(ble_started)
	{
		k_mutex_unlock(&ble_state_mutex);
		goto out;
	}
	if(!ble_pairing_mode_initialized)
	{
		uint8_t slot = 0U;
		bool pairing_requested = false;

		ble_slot_from_chord = hardware_take_ble_request(&slot, &pairing_requested, &xbox_pair_at_start);
		if(ble_slot_from_chord)
		{
			ble_slot = slot;
			if(sc26re_cfg_get(SC26RE_CFG_BT_SLOT) != (int16_t)slot)
			{
				(void)sc26re_cfg_set(SC26RE_CFG_BT_SLOT, (int16_t)slot, true);
			}
		}
		else
		{
			ble_slot = sc26re_cfg_get(SC26RE_CFG_BT_SLOT) != 0 ? 1U : 0U;
		}
		bledbg_chord = ble_slot_from_chord ? (pairing_requested ? 2U : 1U) : 0U;

		atomic_set(&ble_pairing_allowed, pairing_requested ? 1 : 0);
		ble_pairing_deadline_ms =
		    k_uptime_get() + (int64_t)CONFIG_BT_LIM_ADV_TIMEOUT * MSEC_PER_SEC;
		ble_pairing_mode_initialized = true;
	}
	k_mutex_unlock(&ble_state_mutex);

	valve_hid_report_map_copy_ble(valve_ble_hid_report_map, sizeof(valve_ble_hid_report_map));

	err = bt_enable(NULL);
	if(err && err != -EALREADY)
	{
		goto out;
	}

	err = register_auth_callbacks();
	if(err)
	{
		goto out;
	}

	if(IS_ENABLED(CONFIG_SETTINGS) && !ble_settings_loaded)
	{
		err = settings_load_subtree("bt");
		if(err)
		{
			LOG_ERR("failed to load Bluetooth settings: %d", err);
			goto out;
		}
		ble_settings_loaded = true;
	}

	err = set_ble_identity_strings();
	if(err)
	{
		goto out;
	}

	err = select_valve_identity(&selected_id);
	if(err)
	{
		goto out;
	}
	if(atomic_get(&ble_pairing_allowed) != 0 && !ble_slot_cleared)
	{
		ble_slot_cleared = true;
		/* Pairing mode (boot chord) starts the slot over: the bonds of the identity we
		 * advertise on are deleted. A host that forgot the pad pairs again as a new host;
		 * with its old bond still here Zephyr refuses the new pairing ("authentication
		 * requirements"), and overwriting bonds is kept off on purpose (BUILD_ASSERT above). */
		int unpair_err = bt_unpair(selected_id, NULL);

		LOG_INF("pairing mode: bonds on identity %u cleared: %d", selected_id, unpair_err);
	}

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	ble_identity = selected_id;
	ble_restart_after_recycle = false;
	ble_advertising_suspended = false;
	ble_started = true;
	k_mutex_unlock(&ble_state_mutex);
	LOG_INF("starting \"%s\" on identity %u with Valve HID map", bt_get_name(), selected_id);
	err = ble_start_advertising_locked();
	if(err == -ENOMEM)
	{
		k_mutex_lock(&ble_state_mutex, K_FOREVER);
		retry_advertising = ble_started && active_conn == NULL;
		if(retry_advertising)
		{
			ble_restart_after_recycle = true;
		}
		k_mutex_unlock(&ble_state_mutex);
		if(retry_advertising)
		{
			(void)k_work_reschedule(&ble_restart_advertising_work,
			                        K_MSEC(BLE_ADVERTISING_RETRY_DELAY_MS));
		}
		err = 0;
	}
	else if(err)
	{
		k_mutex_lock(&ble_state_mutex, K_FOREVER);
		ble_started = false;
		ble_advertising_suspended = true;
		k_mutex_unlock(&ble_state_mutex);
	}
	if(!err && atomic_get(&ble_pairing_allowed) != 0)
	{
		pairing_delay_ms = MAX(ble_pairing_deadline_ms - k_uptime_get(), 0);
		(void)k_work_reschedule(&ble_pairing_expiry_work, K_MSEC(pairing_delay_ms));
	}

out:
	k_mutex_unlock(&ble_lifecycle_mutex);
	if(!err && xbox_pair_at_start)
	{
		/* X + RB / X + LB held to the second chime: the slot's Xbox pad pairs */
		xbox_pair_at_start = false;
		(void)transport_ble_xbox_pair();
	}
	return err;
}

int transport_ble_clear_bonds(uint8_t id)
{
	struct bt_conn *conn = NULL;
	bool restart_advertising;
	int err = 0;
	int advertising_err;

	if(!IS_ENABLED(CONFIG_BT_SMP))
	{
		return -ENOTSUP;
	}

	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(!ble_started)
	{
		k_mutex_unlock(&ble_state_mutex);
		err = -ENOTCONN;
		goto out;
	}
	if(id != TRANSPORT_BLE_ID_ALL && id >= CONFIG_BT_ID_MAX)
	{
		k_mutex_unlock(&ble_state_mutex);
		err = -EINVAL;
		goto out;
	}
	ble_advertising_suspended = true;
	ble_restart_after_recycle = false;
	if(active_conn != NULL && (id == TRANSPORT_BLE_ID_ALL || id == ble_identity))
	{
		ble_disconnect_pending = true;
		conn = bt_conn_ref(active_conn);
	}
	struct bt_conn *xconn = NULL;

	/* the slot's Xbox pad goes with its Steam pad */
	if(xbox_conn != NULL && (id == TRANSPORT_BLE_ID_ALL || id == ble_identity))
	{
		xconn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	ble_stop_advertising_locked();
	xbox_adv_stop_locked();
	if(xconn != NULL)
	{
		(void)bt_conn_disconnect(xconn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(xconn);
	}
	if(id == TRANSPORT_BLE_ID_ALL)
	{
		atomic_set(&xbox_pairing, 0);
		/* every identity: the Steam pads (1, 2) and their Xbox pads (3, 4) */
		for(uint8_t valve_id = 1; valve_id < XBOX_ID_BASE + 2U; ++valve_id)
		{
			int unpair_err = bt_unpair(valve_id, NULL);

			if(unpair_err && err == 0)
			{
				err = unpair_err;
			}
		}
	}
	else
	{
		err = bt_unpair(id, NULL);
		if(id >= 1U && id < XBOX_ID_BASE)
		{
			int xerr = bt_unpair((uint8_t)(id + 2U), NULL);

			if(xerr && err == 0)
			{
				err = xerr;
			}
		}
	}
	if(conn != NULL)
	{
		ble_disconnect_or_retry(conn);
		bt_conn_unref(conn);
	}

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(ble_started)
	{
		ble_advertising_suspended = false;
	}
	restart_advertising = ble_started && active_conn == NULL;
	if(restart_advertising)
	{
		ble_restart_after_recycle = false;
	}
	k_mutex_unlock(&ble_state_mutex);
	if(restart_advertising)
	{
		advertising_err = ble_start_advertising_locked();
		if(advertising_err)
		{
			bool retry;

			k_mutex_lock(&ble_state_mutex, K_FOREVER);
			retry = ble_started && !ble_advertising_suspended && active_conn == NULL;
			if(retry)
			{
				ble_restart_after_recycle = true;
			}
			k_mutex_unlock(&ble_state_mutex);
			if(!err)
			{
				err = advertising_err;
			}
			if(retry)
			{
				(void)k_work_reschedule(&ble_restart_advertising_work,
				                        K_MSEC(BLE_ADVERTISING_RETRY_DELAY_MS));
			}
		}
	}

out:
	k_mutex_unlock(&ble_lifecycle_mutex);
	return err;
}

void transport_ble_deactivate(void)
{
	struct bt_conn *conn = NULL;

	(void)k_work_cancel_delayable(&ble_pairing_expiry_work);
	k_mutex_lock(&ble_lifecycle_mutex, K_FOREVER);
	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(!ble_started && active_conn == NULL)
	{
		k_mutex_unlock(&ble_state_mutex);
		k_mutex_unlock(&ble_lifecycle_mutex);
		return;
	}

	ble_started = false;
	ble_restart_after_recycle = false;
	ble_advertising_suspended = true;
	if(active_conn != NULL)
	{
		ble_disconnect_pending = true;
		conn = bt_conn_ref(active_conn);
	}
	k_mutex_unlock(&ble_state_mutex);

	struct bt_conn *xconn = NULL;

	k_mutex_lock(&ble_state_mutex, K_FOREVER);
	if(xbox_conn != NULL)
	{
		xconn = bt_conn_ref(xbox_conn);
	}
	k_mutex_unlock(&ble_state_mutex);
	atomic_set(&xbox_pairing, 0);
	(void)k_work_cancel_delayable(&xbox_pairing_expiry_work);
	xbox_adv_stop_locked();
	ble_stop_advertising_locked();
	if(xconn != NULL)
	{
		(void)bt_conn_disconnect(xconn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(xconn);
	}
	if(conn != NULL)
	{
		ble_disconnect_or_retry(conn);
		bt_conn_unref(conn);
	}
	ble_lizard_input_queue_reset();
	k_mutex_unlock(&ble_lifecycle_mutex);
}

static void fill_state_report(struct valve_report *state, const struct controller_report *report)
{
	triton_state_report_pack_body(state->data, state->size, input_sequence++, report,
	                              triton_state_report_timestamp_us());
	olympus_even_body(state->data, report->pad_frame_us, (uint32_t)k_ticks_to_us_floor64(k_uptime_ticks()));
}

int transport_ble_send(const struct controller_report *report)
{
	struct ble_connection_snapshot snapshot;
	int err;

	bt_att_nowait_thread = k_current_get();
	{
		/* the Xbox pad: a held report goes again; its advertising is looked at every second
		 * (Pad output changed, a bond appeared) */
		static int64_t xbox_eval_ms;
		int64_t now_ms = k_uptime_get();

		xbox_send();
		if(now_ms - xbox_eval_ms >= 1000)
		{
			xbox_eval_ms = now_ms;
			(void)k_work_submit(&xbox_eval_work);
		}
	}
	snapshot = ble_connection_snapshot_take();

	if(snapshot.conn == NULL)
	{
		return -ENOTCONN;
	}

	(void)ble_lizard_input_queue_drain(snapshot.conn, snapshot.subscriptions);

	if((snapshot.subscriptions & (BLE_SUBSCRIPTION_PRIMARY | BLE_SUBSCRIPTION_STATE)) == 0U)
	{
		if(input_no_subscription_logs < 8)
		{
			input_no_subscription_logs++;
			LOG_DBG("BLE input not sent: no 0x42/0x45 notification subscription");
		}
		bt_conn_unref(snapshot.conn);
		return -ENOTCONN;
	}

	/*
	 * Compact BLE controller-state layout:
	 *   byte 0: sequence
	 *   bytes 1-4: little-endian button bitmap
	 *   bytes 5-16: little-endian trigger and stick axes
	 *   bytes 17-28: little-endian touchpad axes and pressures
	 *   bytes 29-32: little-endian IMU timestamp in microseconds
	 *   bytes 33-38: little-endian signed accelerometer XYZ, 61 ug/LSB
	 *   bytes 39-44: little-endian signed gyro XYZ, 16.384 units/degree/s
	 *   report 0x42 only: bytes 45-52 quaternion WXYZ, Q15
	 */
	if((snapshot.subscriptions & BLE_SUBSCRIPTION_STATE) != 0U)
	{
		fill_state_report(&input_45, report);
		err = ble_notify_input(snapshot.conn, &hog_service.attrs[VALVE_BLE_STATE_INPUT_ATTR],
		                       input_45.data, input_45.size, report->buttons != ble_last_buttons);
		if(err == -EAGAIN)
		{
			bt_conn_unref(snapshot.conn);
			return -EAGAIN;
		}
		blelink_count(err);
		if(!err)
		{
			ble_last_buttons = report->buttons;
			if((blelink_ok & 0xFFU) == 1U)
			{
				blelink_note_link(snapshot.conn);
			}
		}
		if(!err)
		{
			input_45_reports_sent++;
			if(input_45_reports_sent <= 8 || (input_45_reports_sent % 512U) == 0U)
			{
				LOG_DBG("BLE report 0x45 sent #%u buttons=0x%08x seq=%u", input_45_reports_sent,
				        report->buttons, input_45.data[TRITON_STATE_SEQUENCE]);
			}
		}
		if(err && input_notify_error_logs < 8)
		{
			input_notify_error_logs++;
			LOG_WRN("BLE report 0x45 notify failed: %d", err);
		}
		bt_conn_unref(snapshot.conn);
		return err == -ENOMEM ? -EAGAIN : err;
	}

	fill_state_report(&input_42, report);
	err = ble_notify_input(snapshot.conn, &hog_service.attrs[VALVE_PRIMARY_INPUT_ATTR], input_42.data,
	                       input_42.size, report->buttons != ble_last_buttons);
	if(err == -EAGAIN)
	{
		bt_conn_unref(snapshot.conn);
		return -EAGAIN;
	}
	blelink_count(err);
	if(!err)
	{
		ble_last_buttons = report->buttons;
		if((blelink_ok & 0xFFU) == 1U)
		{
			blelink_note_link(snapshot.conn);
		}
	}

	if(!err)
	{
		input_42_reports_sent++;
		if(input_42_reports_sent <= 8 || (input_42_reports_sent % 512U) == 0U)
		{
			LOG_DBG("BLE report 0x42 sent #%u buttons=0x%08x seq=%u", input_42_reports_sent,
			        report->buttons, input_42.data[TRITON_STATE_SEQUENCE]);
		}
	}
	if(err && input_notify_error_logs < 8)
	{
		input_notify_error_logs++;
		LOG_WRN("BLE report 0x42 notify failed: %d", err);
	}
	bt_conn_unref(snapshot.conn);
	return err == -ENOMEM ? -EAGAIN : err;
}

int transport_ble_send_input_report(uint8_t report_id, const uint8_t *data, size_t len)
{
	struct ble_lizard_input_entry entry = {
		.id = report_id,
		.len = (uint8_t)len,
	};
	struct ble_connection_snapshot snapshot;
	struct valve_report *report;
	uint32_t subscription = 0;
	uint8_t attr_index = 0;
	int err;

	report = ble_lizard_report(report_id, &attr_index, &subscription);
	if(report == NULL || data == NULL || len != report->size || len > BLE_LIZARD_INPUT_MAX_SIZE)
	{
		return -EINVAL;
	}

	snapshot = ble_connection_snapshot_take();
	if(snapshot.conn == NULL || (snapshot.subscriptions & subscription) == 0U)
	{
		if(snapshot.conn != NULL)
		{
			bt_conn_unref(snapshot.conn);
		}
		return -ENOTCONN;
	}
	memcpy(entry.data, data, len);
	entry.state = report_id == 0x41 || (report_id == 0x40 && data[0] != ble_last_mouse_buttons);
	/* movement only: never let it fill the queue in front of keys and clicks
	 * (a link of a few hundred reports per second). The sender keeps the
	 * movement and adds it to its next report (remap, gyro mouse give-back). */
	if(!entry.state && k_msgq_num_used_get(&lizard_input_queue) >= 2U)
	{
		bt_conn_unref(snapshot.conn);
		return -EAGAIN;
	}
	if(entry.state)
	{
		(void)atomic_inc(&ble_state_pending);
	}

	err = k_msgq_put(&lizard_input_queue, &entry, K_NO_WAIT);
	if(err && entry.state)
	{
		(void)atomic_dec(&ble_state_pending);
	}
	else if(!err && report_id == 0x40)
	{
		ble_last_mouse_buttons = data[0];
	}
	if(err)
	{
		bt_conn_unref(snapshot.conn);
		return err == -ENOMSG ? -ENOMEM : err;
	}

	err = ble_lizard_input_queue_drain(snapshot.conn, snapshot.subscriptions);
	bt_conn_unref(snapshot.conn);
	return err == -EAGAIN ? 0 : err;
}

int transport_ble_send_battery_status(const struct controller_battery_report *report)
{
	struct ble_connection_snapshot snapshot;
	int err;

	if(!report->valid)
	{
		return -EINVAL;
	}

#if defined(CONFIG_BT_BAS)
	(void)bt_bas_set_battery_level(report->level_percent);
#endif
	snapshot = ble_connection_snapshot_take();
	if(snapshot.conn == NULL || (snapshot.subscriptions & BLE_SUBSCRIPTION_BATTERY) == 0U)
	{
		if(snapshot.conn != NULL)
		{
			bt_conn_unref(snapshot.conn);
		}
		return -ENOTCONN;
	}

	memset(input_43.data, 0, input_43.size);
	input_43.data[0] = report->charge_state;
	input_43.data[1] = report->level_percent;
	sys_put_le16(report->battery_mv, &input_43.data[2]);
	sys_put_le16(report->system_mv, &input_43.data[4]);
	sys_put_le16(report->input_mv, &input_43.data[6]);
	sys_put_le16(report->current_ma, &input_43.data[8]);
	sys_put_le16(report->input_current_ma, &input_43.data[10]);
	sys_put_le16(report->temperature_mc, &input_43.data[12]);

	err = bt_gatt_notify(snapshot.conn, &hog_service.attrs[VALVE_BATTERY_INPUT_ATTR], input_43.data,
	                     input_43.size);
	bt_conn_unref(snapshot.conn);
	return err;
}

const uint8_t *bt_pub_key_get(void); /* Zephyr host (subsys/bluetooth/host/ecc.h) */

static void bledbg_count_bond(const struct bt_bond_info *info, void *user_data)
{
	ARG_UNUSED(info);
	(*(uint8_t *)user_data)++;
}

void transport_ble_link2_debug(uint8_t out[36])
{
	memset(out, 0, 36);
	sys_put_le32(blelink2_last_interval_us, &out[0]);
	sys_put_le16(blelink2_last_tx_len, &out[4]);
	out[6] = blelink2_last_phy;
	out[7] = ble_tx_depth;
	out[8] = (uint8_t)MIN(blelink2_unstuck, 255U); /* lost completions recovered */
	out[9] = (uint8_t)atomic_get(&ble_tx_in_flight);
	out[10] = blelink2_phy_requests;
	out[11] = blelink2_phy_updates;
	sys_put_le32(blelink2_done, &out[12]);
	sys_put_le32(blelink2_paced, &out[16]);
	sys_put_le32(blelink2_full, &out[20]);
	sys_put_le32(blelink2_lizard_sent, &out[24]);
	sys_put_le32(blelink2_lizard_held, &out[28]);
	sys_put_le32(blelink2_nobuf, &out[32]);
}

void transport_ble_link_debug(uint8_t out[32])
{
	struct ble_connection_snapshot snapshot = ble_connection_snapshot_take();
	struct bt_conn_info info;

	memset(out, 0, 32);
	if(snapshot.conn != NULL)
	{
		if(bt_conn_get_info(snapshot.conn, &info) == 0)
		{
			out[0] = 1U;
			sys_put_le32(info.le.interval_us, &out[4]);
			sys_put_le16(info.le.latency, &out[8]);
			sys_put_le16(info.le.timeout, &out[10]);
			out[1] = info.le.phy->tx_phy;
			out[2] = info.le.phy->rx_phy;
			sys_put_le16(info.le.data_len->tx_max_len, &out[12]);
			sys_put_le16(info.le.data_len->rx_max_len, &out[14]);
		}
		sys_put_le16(bt_gatt_get_mtu(snapshot.conn), &out[16]);
		out[3] = (uint8_t)snapshot.subscriptions;
		bt_conn_unref(snapshot.conn);
	}
	sys_put_le32(blelink_ok, &out[18]);
	sys_put_le32(blelink_busy, &out[22]);
	sys_put_le32(blelink_err, &out[26]);
	/* the time reports were being sent (gaps over 100 ms left out), in 10 ms */
	sys_put_le16((uint16_t)MIN(blelink_active_ms / 10U, 0xFFFFU), &out[30]);
}

static int count_key(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
                     void *param)
{
	ARG_UNUSED(key);
	ARG_UNUSED(len);
	ARG_UNUSED(read_cb);
	ARG_UNUSED(cb_arg);
	(*(int *)param)++;
	return 0;
}

/* bonds as stored in flash (bt/keys), next to the ones in RAM: did the bond get saved? */
static int stored_bt_keys(void)
{
	int n = 0;

	(void)settings_load_subtree_direct("bt/keys", count_key, &n);
	return n;
}

void transport_ble_debug(uint8_t out[32])
{
	int64_t left = ble_pairing_deadline_ms - k_uptime_get();
	uint8_t bonds[3] = { 0 };

	memset(out, 0, 32);
	for(uint8_t id = 0; id < 3; ++id)
	{
		bt_foreach_bond(id, bledbg_count_bond, &bonds[id]);
	}
	out[0] = bledbg_chord;
	out[1] = atomic_get(&ble_pairing_allowed) != 0 ? 1U : 0U;
	out[2] = ble_identity;
	out[3] = bledbg_last_reason;
	out[4] = bonds[0];
	out[5] = bonds[1];
	out[6] = bonds[2];
	out[7] = (uint8_t)MIN(stored_bt_keys(), 255);
	sys_put_le32((uint32_t)(left > 0 ? left : 0), &out[8]);
	sys_put_le32(bledbg_accept, &out[12]);
	sys_put_le32(bledbg_rejected, &out[16]);
	sys_put_le32(bledbg_failed, &out[20]);
	sys_put_le32(bledbg_complete, &out[24]);
	{
		/* the pieces pairing needs: the host's own P-256 key (made once at start), random
		 * numbers for the crypto library and the system */
		uint8_t rnd[16];

		out[28] = bt_pub_key_get() != NULL ? 1U : 0U;
		out[29] = (uint8_t)(int8_t)sys_csrand_get(rnd, sizeof(rnd));
		out[30] = (uint8_t)(int8_t)psa_generate_random(rnd, sizeof(rnd));
		out[31] = (uint8_t)(int8_t)psa_crypto_init();
	}
}

bool transport_ble_pairing_window_open(void)
{
	return ble_pairing_window_open();
}
