/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Lets the newest upstream driver build on older kernels, from 6.6 on. */
#include <linux/version.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/timer.h>

#define USB_VENDOR_ID_APPLE			0x05ac
#define BT_VENDOR_ID_APPLE			0x004c
#define USB_DEVICE_ID_APPLE_MAGICMOUSE		0x030d
#define USB_DEVICE_ID_APPLE_MAGICMOUSE2		0x0269
#define USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC	0x0323
#define USB_DEVICE_ID_APPLE_MAGICTRACKPAD	0x030e
#define USB_DEVICE_ID_APPLE_MAGICTRACKPAD2	0x0265
#define USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC	0x0324

#ifndef timer_container_of
#define timer_container_of(var, timer, field) \
	container_of(timer, typeof(*var), field)
#endif
#ifndef secs_to_jiffies
#define secs_to_jiffies(s) ((s) * HZ)
#endif
#ifndef devm_kzalloc_obj
#define devm_kzalloc_obj(dev, obj) devm_kzalloc(dev, sizeof(obj), GFP_KERNEL)
#endif
#ifndef INPUT_PROP_PRESSUREPAD
#define INPUT_PROP_PRESSUREPAD 0x07
#endif
#ifndef INPUT_MT_TOTAL_FORCE
#define INPUT_MT_TOTAL_FORCE 0
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 10, 0)
#define disable_delayed_work_sync cancel_delayed_work_sync
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#define REPORT_FIXUP_CONST
#else
#define REPORT_FIXUP_CONST const
#endif

#ifndef HAVE_HID_GET_BATTERY	/* set by the Makefile */
struct hid_battery {
	int report_type, report_id, capacity, max;
};
#define hid_get_battery(hdev) \
	((hdev)->battery ? &(struct hid_battery){ \
		(hdev)->battery_report_type, (hdev)->battery_report_id, \
		(hdev)->battery_capacity, (hdev)->battery_max } : NULL)
#endif
