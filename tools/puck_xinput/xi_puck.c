/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * sc26re XInput for the Steam Controller Puck (Valve PROTEUS firmware 6AC6869B).
 *
 * Loaded after Valve's firmware image and linked against its own Zephyr 4.4.0
 * functions (addresses in puck_syms.h). Valve's USB device stack is left as it
 * is; the patch only replaces the class behind the CDC ACM debug console
 * ("cdc_acm_0", interfaces 0 and 1) by:
 *   interface 0: an Xbox 360 wired controller (vendor FF/5D/01, interrupt IN + OUT)
 *   interface 1: an empty vendor interface that keeps the numbering
 * so the controller slots stay on interfaces 2..5 and the Puck's own interface
 * on 6 (Steam and SDL find them by number). A Microsoft OS 2.0 descriptor set
 * gives interface 0 the compatible ID XUSB10 (Windows' own Xbox 360 driver)
 * and interface 1 WINUSB (no "unknown device").
 *
 * Safety net (no programmer needed): a retained word counts boots that did not
 * reach SET_CONFIGURATION. After two such boots the Puck starts exactly like
 * Valve's firmware (CDC console, no XInput) until it loses power.
 *
 * Step 2 (data): the controller (sc26re) adds a report 0x70 (the 20-byte XInput report) to its
 * radio packets while the Xbox pad output is on; Valve's firmware drops report IDs it does not
 * know, this code takes 0x70 there (the first slot that sends one owns the pad until it stops for
 * a second) and sends it on interface 0. Back to that controller, as a host output report
 * (Valve's own path to the controller's haptics): 0xF7 'X' version flags big small, the game's rumble
 * and whether Windows reads the pad (flags bit 0), on a change and every 200 ms.
 *
 * Hooks in Valve's image (see patch_puck.py):
 *   - init table: the shell-on-CDC SYS_INIT entry -> xi_boot_init()
 *   - the usbd_add_descriptor() call for the USB 2.0 extension -> xi_add_desc_hook()
 *   - the libc heap ends 768 bytes lower; this code's RAM lives there
 *   - the radio report filter, at "cmp r0, #0x41": report 0x70 -> xi_tlv() (xi_tlv_tramp)
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/usb/bos.h>
#include <zephyr/usb/msos_desc.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/drivers/usb/udc.h>

#include "puck_syms.h"

#define XI_VENDOR_CODE 0x20U
#define XI_EP_MPS 32U
#define XI_BCD_DEVICE 0x04F0U /* Valve's 0x0404 -> Windows reads the new descriptors once */

/* boot guard: retained word next to the controller firmware's own (0x2001ffc8 there too),
 * outside Zephyr RAM, not cleared by Valve's firmware (it clears 0x2001ff00..0x2001ff24) */
#define XI_GUARD (*(volatile uint32_t *)0x2001ffc8u)
#define XI_GUARD_MAGIC 0x58490000u /* "XI" */
#define XI_GUARD_MASK 0xffff0000u
#define XI_GUARD_FALLBACK 0x8000u
#define XI_GUARD_ATTEMPTS 0x00ffu
#define XI_MAX_ATTEMPTS 2U
#define XI_CONFIG_TIMEOUT_MS 15000
#define XI_REPORT_ID 0x70U
#define XI_REPORT_SIZE 20U
#define XI_STATUS_ID 0xF7U
#define XI_STATUS_MAGIC 0x58U /* 'X' */
#define XI_STATUS_VERSION 1U
#define XI_OWNER_TIMEOUT_MS 1000U
#define XI_STATUS_EVERY_MS 200U
#define XI_TICK_MS 200
#define XI_LIVE_BUSY_MS 250U
#define XI_RTC1_COUNTER ((volatile uint32_t *)0x40011504u) /* 32768 Hz, 24 bits: the kernel's clock */

enum xi_mode { XI_MODE_OFF = 0, XI_MODE_ON = 1, XI_MODE_FALLBACK = 2 };

/* ---- descriptors (copied to RAM: the stack renumbers interfaces and endpoints in place) ---- */

struct xi_desc
{
	struct usb_if_descriptor if0;
	uint8_t xusb[17];
	struct usb_ep_descriptor in_ep;
	struct usb_ep_descriptor out_ep;
	struct usb_if_descriptor if1;
	struct usb_desc_header nil_desc;
} __packed;

static const struct xi_desc xi_desc_tpl = {
	.if0 = { .bLength = sizeof(struct usb_if_descriptor), .bDescriptorType = USB_DESC_INTERFACE,
	         .bInterfaceNumber = 0, .bAlternateSetting = 0, .bNumEndpoints = 2,
	         .bInterfaceClass = 0xFF, .bInterfaceSubClass = 0x5D, .bInterfaceProtocol = 0x01, .iInterface = 0 },
	.xusb = { 0x11, 0x21, 0x00, 0x01, 0x01, 0x25, 0x81, 0x14, 0x00, 0x00, 0x00, 0x00, 0x13, 0x01, 0x08, 0x00, 0x00 },
	.in_ep = { .bLength = sizeof(struct usb_ep_descriptor), .bDescriptorType = USB_DESC_ENDPOINT,
	           .bEndpointAddress = 0x81, .bmAttributes = USB_EP_TYPE_INTERRUPT,
	           .wMaxPacketSize = XI_EP_MPS, .bInterval = 1 },
	.out_ep = { .bLength = sizeof(struct usb_ep_descriptor), .bDescriptorType = USB_DESC_ENDPOINT,
	            .bEndpointAddress = 0x01, .bmAttributes = USB_EP_TYPE_INTERRUPT,
	            .wMaxPacketSize = XI_EP_MPS, .bInterval = 8 },
	.if1 = { .bLength = sizeof(struct usb_if_descriptor), .bDescriptorType = USB_DESC_INTERFACE,
	         .bInterfaceNumber = 1, .bAlternateSetting = 0, .bNumEndpoints = 0,
	         .bInterfaceClass = 0xFF, .bInterfaceSubClass = 0x00, .bInterfaceProtocol = 0x00, .iInterface = 0 },
	.nil_desc = { 0, 0 },
};

struct xi_msos
{
	struct msosv2_descriptor_set_header header;
	struct msosv2_configuration_subset_header config;
	struct msosv2_function_subset_header f0;
	struct msosv2_compatible_id id0;
	struct msosv2_function_subset_header f1;
	struct msosv2_compatible_id id1;
} __packed;

static const struct xi_msos xi_msos_tpl = {
	.header = { .wLength = sizeof(struct msosv2_descriptor_set_header),
	            .wDescriptorType = MS_OS_20_SET_HEADER_DESCRIPTOR,
	            .dwWindowsVersion = 0x06030000UL, .wTotalLength = sizeof(struct xi_msos) },
	.config = { .wLength = sizeof(struct msosv2_configuration_subset_header),
	            .wDescriptorType = MS_OS_20_SUBSET_HEADER_CONFIGURATION, .bConfigurationValue = 0,
	            .bReserved = 0, .wTotalLength = sizeof(struct xi_msos) - sizeof(struct msosv2_descriptor_set_header) },
	.f0 = { .wLength = sizeof(struct msosv2_function_subset_header), .wDescriptorType = MS_OS_20_SUBSET_HEADER_FUNCTION,
	        .bFirstInterface = 0, .bReserved = 0,
	        .wSubsetLength = sizeof(struct msosv2_function_subset_header) + sizeof(struct msosv2_compatible_id) },
	.id0 = { .wLength = sizeof(struct msosv2_compatible_id), .wDescriptorType = MS_OS_20_FEATURE_COMPATIBLE_ID,
	         .CompatibleID = { 'X', 'U', 'S', 'B', '1', '0', 0, 0 }, .SubCompatibleID = { 0 } },
	.f1 = { .wLength = sizeof(struct msosv2_function_subset_header), .wDescriptorType = MS_OS_20_SUBSET_HEADER_FUNCTION,
	        .bFirstInterface = 1, .bReserved = 0,
	        .wSubsetLength = sizeof(struct msosv2_function_subset_header) + sizeof(struct msosv2_compatible_id) },
	.id1 = { .wLength = sizeof(struct msosv2_compatible_id), .wDescriptorType = MS_OS_20_FEATURE_COMPATIBLE_ID,
	         .CompatibleID = { 'W', 'I', 'N', 'U', 'S', 'B', 0, 0 }, .SubCompatibleID = { 0 } },
};

struct xi_bos
{
	struct usb_bos_platform_descriptor platform;
	struct usb_bos_capability_msos cap;
} __packed;

static const struct xi_bos xi_bos = {
	.platform = { .bLength = sizeof(struct usb_bos_platform_descriptor) + sizeof(struct usb_bos_capability_msos),
	              .bDescriptorType = USB_DESC_DEVICE_CAPABILITY, .bDevCapabilityType = USB_BOS_CAPABILITY_PLATFORM,
	              .bReserved = 0,
	              .PlatformCapabilityUUID = { 0xDF, 0x60, 0xDD, 0xD8, 0x89, 0x45, 0xC7, 0x4C, 0x9C, 0xD2, 0x65,
	                                          0x9D, 0x9E, 0x64, 0x8A, 0x9F } },
	.cap = { .dwWindowsVersion = 0x06030000UL, .wMSOSDescriptorSetTotalLength = sizeof(struct xi_msos),
	         .bMS_VendorCode = XI_VENDOR_CODE, .bAltEnumCode = 0x00 },
};

/* ---- RAM (.bss at XI_RAM, zeroed by xi_boot_init: nothing else initialises it) ---- */

static struct
{
	volatile uint32_t *clock; /* first: the emulator test points it at its own counter */
	uint32_t mode;
	struct xi_desc desc;
	struct xi_msos msos;
	struct usbd_vreq_node vreq;
	struct usbd_desc_node bos_nd;
	struct k_work_delayable guard_work;
	struct usbd_class_data *cdata;
	volatile uint32_t enabled;
	volatile uint32_t configured;
	volatile uint32_t reset_seen;
	volatile uint32_t suspended;
	volatile uint32_t in_busy;
	uint16_t msos_reads;
	uint16_t ctrl_reqs;
	uint16_t out_reports;
	uint16_t in_reports;
	/* step 2 */
	void *owner;                      /* Valve's slot context of the controller that feeds the pad */
	uint32_t owner_ms;                /* its last report 0x70 (RTC1 count, as all *_ms here) */
	uint32_t status_ms;               /* the last status sent to it */
	uint32_t busy_ms;                 /* the IN report waiting since */
	uint32_t pending;                 /* a newer report waits for the IN endpoint */
	uint8_t rep[XI_REPORT_SIZE];      /* the pad as the controller made it */
	uint8_t sent[XI_REPORT_SIZE];     /* the last report handed to USB */
	uint8_t sent_valid;
	uint8_t rumble[2];                /* big, small (from the game) */
	uint8_t status_flags;             /* as last sent */
	uint16_t tlv_reports;
	uint16_t status_sent;
} xi;

static const uint8_t xi_vreq_codes[] = { 0x01 };
static const struct usbd_cctx_vendor_req xi_vreqs = { .reqs = xi_vreq_codes, .len = 1 };

static void xi_set_errno(int v)
{
	*(volatile int *)(P_read_tp() + PUCK_ERRNO_TLS_OFFSET) = v;
}

static size_t buf_room(const struct net_buf *buf)
{
	return buf->size - buf->len - (size_t)(buf->data - buf->__buf);
}

static void buf_add(struct net_buf *buf, const void *src, size_t len, size_t wlen)
{
	size_t n = len;

	if(n > wlen)
	{
		n = wlen;
	}
	if(n > buf_room(buf))
	{
		n = buf_room(buf);
	}
	P_net_buf_simple_add_mem(&buf->b, src, n);
}

/* RTC1 (the kernel's clock) counts 32768 per second in 24 bits and wraps after 512 s: times are
 * kept as its raw count and compared as differences modulo 2^24 */
static uint32_t xi_now_ms(void)
{
	return *xi.clock & 0x00ffffffu;
}

static uint32_t xi_ms_since(uint32_t then)
{
	return (((xi_now_ms() - then) & 0x00ffffffu) * 125U) >> 12; /* ticks * 1000 / 32768 */
}

static void xi_guard_set(uint32_t v)
{
	XI_GUARD = XI_GUARD_MAGIC | v;
}

/* ---- MS OS 2.0 descriptor set (vendor request 0x20, wIndex 7) ---- */

static int xi_msos_to_host(const struct usbd_context *const ctx, const struct usb_setup_packet *const setup,
                           struct net_buf *const buf)
{
	(void)ctx;
	if(setup->bRequest == XI_VENDOR_CODE && setup->wIndex == MS_OS_20_DESCRIPTOR_INDEX)
	{
		xi.msos_reads++;
		xi.msos.f0.bFirstInterface = xi.desc.if0.bInterfaceNumber;
		xi.msos.f1.bFirstInterface = xi.desc.if1.bInterfaceNumber;
		buf_add(buf, &xi.msos, sizeof(xi.msos), setup->wLength);
		return 0;
	}
	return -ENOTSUP;
}

/* ---- class ---- */

static int xi_submit_out(struct usbd_class_data *const c_data)
{
	struct net_buf *buf = P_usbd_ep_buf_alloc(c_data, xi.desc.out_ep.bEndpointAddress, XI_EP_MPS);

	if(buf == NULL)
	{
		return -ENOMEM;
	}
	if(P_usbd_ep_enqueue(c_data, buf) != 0)
	{
		P_net_buf_unref(buf);
		return -EIO;
	}
	return 0;
}

static bool xi_cas(volatile uint32_t *p, uint32_t from, uint32_t to)
{
	uint32_t f = from;

	return __atomic_compare_exchange_n(p, &f, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* hand the newest report to the IN endpoint, if it changed and the endpoint is free */
static void xi_kick(void)
{
	uint8_t rep[XI_REPORT_SIZE];
	struct net_buf *buf;
	unsigned int key;

	if(!xi.enabled || xi.cdata == NULL)
	{
		return;
	}
	xi.pending = 1;
	if(!xi_cas(&xi.in_busy, 0, 1))
	{
		return; /* the completion sends it */
	}
	xi.pending = 0;
	key = irq_lock();
	memcpy(rep, xi.rep, sizeof(rep));
	if(xi.sent_valid && memcmp(rep, xi.sent, sizeof(rep)) == 0)
	{
		irq_unlock(key);
		xi.in_busy = 0;
		return;
	}
	memcpy(xi.sent, rep, sizeof(rep));
	xi.sent_valid = 1;
	irq_unlock(key);
	xi.busy_ms = xi_now_ms();
	buf = P_usbd_ep_buf_alloc(xi.cdata, xi.desc.in_ep.bEndpointAddress, XI_REPORT_SIZE);
	if(buf == NULL)
	{
		xi.sent_valid = 0;
		xi.in_busy = 0;
		return;
	}
	P_net_buf_simple_add_mem(&buf->b, rep, sizeof(rep));
	if(P_usbd_ep_enqueue(xi.cdata, buf) != 0)
	{
		P_net_buf_unref(buf);
		xi.sent_valid = 0;
		xi.in_busy = 0;
	}
}

static uint8_t xi_live_flags(void)
{
	bool stuck = xi.in_busy && xi_ms_since(xi.busy_ms) > XI_LIVE_BUSY_MS;

	return (xi.enabled && !stuck) ? 1U : 0U;
}

/* to the owning controller: rumble and whether the pad is read (Valve's host output path) */
static void xi_status(bool force)
{
	void *owner = xi.owner;
	uint8_t flags = xi_live_flags();
	uint8_t msg[6];

	if(owner == NULL)
	{
		return;
	}
	if(!force && flags == xi.status_flags && xi_ms_since(xi.status_ms) < XI_STATUS_EVERY_MS)
	{
		return;
	}
	msg[0] = XI_STATUS_ID;
	msg[1] = XI_STATUS_MAGIC;
	msg[2] = XI_STATUS_VERSION;
	msg[3] = flags;
	msg[4] = xi.rumble[0];
	msg[5] = xi.rumble[1];
	xi.status_flags = flags;
	xi.status_ms = xi_now_ms();
	if(P_slot_output(owner, msg, sizeof(msg)) == 0)
	{
		xi.status_sent++;
	}
}

static void xi_rumble(uint8_t big, uint8_t small)
{
	bool changed = big != xi.rumble[0] || small != xi.rumble[1];

	xi.rumble[0] = big;
	xi.rumble[1] = small;
	xi_status(changed);
}

/* report 0x70 from a controller (radio thread), from xi_tlv_tramp */
void xi_tlv(void *slot, const uint8_t *rep, uint32_t len)
{
	unsigned int key;

	if(xi.mode != XI_MODE_ON || len < 1U + XI_REPORT_SIZE || rep[0] != XI_REPORT_ID || slot == NULL)
	{
		return;
	}
	key = irq_lock();
	if(xi.owner != NULL && xi.owner != slot && xi_ms_since(xi.owner_ms) < XI_OWNER_TIMEOUT_MS)
	{
		irq_unlock(key);
		return; /* another controller has the pad */
	}
	bool new_owner = xi.owner != slot;

	xi.owner = slot;
	xi.owner_ms = xi_now_ms();
	memcpy(xi.rep, &rep[1], XI_REPORT_SIZE);
	irq_unlock(key);
	xi.tlv_reports++;
	xi_kick();
	xi_status(new_owner);
}

#ifdef XI_DIAG
/*
 * Diagnostics build only (patch_puck_diag.py): per-second counters of the radio reports and of
 * Valve's hid_device_submit_report() (0x1d462, the call at 0xa4ac goes through xi_submit_wrap),
 * sent to the controller that sent the last report as 0xF7 'C' 1 + 9 x le16:
 * reports 0x40 / 0x42 received, handed to USB OK (0x40 / 0x42), refused, last error (positive),
 * time spent in submit (10 us units, sum and longest), other reports received.
 */
/* Valve's slot send (0x1d462): (device, report with its ID first, length), as the radio filter calls it */
#define P_hid_submit PUCK_FN(0x1d462, int (*)(const void *, const uint8_t *, uint32_t))
#define XD_DEMCR (*(volatile uint32_t *)0xE000EDFCu)
#define XD_DWT_CTRL (*(volatile uint32_t *)0xE0001000u)
#define XD_DWT_CYC (*(volatile uint32_t *)0xE0001004u)

static struct
{
	void *slot;
	uint32_t win;
	uint32_t rx40, rx42, rxo, ok40, ok42, fail, lasterr, bsum, bmax;
} xd;

static uint16_t xd_u16(uint32_t v)
{
	return v > 0xFFFFu ? 0xFFFFu : (uint16_t)v;
}

void xi_count(uint32_t id, void *slot)
{
	if(id == 0x40U)
	{
		xd.rx40++;
	}
	else if(id == 0x42U)
	{
		xd.rx42++;
	}
	else
	{
		xd.rxo++;
	}
	xd.slot = slot;
	if(xi_ms_since(xd.win) < 1000U)
	{
		return;
	}
	const uint16_t v[9] = { xd_u16(xd.rx40), xd_u16(xd.rx42), xd_u16(xd.ok40), xd_u16(xd.ok42), xd_u16(xd.fail),
	                        xd_u16(xd.lasterr), xd_u16(xd.bsum / 10U), xd_u16(xd.bmax / 10U), xd_u16(xd.rxo) };
	uint8_t msg[3 + 18];

	msg[0] = XI_STATUS_ID;
	msg[1] = 'C';
	msg[2] = 1U;
	for(unsigned int i = 0; i < 9U; i++)
	{
		msg[3 + 2 * i] = (uint8_t)v[i];
		msg[4 + 2 * i] = (uint8_t)(v[i] >> 8);
	}
	xd.win = xi_now_ms();
	xd.rx40 = xd.rx42 = xd.rxo = xd.ok40 = xd.ok42 = xd.fail = xd.bsum = xd.bmax = 0U;
	if(slot != NULL)
	{
		(void)P_slot_output(slot, msg, sizeof(msg));
	}
}

int xi_submit_wrap(const void *dev, const uint8_t *rep, uint32_t len)
{
	if((XD_DEMCR & (1U << 24)) == 0U || (XD_DWT_CTRL & 1U) == 0U)
	{
		XD_DEMCR |= 1U << 24;
		XD_DWT_CTRL |= 1U;
	}
	uint32_t t = XD_DWT_CYC;
	int r = P_hid_submit(dev, rep, len);
	uint32_t us = (XD_DWT_CYC - t) / 64U;

	if(r == 0)
	{
		if(rep[0] == 0x40U)
		{
			xd.ok40++;
		}
		else if(rep[0] == 0x42U)
		{
			xd.ok42++;
		}
	}
	else
	{
		xd.fail++;
		xd.lasterr = (uint32_t)(-r);
	}
	xd.bsum += us;
	if(us > xd.bmax)
	{
		xd.bmax = us;
	}
	return r;
}
#endif

static int xi_request(struct usbd_class_data *const c_data, struct net_buf *const buf, const int err)
{
	struct udc_buf_info *bi = (struct udc_buf_info *)net_buf_user_data(buf);
	uint8_t ep = bi->ep;

	if(ep == xi.desc.out_ep.bEndpointAddress && err == 0)
	{
		xi.out_reports++;
		if(buf->len >= 5U && buf->data[0] == 0x00U && buf->data[1] == 0x08U)
		{
			xi_rumble(buf->data[3], buf->data[4]); /* big (left), small (right) motor */
		}
	}
	P_net_buf_unref(buf);
	if(ep == xi.desc.in_ep.bEndpointAddress)
	{
		if(err == 0)
		{
			xi.in_reports++;
		}
		else
		{
			xi.sent_valid = 0; /* send it again */
		}
		xi.in_busy = 0;
		if(xi.pending)
		{
			xi_kick();
		}
	}
	else if(ep == xi.desc.out_ep.bEndpointAddress && xi.enabled && err != -ECONNABORTED)
	{
		(void)xi_submit_out(c_data);
	}
	return 0;
}

static void xi_fix_xusb(void)
{
	/* the class specific descriptor names the real endpoints (xusb22 opens the pipes it names) */
	xi.desc.xusb[6] = xi.desc.in_ep.bEndpointAddress;
	xi.desc.xusb[13] = xi.desc.out_ep.bEndpointAddress;
}

static const struct usb_desc_header *const xi_fs_desc[] = {
	(struct usb_desc_header *)&xi.desc.if0,   (struct usb_desc_header *)&xi.desc.xusb,
	(struct usb_desc_header *)&xi.desc.in_ep, (struct usb_desc_header *)&xi.desc.out_ep,
	(struct usb_desc_header *)&xi.desc.if1,   (struct usb_desc_header *)&xi.desc.nil_desc,
};

static void *xi_get_desc(struct usbd_class_data *const c_data, const enum usbd_speed speed)
{
	(void)c_data;
	(void)speed;
	xi_fix_xusb();
	return (void *)xi_fs_desc;
}

static void xi_enable(struct usbd_class_data *const c_data)
{
	xi_fix_xusb();
	xi.in_busy = 0;
	xi.enabled = 1;
	xi.sent_valid = 0;
	if(!xi.configured)
	{
		xi.configured = 1;
		xi_guard_set(0); /* enumeration worked: the next boot starts with XInput again */
		P_k_work_schedule(&xi.guard_work, K_MSEC(XI_TICK_MS)); /* now the owner tick */
	}
	(void)xi_submit_out(c_data);
	xi_kick();
}

static void xi_disable(struct usbd_class_data *const c_data)
{
	(void)c_data;
	xi.enabled = 0;
	xi.in_busy = 0; /* the stack cancels what was queued */
}

static int xi_init(struct usbd_class_data *c_data)
{
	xi.cdata = c_data;
	return 0;
}

static int xi_control_to_host(struct usbd_class_data *c_data, const struct usb_setup_packet *const setup,
                              struct net_buf *const buf)
{
	static const uint8_t caps_in[20] = { 0x00, 0x14, 0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	                                     0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	static const uint8_t caps_out[8] = { 0x00, 0x08, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00 };
	static const uint8_t dev_id[4] = { 0x26, 0x20, 0xDE, 0x28 };

	(void)c_data;
	xi.ctrl_reqs++;
	if(setup->RequestType.type == USB_REQTYPE_TYPE_VENDOR && setup->bRequest == 0x01U &&
	   setup->RequestType.recipient == USB_REQTYPE_RECIPIENT_DEVICE)
	{
		buf_add(buf, dev_id, sizeof(dev_id), setup->wLength); /* GET_DEVICE_ID */
		return 0;
	}
	if(setup->RequestType.type == USB_REQTYPE_TYPE_VENDOR && setup->bRequest == 0x01U)
	{
		if(setup->wValue == 0x0100U)
		{
			buf_add(buf, caps_in, sizeof(caps_in), setup->wLength); /* GET_CAPABILITIES inputs */
		}
		else
		{
			buf_add(buf, caps_out, sizeof(caps_out), setup->wLength); /* ... outputs */
		}
		return 0;
	}
	if(setup->RequestType.type == USB_REQTYPE_TYPE_CLASS && setup->bRequest == 0x01U)
	{
		uint8_t rep[XI_REPORT_SIZE]; /* GET_REPORT: the pad now */
		unsigned int key = irq_lock();

		memcpy(rep, xi.rep, sizeof(rep));
		irq_unlock(key);
		buf_add(buf, rep, sizeof(rep), setup->wLength);
		return 0;
	}
	xi_set_errno(-ENOTSUP);
	return 0;
}

static int xi_control_to_dev(struct usbd_class_data *c_data, const struct usb_setup_packet *const setup,
                             const struct net_buf *const buf)
{
	(void)c_data;
	xi.ctrl_reqs++;
	/* HID-style SET_REPORT (21 09): output data as on the OUT endpoint (rumble) */
	if(setup->RequestType.type == USB_REQTYPE_TYPE_CLASS && setup->bRequest == 0x09U && buf != NULL &&
	   buf->len >= 5U && buf->data[0] == 0x00U && buf->data[1] == 0x08U)
	{
		xi_rumble(buf->data[3], buf->data[4]);
	}
	return 0; /* SET_CONTROL, SET_BIND_INFO: accepted */
}

static const struct usbd_class_api xi_api = {
	.request = xi_request,
	.get_desc = xi_get_desc,
	.enable = xi_enable,
	.disable = xi_disable,
	.init = xi_init,
	.control_to_host = xi_control_to_host,
	.control_to_dev = xi_control_to_dev,
};

/* ---- boot guard ---- */

static void xi_guard_work(struct k_work *work)
{
	(void)work;
	if(xi.configured)
	{
		/* owner tick: a controller that stopped sending (off, out of range, Xbox output off)
		 * leaves the pad at rest; the live flag follows the host */
		unsigned int key = irq_lock();
		bool release = xi.owner != NULL && xi_ms_since(xi.owner_ms) >= XI_OWNER_TIMEOUT_MS;

		if(release)
		{
			xi.owner = NULL;
			memset(xi.rep, 0, sizeof(xi.rep));
			xi.rep[1] = XI_REPORT_SIZE;
		}
		irq_unlock(key);
		if(release)
		{
			xi_kick();
		}
		else
		{
			xi_status(false);
		}
		P_k_work_schedule(&xi.guard_work, K_MSEC(XI_TICK_MS));
		return;
	}
	if(xi.suspended && !xi.reset_seen)
	{
		/* bus idle since power-on (host asleep / charger): nothing to judge yet */
		P_k_work_schedule(&xi.guard_work, K_MSEC(XI_CONFIG_TIMEOUT_MS));
		return;
	}
	/* the host started enumerating (or USB never came up) but did not configure the Puck:
	 * count the attempt (done at boot) and restart; after XI_MAX_ATTEMPTS: Valve's layout */
	P_sys_reboot(SYS_REBOOT_WARM);
}

static void xi_msg_cb(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	(void)ctx;
	switch(msg->type)
	{
	case USBD_MSG_SUSPEND:
		xi.suspended = 1;
		break;
	case USBD_MSG_RESUME:
		xi.suspended = 0;
		break;
	case USBD_MSG_RESET:
		xi.suspended = 0;
		xi.reset_seen = 1;
		break;
	default:
		break;
	}
}

/* ---- entry points (addresses in the table at the start of the blob) ---- */

int xi_boot_init(void)
{
	uint32_t g = XI_GUARD;
	uint32_t attempts = 0;
	bool fallback = false;

	memset(&xi, 0, sizeof(xi));
	xi.clock = XI_RTC1_COUNTER;
	xi.rep[1] = XI_REPORT_SIZE;
	if((g & XI_GUARD_MASK) == XI_GUARD_MAGIC)
	{
		attempts = g & XI_GUARD_ATTEMPTS;
		fallback = (g & XI_GUARD_FALLBACK) != 0U;
	}
	if(fallback || attempts >= XI_MAX_ATTEMPTS)
	{
		/* Valve's firmware as it is (until the Puck loses power) */
		xi_guard_set(XI_GUARD_FALLBACK);
		xi.mode = XI_MODE_FALLBACK;
		return P_shell_uart_init();
	}
	xi_guard_set(attempts + 1U);
	xi.mode = XI_MODE_ON;
	memcpy(&xi.desc, &xi_desc_tpl, sizeof(xi.desc));
	memcpy(&xi.msos, &xi_msos_tpl, sizeof(xi.msos));

	/* the CDC ACM class instance becomes the XInput class (its name and node stay) */
	struct usbd_class_data *cd = PUCK_CDC_CLASS_DATA;

	*(const struct usbd_class_api **)&cd->api = &xi_api;
	*(const struct usbd_cctx_vendor_req **)&cd->v_reqs = &xi_vreqs;

	/* vendor request 0x20: the MS OS 2.0 descriptor set */
	*(uint8_t *)&xi.vreq.code = XI_VENDOR_CODE;
	xi.vreq.to_host = xi_msos_to_host;
	xi.vreq.to_dev = NULL;
	xi.bos_nd.bos.utype = USBD_DUT_BOS_VREQ;
	*(struct usbd_vreq_node **)&xi.bos_nd.bos.vreq_nd = &xi.vreq;
	*(const void **)&xi.bos_nd.ptr = &xi_bos;
	xi.bos_nd.bLength = sizeof(xi_bos);
	xi.bos_nd.bDescriptorType = USB_DESC_BOS;

	P_k_work_init_delayable(&xi.guard_work, xi_guard_work);
	return 0; /* the shell on the CDC console is not started */
}

int xi_add_desc_hook(struct usbd_context *ctx, struct usbd_desc_node *dn)
{
	int ret = P_usbd_add_descriptor(ctx, dn); /* Valve's USB 2.0 extension descriptor */

	if(xi.mode == XI_MODE_ON && ret == 0)
	{
		(void)P_usbd_add_descriptor(ctx, &xi.bos_nd);
		(void)P_usbd_device_set_bcd_device(ctx, XI_BCD_DEVICE);
		(void)P_usbd_msg_register_cb(ctx, xi_msg_cb);
		P_k_work_schedule(&xi.guard_work, K_MSEC(XI_CONFIG_TIMEOUT_MS));
	}
	return ret;
}

/* diagnostics for later steps: mode, flags, counters */
const void *xi_state(void)
{
	return &xi;
}

extern void xi_tlv_tramp(void);

__attribute__((section(".entry"), used)) const uintptr_t xi_entry[6] = {
	(uintptr_t)xi_boot_init, (uintptr_t)xi_add_desc_hook, (uintptr_t)xi_state, 0x58494E32u /* "XIN2" */,
	(uintptr_t)xi_tlv_tramp,
#ifdef XI_DIAG
	(uintptr_t)xi_submit_wrap
#else
	0
#endif
};
