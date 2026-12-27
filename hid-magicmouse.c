// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Apple "Magic" Wireless Mouse driver
 *
 *   Copyright (c) 2010 Michael Poole <mdpoole@troilus.org>
 *   Copyright (c) 2010 Chase Douglas <chase.douglas@canonical.com>
 *
 *   Changed 2026 by Erik Hric: momentum scrolling, faster default scroll,
 *   adjustable middle button, two-finger desktop swipe. Based on Linux 7.4 development sources.
 */

/*
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/device.h>
#include <linux/hid.h>
#include <linux/input/mt.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "compat.h"

static bool emulate_3button = true;
module_param(emulate_3button, bool, 0644);
MODULE_PARM_DESC(emulate_3button, "Emulate a middle button");

static int middle_button_start = -150;
module_param(middle_button_start, int, 0644);
MODULE_PARM_DESC(middle_button_start, "Left edge of the middle button (surface: -1100 to 1258)");
static int middle_button_stop = +150;
module_param(middle_button_stop, int, 0644);
MODULE_PARM_DESC(middle_button_stop, "Right edge of the middle button (surface: -1100 to 1258)");

static bool emulate_scroll_wheel = true;
module_param(emulate_scroll_wheel, bool, 0644);
MODULE_PARM_DESC(emulate_scroll_wheel, "Emulate a scroll wheel");

static unsigned int scroll_speed = 48;
static int param_set_scroll_speed(const char *val,
				  const struct kernel_param *kp) {
	unsigned long speed;
	if (!val || kstrtoul(val, 0, &speed) || speed > 63)
		return -EINVAL;
	scroll_speed = speed;
	return 0;
}
module_param_call(scroll_speed, param_set_scroll_speed, param_get_uint, &scroll_speed, 0644);
MODULE_PARM_DESC(scroll_speed, "Scroll speed, value from 0 (slow) to 63 (fast)");

static bool scroll_acceleration = false;
module_param(scroll_acceleration, bool, 0644);
MODULE_PARM_DESC(scroll_acceleration, "Accelerate sequential scroll events");

static unsigned int momentum_ms = 325;
module_param(momentum_ms, uint, 0644);
MODULE_PARM_DESC(momentum_ms, "How long a flick keeps scrolling: time constant in ms, 0 = off");

static unsigned int swipe_speed = 100;
module_param(swipe_speed, uint, 0644);
MODULE_PARM_DESC(swipe_speed, "Two-finger swipe between desktops: speed in percent, 0 = off");

static bool report_undeciphered;
module_param(report_undeciphered, bool, 0644);
MODULE_PARM_DESC(report_undeciphered, "Report undeciphered multi-touch state field using a MSC_RAW event");

#define TRACKPAD2_2021_BT_VERSION 0x110
#define TRACKPAD_2024_BT_VERSION 0x314

#define TRACKPAD_REPORT_ID 0x28
#define TRACKPAD2_USB_REPORT_ID 0x02
#define TRACKPAD2_BT_REPORT_ID 0x31
#define MOUSE_REPORT_ID    0x29
#define MOUSE2_REPORT_ID   0x12
#define DOUBLE_REPORT_ID   0xf7
#define USB_BATTERY_TIMEOUT_SEC 60

/* These definitions are not precise, but they're close enough.  (Bits
 * 0x03 seem to indicate the aspect ratio of the touch, bits 0x70 seem
 * to be some kind of bit mask -- 0x20 may be a near-field reading,
 * and 0x40 is actual contact, and 0x10 may be a start/stop or change
 * indication.)
 */
#define TOUCH_STATE_MASK  0xf0
#define TOUCH_STATE_NONE  0x00
#define TOUCH_STATE_START 0x30
#define TOUCH_STATE_DRAG  0x40

/* Number of high-resolution events for each low-resolution detent. */
#define SCROLL_HR_STEPS 10
#define SCROLL_HR_MULT (120 / SCROLL_HR_STEPS)
#define SCROLL_HR_THRESHOLD 90 /* units */
#define SCROLL_ACCEL_DEFAULT 7

/* Momentum. Speeds are in high-resolution wheel units (120 = one detent) per
 * second. */
#define GLIDE_TICK_MS 8
#define GLIDE_START 240
#define GLIDE_STOP 60
#define GLIDE_MAX 24000
#define GLIDE_SAMPLES 8
#define GLIDE_WINDOW_MS 100	/* the finger's speed is measured over this */
#define GLIDE_STALE_MS 60	/* no movement for this long: the finger rested */
#define GLIDE_REPORT_MS 8	/* reports closer than this were bunched up */

/* Two fingers that move sideways together become a three-finger swipe on a
 * virtual touchpad, which is what desktops switch workspaces with. */
#define SWIPE_START 80		/* units, less than SCROLL_HR_THRESHOLD */
#define SWIPE_WINDOW_MS 300	/* they have to get that far within this time */
#define SWIPE_MOUSE_MOVE 20	/* the mouse itself moves: not a swipe */
#define PAD_FINGERS 3
#define PAD_SPREAD 600		/* between two fingers */
#define PAD_RES 45		/* units per mm, about that of the mouse */
#define PAD_MAX_X 6000
#define PAD_MAX_Y 1250

/* Touch surface information. Dimension is in hundredths of a mm, min and max
 * are in units. */
#define MOUSE_DIMENSION_X (float)9056
#define MOUSE_MIN_X -1100
#define MOUSE_MAX_X 1258
#define MOUSE_RES_X ((MOUSE_MAX_X - MOUSE_MIN_X) / (MOUSE_DIMENSION_X / 100))
#define MOUSE_DIMENSION_Y (float)5152
#define MOUSE_MIN_Y -1589
#define MOUSE_MAX_Y 2047
#define MOUSE_RES_Y ((MOUSE_MAX_Y - MOUSE_MIN_Y) / (MOUSE_DIMENSION_Y / 100))

#define TRACKPAD_DIMENSION_X (float)13000
#define TRACKPAD_MIN_X -2909
#define TRACKPAD_MAX_X 3167
#define TRACKPAD_RES_X \
	((TRACKPAD_MAX_X - TRACKPAD_MIN_X) / (TRACKPAD_DIMENSION_X / 100))
#define TRACKPAD_DIMENSION_Y (float)11000
#define TRACKPAD_MIN_Y -2456
#define TRACKPAD_MAX_Y 2565
#define TRACKPAD_RES_Y \
	((TRACKPAD_MAX_Y - TRACKPAD_MIN_Y) / (TRACKPAD_DIMENSION_Y / 100))

#define TRACKPAD2_DIMENSION_X (float)16000
#define TRACKPAD2_MIN_X -3678
#define TRACKPAD2_MAX_X 3934
#define TRACKPAD2_RES_X \
	((TRACKPAD2_MAX_X - TRACKPAD2_MIN_X) / (TRACKPAD2_DIMENSION_X / 100))
#define TRACKPAD2_DIMENSION_Y (float)11490
#define TRACKPAD2_MIN_Y -2478
#define TRACKPAD2_MAX_Y 2587
#define TRACKPAD2_RES_Y \
	((TRACKPAD2_MAX_Y - TRACKPAD2_MIN_Y) / (TRACKPAD2_DIMENSION_Y / 100))

/**
 * struct magicmouse_sc - Tracks Magic Mouse-specific data.
 * @input: Input device through which we report events.
 * @quirks: Currently unused.
 * @ntouches: Number of touches in most recent touch report.
 * @scroll_accel: Number of consecutive scroll motions.
 * @scroll_jiffies: Time of last scroll motion.
 * @touches: Most recent data for a touch, indexed by tracking ID.
 * @tracking_ids: Mapping of current touch input data to @touches.
 * @hdev: Pointer to the underlying HID device.
 * @work: Workqueue to handle initialization retry for quirky devices.
 * @battery_timer: Timer for obtaining battery level information.
 * @lock: Keeps the momentum timer out of a half-sent touch report.
 * @glide_timer: Keeps scrolling after the finger has lifted.
 * @glide: Speed of the momentum scroll, 0 when there is none.
 * @drag: Latest positions of the finger that scrolls.
 * @pad: Virtual touchpad for the desktop swipe, NULL for trackpads.
 * @swipe: Fingers on the mouse, as bit masks of their tracking IDs.
 */
struct magicmouse_sc {
	struct input_dev *input;
	unsigned long quirks;

	int ntouches;
	int scroll_accel;
	unsigned long scroll_jiffies;

	struct {
		short x;
		short y;
		short scroll_x;
		short scroll_y;
		short scroll_x_hr;
		short scroll_y_hr;
		u8 size;
		bool scroll_x_active;
		bool scroll_y_active;
	} touches[16];
	int tracking_ids[16];

	struct hid_device *hdev;
	struct delayed_work work;
	struct timer_list battery_timer;

	spinlock_t lock;
	struct timer_list glide_timer;
	struct {
		bool horizontal;
		int sign;
		int speed;
		int rest;	/* thousandths of a unit not sent yet */
		int detent;	/* units towards the next low-res event */
		ktime_t last;
	} glide;
	struct {
		int id;		/* -1: no finger scrolls */
		bool seen;	/* in the current report */
		unsigned int count;
		struct {
			ktime_t time;
			short x;
			short y;
		} samples[GLIDE_SAMPLES];
	} drag;

	struct input_dev *pad;
	struct {
		u16 down;	/* in the previous report */
		u16 active;	/* the two or more that swipe, 0: no swipe */
		u16 used;	/* swiped, so they do not scroll until they lift */
		struct {
			ktime_t since;
			short x0;
			short y0;
			short x;
		} fingers[16];
	} swipe;
};

static void magicmouse_drag_sample(struct magicmouse_sc *msc, int id, int x, int y)
{
	int i;

	if (msc->drag.id < 0) {
		msc->drag.id = id;
		msc->drag.count = 0;
	} else if (msc->drag.id != id) {
		return;
	}

	i = msc->drag.count++ % GLIDE_SAMPLES;
	msc->drag.samples[i].time = ktime_get();
	msc->drag.samples[i].x = x;
	msc->drag.samples[i].y = y;
	msc->drag.seen = true;
	msc->glide.speed = 0;
}

/* The scrolling finger has lifted: carry on at the speed it had. */
static void magicmouse_drag_end(struct magicmouse_sc *msc)
{
	unsigned int n = min_t(unsigned int, msc->drag.count, GLIDE_SAMPLES);
	unsigned int newest = msc->drag.count - 1, i, steps = 0;
	int dx = 0, dy = 0, ms = 0, move, speed;
	ktime_t now = ktime_get(), last;

	msc->drag.id = -1;
	if (!momentum_ms || n < 2)
		return;

	last = msc->drag.samples[newest % GLIDE_SAMPLES].time;
	if (ktime_ms_delta(now, last) > GLIDE_STALE_MS)
		return;

	for (i = 1; i < n; i++) {
		int a = (newest - i) % GLIDE_SAMPLES, b = newest % GLIDE_SAMPLES;
		s64 age = ktime_ms_delta(last, msc->drag.samples[a].time);

		if (age > GLIDE_WINDOW_MS)
			break;
		dx = msc->drag.samples[b].x - msc->drag.samples[a].x;
		dy = msc->drag.samples[a].y - msc->drag.samples[b].y;
		ms = age;
		steps = i;
	}
	if (!steps)
		return;
	ms = max_t(int, ms, steps * GLIDE_REPORT_MS);

	/* One axis only, so that a flick down does not drift sideways. */
	msc->glide.horizontal = abs(dx) > abs(dy);
	move = msc->glide.horizontal ? dx : dy;
	speed = abs(move) * 1000 / ms * 120 /
		((64 - (int)scroll_speed) * msc->scroll_accel);
	if (speed < GLIDE_START)
		return;

	msc->glide.sign = move < 0 ? -1 : 1;
	msc->glide.speed = min(speed, GLIDE_MAX);
	msc->glide.rest = 0;
	msc->glide.detent = 0;
	msc->glide.last = now;
	mod_timer(&msc->glide_timer, jiffies + msecs_to_jiffies(GLIDE_TICK_MS));
}

static void magicmouse_glide_tick(struct timer_list *t)
{
	struct magicmouse_sc *msc = timer_container_of(msc, t, glide_timer);
	int fade = clamp_t(int, READ_ONCE(momentum_ms), 1, 10000);
	unsigned long flags;
	int ms, units;
	ktime_t now;

	spin_lock_irqsave(&msc->lock, flags);
	if (msc->glide.speed < GLIDE_STOP)
		goto out;

	now = ktime_get();
	ms = clamp_t(s64, ktime_ms_delta(now, msc->glide.last), 0, 50);
	msc->glide.last = now;

	msc->glide.rest += msc->glide.speed * ms;
	units = msc->glide.rest / 1000;
	msc->glide.rest %= 1000;
	msc->glide.speed -= max(msc->glide.speed * ms / fade, 1);

	if (units) {
		msc->glide.detent += units;
		input_report_rel(msc->input,
				 msc->glide.horizontal ? REL_HWHEEL_HI_RES : REL_WHEEL_HI_RES,
				 msc->glide.sign * units);
		input_report_rel(msc->input,
				 msc->glide.horizontal ? REL_HWHEEL : REL_WHEEL,
				 msc->glide.sign * (msc->glide.detent / 120));
		msc->glide.detent %= 120;
		input_sync(msc->input);
	}
	mod_timer(&msc->glide_timer, jiffies + msecs_to_jiffies(GLIDE_TICK_MS));
out:
	spin_unlock_irqrestore(&msc->lock, flags);
}

static void magicmouse_pad_report(struct input_dev *pad, bool down, int x)
{
	int i;

	x = clamp(x, PAD_SPREAD - PAD_MAX_X, PAD_MAX_X - PAD_SPREAD);
	for (i = 0; i < PAD_FINGERS; i++) {
		input_mt_slot(pad, i);
		input_mt_report_slot_state(pad, MT_TOOL_FINGER, down);
		if (down) {
			input_report_abs(pad, ABS_MT_POSITION_X,
					 x + (i - 1) * PAD_SPREAD);
			input_report_abs(pad, ABS_MT_POSITION_Y, 0);
		}
	}
	input_mt_sync_frame(pad);
	input_sync(pad);
}

/* Runs before the touches of a report are turned into scrolling. */
static void magicmouse_swipe(struct magicmouse_sc *msc, u8 *tdata, int npoints,
		bool busy)
{
	unsigned int speed = min(READ_ONCE(swipe_speed), 1000U);
	unsigned long together, left = 0, right = 0;
	ktime_t now = ktime_get();
	u16 down = 0;
	int id, sum = 0;

	if (!msc->pad)
		return;

	for (; npoints > 0; npoints--, tdata += 8) {
		int state = tdata[7] & TOUCH_STATE_MASK;
		int x = (int)((u32)tdata[1] << 28 | (u32)tdata[0] << 20) >> 20;
		int y = -((int)((u32)tdata[2] << 24 | (u32)tdata[1] << 16) >> 20);
		int dx, dy;

		id = (tdata[6] << 2 | tdata[5] >> 6) & 0xf;
		if (state == TOUCH_STATE_NONE)
			continue;
		down |= BIT(id);
		if (!(msc->swipe.down & BIT(id)))
			msc->swipe.used &= ~BIT(id);
		if (state == TOUCH_STATE_DRAG)
			msc->swipe.fingers[id].x = x;
		if (msc->swipe.active)
			continue;

		if (state != TOUCH_STATE_DRAG || busy ||
		    !(msc->swipe.down & BIT(id)) ||
		    ktime_ms_delta(now, msc->swipe.fingers[id].since) > SWIPE_WINDOW_MS) {
			msc->swipe.fingers[id].since = now;
			msc->swipe.fingers[id].x0 = x;
			msc->swipe.fingers[id].y0 = y;
			continue;
		}
		dx = x - msc->swipe.fingers[id].x0;
		dy = y - msc->swipe.fingers[id].y0;
		/* A finger that scrolls up or down keeps doing that. */
		if (abs(dx) < SWIPE_START || abs(dx) < 2 * abs(dy) ||
		    msc->touches[id].scroll_y_active ||
		    msc->swipe.used & BIT(id))
			continue;
		if (dx < 0)
			left |= BIT(id);
		else
			right |= BIT(id);
	}
	msc->swipe.down = down;

	if (!msc->swipe.active) {
		together = hweight16(left) > 1 ? left : right;
		if (!speed || hweight16(together) < 2)
			return;
		msc->swipe.active = together;
		msc->drag.id = -1;
		msc->glide.speed = 0;
		/* Land first and move in the next frame, or it is a tap. */
		magicmouse_pad_report(msc->pad, true, 0);
	}

	if ((down & msc->swipe.active) != msc->swipe.active) {
		msc->swipe.active = 0;
		magicmouse_pad_report(msc->pad, false, 0);
		return;
	}

	msc->swipe.used |= down;
	together = msc->swipe.active;
	for_each_set_bit(id, &together, 16)
		sum += msc->swipe.fingers[id].x - msc->swipe.fingers[id].x0;
	magicmouse_pad_report(msc->pad, true,
			      sum / (int)hweight16(together) * (int)speed / 100);
}

static void magicmouse_create_pad(struct magicmouse_sc *msc)
{
	struct hid_device *hdev = msc->hdev;
	struct input_dev *pad = devm_input_allocate_device(&hdev->dev);

	if (!pad)
		return;

	pad->name = "Magic Mouse desktop swipe";
	pad->phys = hdev->phys;
	pad->id.bustype = hdev->bus;
	pad->id.vendor = hdev->vendor;
	pad->id.product = hdev->product;

	/* libinput expects a touchpad to have a button. It is never pressed. */
	input_set_capability(pad, EV_KEY, BTN_LEFT);
	__set_bit(INPUT_PROP_BUTTONPAD, pad->propbit);
	input_set_abs_params(pad, ABS_MT_POSITION_X, -PAD_MAX_X, PAD_MAX_X, 0, 0);
	input_set_abs_params(pad, ABS_MT_POSITION_Y, -PAD_MAX_Y, PAD_MAX_Y, 0, 0);
	input_abs_set_res(pad, ABS_MT_POSITION_X, PAD_RES);
	input_abs_set_res(pad, ABS_MT_POSITION_Y, PAD_RES);

	if (input_mt_init_slots(pad, PAD_FINGERS,
				INPUT_MT_POINTER | INPUT_MT_DROP_UNUSED) ||
	    input_register_device(pad)) {
		hid_warn(hdev, "no desktop swipe, could not add its touchpad\n");
		return;
	}
	msc->pad = pad;
}

static int magicmouse_firm_touch(struct magicmouse_sc *msc)
{
	int touch = -1;
	int ii;

	/* If there is only one "firm" touch, set touch to its
	 * tracking ID.
	 */
	for (ii = 0; ii < msc->ntouches; ii++) {
		int idx = msc->tracking_ids[ii];
		if (msc->touches[idx].size < 8) {
			/* Ignore this touch. */
		} else if (touch >= 0) {
			touch = -1;
			break;
		} else {
			touch = idx;
		}
	}

	return touch;
}

static void magicmouse_emit_buttons(struct magicmouse_sc *msc, int state)
{
	int last_state = test_bit(BTN_LEFT, msc->input->key) << 0 |
		test_bit(BTN_RIGHT, msc->input->key) << 1 |
		test_bit(BTN_MIDDLE, msc->input->key) << 2;

	if (emulate_3button) {
		int id;

		/* If some button was pressed before, keep it held
		 * down.  Otherwise, if there's exactly one firm
		 * touch, use that to override the mouse's guess.
		 */
		if (state == 0) {
			/* The button was released. */
		} else if (last_state != 0) {
			state = last_state;
		} else if ((id = magicmouse_firm_touch(msc)) >= 0) {
			int x = msc->touches[id].x;
			if (x < middle_button_start)
				state = 1;
			else if (x > middle_button_stop)
				state = 2;
			else
				state = 4;
		} /* else: we keep the mouse's guess */

		input_report_key(msc->input, BTN_MIDDLE, state & 4);
	}

	input_report_key(msc->input, BTN_LEFT, state & 1);
	input_report_key(msc->input, BTN_RIGHT, state & 2);

	if (state)
		msc->glide.speed = 0;
	if (state != last_state)
		msc->scroll_accel = SCROLL_ACCEL_DEFAULT;
}

static void magicmouse_emit_touch(struct magicmouse_sc *msc, int raw_id, u8 *tdata)
{
	struct input_dev *input = msc->input;
	int id, x, y, size, orientation, touch_major, touch_minor, state, down;
	int pressure = 0;

	if (input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC) {
		id = (tdata[6] << 2 | tdata[5] >> 6) & 0xf;
		x = (tdata[1] << 28 | tdata[0] << 20) >> 20;
		y = -((tdata[2] << 24 | tdata[1] << 16) >> 20);
		size = tdata[5] & 0x3f;
		orientation = (tdata[6] >> 2) - 32;
		touch_major = tdata[3];
		touch_minor = tdata[4];
		state = tdata[7] & TOUCH_STATE_MASK;
		down = state != TOUCH_STATE_NONE;
	} else if (input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
		   input->id.product ==
			   USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		id = tdata[8] & 0xf;
		x = (tdata[1] << 27 | tdata[0] << 19) >> 19;
		y = -((tdata[3] << 30 | tdata[2] << 22 | tdata[1] << 14) >> 19);
		size = tdata[6];
		orientation = (tdata[8] >> 5) - 4;
		touch_major = tdata[4];
		touch_minor = tdata[5];
		pressure = tdata[7];
		state = tdata[3] & 0xC0;
		down = state == 0x80;
	} else { /* USB_DEVICE_ID_APPLE_MAGICTRACKPAD */
		id = (tdata[7] << 2 | tdata[6] >> 6) & 0xf;
		x = (tdata[1] << 27 | tdata[0] << 19) >> 19;
		y = -((tdata[3] << 30 | tdata[2] << 22 | tdata[1] << 14) >> 19);
		size = tdata[6] & 0x3f;
		orientation = (tdata[7] >> 2) - 32;
		touch_major = tdata[4];
		touch_minor = tdata[5];
		state = tdata[8] & TOUCH_STATE_MASK;
		down = state != TOUCH_STATE_NONE;
	}

	/* Store tracking ID and other fields. */
	msc->tracking_ids[raw_id] = id;
	msc->touches[id].x = x;
	msc->touches[id].y = y;
	msc->touches[id].size = size;

	/* If requested, emulate a scroll wheel by detecting small
	 * vertical touch motions.
	 */
	if (emulate_scroll_wheel && !(msc->swipe.used & BIT(id)) &&
	    input->id.product != USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 &&
	    input->id.product != USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		unsigned long now = jiffies;
		int step_x = msc->touches[id].scroll_x - x;
		int step_y = msc->touches[id].scroll_y - y;
		int step_hr =
			max_t(int,
			      ((64 - (int)scroll_speed) * msc->scroll_accel) /
					SCROLL_HR_STEPS,
			      1);
		int step_x_hr = msc->touches[id].scroll_x_hr - x;
		int step_y_hr = msc->touches[id].scroll_y_hr - y;

		/* Calculate and apply the scroll motion. */
		switch (state) {
		case TOUCH_STATE_START:
			msc->glide.speed = 0;	/* a touch stops the page */
			msc->touches[id].scroll_x = x;
			msc->touches[id].scroll_y = y;
			msc->touches[id].scroll_x_hr = x;
			msc->touches[id].scroll_y_hr = y;
			msc->touches[id].scroll_x_active = false;
			msc->touches[id].scroll_y_active = false;

			/* Reset acceleration after half a second. */
			if (scroll_acceleration && time_before(now,
						msc->scroll_jiffies + HZ / 2))
				msc->scroll_accel = max_t(int,
						msc->scroll_accel - 1, 1);
			else
				msc->scroll_accel = SCROLL_ACCEL_DEFAULT;

			break;
		case TOUCH_STATE_DRAG:
			step_x /= (64 - (int)scroll_speed) * msc->scroll_accel;
			if (step_x != 0) {
				msc->touches[id].scroll_x -= step_x *
					(64 - scroll_speed) * msc->scroll_accel;
				msc->scroll_jiffies = now;
				input_report_rel(input, REL_HWHEEL, -step_x);
			}

			step_y /= (64 - (int)scroll_speed) * msc->scroll_accel;
			if (step_y != 0) {
				msc->touches[id].scroll_y -= step_y *
					(64 - scroll_speed) * msc->scroll_accel;
				msc->scroll_jiffies = now;
				input_report_rel(input, REL_WHEEL, step_y);
			}

			if (!msc->touches[id].scroll_x_active &&
			    abs(step_x_hr) > SCROLL_HR_THRESHOLD) {
				msc->touches[id].scroll_x_active = true;
				msc->touches[id].scroll_x_hr = x;
				step_x_hr = 0;
			}

			step_x_hr /= step_hr;
			if (step_x_hr != 0 &&
			    msc->touches[id].scroll_x_active) {
				msc->touches[id].scroll_x_hr -= step_x_hr *
					step_hr;
				input_report_rel(input,
						 REL_HWHEEL_HI_RES,
						 -step_x_hr * SCROLL_HR_MULT);
			}

			if (!msc->touches[id].scroll_y_active &&
			    abs(step_y_hr) > SCROLL_HR_THRESHOLD) {
				msc->touches[id].scroll_y_active = true;
				msc->touches[id].scroll_y_hr = y;
				step_y_hr = 0;
			}

			step_y_hr /= step_hr;
			if (step_y_hr != 0 &&
			    msc->touches[id].scroll_y_active) {
				msc->touches[id].scroll_y_hr -= step_y_hr *
					step_hr;
				input_report_rel(input,
						 REL_WHEEL_HI_RES,
						 step_y_hr * SCROLL_HR_MULT);
			}

			if (msc->touches[id].scroll_x_active ||
			    msc->touches[id].scroll_y_active)
				magicmouse_drag_sample(msc, id, x, y);
			break;
		}
	}

	if (down)
		msc->ntouches++;

	input_mt_slot(input, id);
	input_mt_report_slot_state(input, MT_TOOL_FINGER, down);

	/* Generate the input events for this touch. */
	if (down) {
		input_report_abs(input, ABS_MT_TOUCH_MAJOR, touch_major << 2);
		input_report_abs(input, ABS_MT_TOUCH_MINOR, touch_minor << 2);
		input_report_abs(input, ABS_MT_ORIENTATION, -orientation);
		input_report_abs(input, ABS_MT_POSITION_X, x);
		input_report_abs(input, ABS_MT_POSITION_Y, y);

		if (input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
		    input->id.product ==
			    USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC)
			input_report_abs(input, ABS_MT_PRESSURE, pressure);

		if (report_undeciphered) {
			if (input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
			    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
			    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC)
				input_event(input, EV_MSC, MSC_RAW, tdata[7]);
			else if (input->id.product !=
					 USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 &&
				 input->id.product !=
					 USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC)
				input_event(input, EV_MSC, MSC_RAW, tdata[8]);
		}
	}
}

static int __magicmouse_raw_event(struct hid_device *hdev,
		struct hid_report *report, u8 *data, int size, bool nested)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);
	struct input_dev *input = msc->input;
	int x = 0, y = 0, ii, clicks = 0, npoints;

	/*
	 * This driver also binds interfaces that hid-input does not create an
	 * input device for, so msc->input can legitimately be NULL here. Leave
	 * their reports to the generic HID paths instead of dereferencing it.
	 */
	if (!input)
		return 0;

	/* Protect against zero sized recursive calls from DOUBLE_REPORT_ID */
	if (size < 1)
		return 0;

	switch (data[0]) {
	case TRACKPAD_REPORT_ID:
	case TRACKPAD2_BT_REPORT_ID:
		/* Expect four bytes of prefix, and N*9 bytes of touch data. */
		if (size < 4 || ((size - 4) % 9) != 0)
			return 0;
		npoints = (size - 4) / 9;
		if (npoints > 15) {
			hid_warn(hdev, "invalid size value (%d) for TRACKPAD_REPORT_ID\n",
					size);
			return 0;
		}
		msc->ntouches = 0;
		for (ii = 0; ii < npoints; ii++)
			magicmouse_emit_touch(msc, ii, data + ii * 9 + 4);

		clicks = data[1];

		/* The following bits provide a device specific timestamp. They
		 * are unused here.
		 *
		 * ts = data[1] >> 6 | data[2] << 2 | data[3] << 10;
		 */
		break;
	case TRACKPAD2_USB_REPORT_ID:
		/* Expect twelve bytes of prefix and N*9 bytes of touch data. */
		if (size < 12 || ((size - 12) % 9) != 0)
			return 0;
		npoints = (size - 12) / 9;
		if (npoints > 15) {
			hid_warn(hdev, "invalid size value (%d) for TRACKPAD2_USB_REPORT_ID\n",
					size);
			return 0;
		}
		msc->ntouches = 0;
		for (ii = 0; ii < npoints; ii++)
			magicmouse_emit_touch(msc, ii, data + ii * 9 + 12);

		clicks = data[1];
		break;
	case MOUSE_REPORT_ID:
		/* Expect six bytes of prefix, and N*8 bytes of touch data. */
		if (size < 6 || ((size - 6) % 8) != 0)
			return 0;
		npoints = (size - 6) / 8;
		if (npoints > 15) {
			hid_warn(hdev, "invalid size value (%d) for MOUSE_REPORT_ID\n",
					size);
			return 0;
		}
		x = (int)(((data[3] & 0x0c) << 28) | (data[1] << 22)) >> 22;
		y = (int)(((data[3] & 0x30) << 26) | (data[2] << 22)) >> 22;
		clicks = data[3];

		magicmouse_swipe(msc, data + 6, npoints, clicks & 3 ||
				 abs(x) + abs(y) > SWIPE_MOUSE_MOVE);
		msc->ntouches = 0;
		for (ii = 0; ii < npoints; ii++)
			magicmouse_emit_touch(msc, ii, data + ii * 8 + 6);

		/* The following bits provide a device specific timestamp. They
		 * are unused here.
		 *
		 * ts = data[3] >> 6 | data[4] << 2 | data[5] << 10;
		 */
		break;
	case MOUSE2_REPORT_ID:
		/* Size is either 8 or (14 + 8 * N) */
		if (size != 8 && (size < 14 || (size - 14) % 8 != 0))
			return 0;
		npoints = (size - 14) / 8;
		if (npoints > 15) {
			hid_warn(hdev, "invalid size value (%d) for MOUSE2_REPORT_ID\n",
					size);
			return 0;
		}
		x = (int)((data[3] << 24) | (data[2] << 16)) >> 16;
		y = (int)((data[5] << 24) | (data[4] << 16)) >> 16;
		clicks = data[1];

		magicmouse_swipe(msc, data + 14, npoints, clicks & 3 ||
				 abs(x) + abs(y) > SWIPE_MOUSE_MOVE);
		msc->ntouches = 0;
		for (ii = 0; ii < npoints; ii++)
			magicmouse_emit_touch(msc, ii, data + ii * 8 + 14);

		/* The following bits provide a device specific timestamp. They
		 * are unused here.
		 *
		 * ts = data[11] >> 6 | data[12] << 2 | data[13] << 10;
		 */
		break;
	case DOUBLE_REPORT_ID:
		/* Sometimes the trackpad sends two touch reports in one
		 * packet.
		 */

		/*
		 * A double report only ever wraps two normal reports, so it is
		 * never nested. Refuse to recurse a second time; otherwise a
		 * malicious device could chain DOUBLE_REPORT_ID packets to drive
		 * unbounded recursion and overflow the kernel stack.
		 */
		if (nested)
			return 0;

		/* Ensure that we have at least 2 elements (report type and size) */
		if (size < 2)
			return 0;

		if (size < data[1] + 2) {
			hid_warn(hdev,
				 "received report length (%d) was smaller than specified (%d)",
				 size, data[1] + 2);
			return 0;
		}

		__magicmouse_raw_event(hdev, report, data + 2, data[1], true);
		__magicmouse_raw_event(hdev, report, data + 2 + data[1],
			size - 2 - data[1], true);
		return 0;
	default:
		return 0;
	}

	if (input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC) {
		if (msc->drag.id >= 0 && !msc->drag.seen)
			magicmouse_drag_end(msc);
		msc->drag.seen = false;

		magicmouse_emit_buttons(msc, clicks & 3);
		input_report_rel(input, REL_X, x);
		input_report_rel(input, REL_Y, y);
	} else if (input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
		   input->id.product ==
			   USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		input_mt_sync_frame(input);
		input_report_key(input, BTN_MOUSE, clicks & 1);
	} else { /* USB_DEVICE_ID_APPLE_MAGICTRACKPAD */
		input_report_key(input, BTN_MOUSE, clicks & 1);
		input_mt_report_pointer_emulation(input, true);
	}

	input_sync(input);
	return 1;
}

static int magicmouse_raw_event(struct hid_device *hdev,
		struct hid_report *report, u8 *data, int size)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&msc->lock, flags);
	ret = __magicmouse_raw_event(hdev, report, data, size, false);
	spin_unlock_irqrestore(&msc->lock, flags);
	return ret;
}

static int magicmouse_event(struct hid_device *hdev, struct hid_field *field,
		struct hid_usage *usage, __s32 value)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);

	if (!msc || !msc->input)
		return 0;

	if ((msc->input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	     msc->input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC) &&
	    field->report->id == MOUSE2_REPORT_ID) {
		/*
		 * magic_mouse_raw_event has done all the work. Skip hidinput.
		 *
		 * Specifically, hidinput may modify BTN_LEFT and BTN_RIGHT,
		 * breaking emulate_3button.
		 */
		return 1;
	}
	return 0;
}

static int magicmouse_setup_input(struct input_dev *input, struct hid_device *hdev)
{
	int error;
	int mt_flags = 0;

	__set_bit(EV_KEY, input->evbit);

	if (input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC) {
		__set_bit(BTN_LEFT, input->keybit);
		__set_bit(BTN_RIGHT, input->keybit);
		if (emulate_3button)
			__set_bit(BTN_MIDDLE, input->keybit);

		__set_bit(EV_REL, input->evbit);
		__set_bit(REL_X, input->relbit);
		__set_bit(REL_Y, input->relbit);
		if (emulate_scroll_wheel) {
			__set_bit(REL_WHEEL, input->relbit);
			__set_bit(REL_HWHEEL, input->relbit);
			__set_bit(REL_WHEEL_HI_RES, input->relbit);
			__set_bit(REL_HWHEEL_HI_RES, input->relbit);
		}
	} else if (input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
		   input->id.product ==
			   USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		/* If the trackpad has been connected to a Mac, the name is
		 * automatically personalized, e.g., "José Expósito's Trackpad".
		 * When connected through Bluetooth, the personalized name is
		 * reported, however, when connected through USB the generic
		 * name is reported.
		 * Set the device name to ensure the same driver settings get
		 * loaded, whether connected through bluetooth or USB.
		 */
		if (hdev->vendor == BT_VENDOR_ID_APPLE) {
			if (input->id.version == TRACKPAD2_2021_BT_VERSION)
				input->name = "Apple Inc. Magic Trackpad 2021";
			else if (input->id.version == TRACKPAD_2024_BT_VERSION) {
				input->name = "Apple Inc. Magic Trackpad USB-C";
			} else {
				input->name = "Apple Inc. Magic Trackpad";
			}
		} else { /* USB_VENDOR_ID_APPLE */
			input->name = hdev->name;
		}

		__clear_bit(EV_MSC, input->evbit);
		__clear_bit(BTN_0, input->keybit);
		__clear_bit(BTN_RIGHT, input->keybit);
		__clear_bit(BTN_MIDDLE, input->keybit);
		__set_bit(BTN_MOUSE, input->keybit);
		__set_bit(INPUT_PROP_BUTTONPAD, input->propbit);
		__set_bit(INPUT_PROP_PRESSUREPAD, input->propbit);
		__set_bit(BTN_TOOL_FINGER, input->keybit);

		mt_flags = INPUT_MT_POINTER | INPUT_MT_DROP_UNUSED |
				INPUT_MT_TRACK | INPUT_MT_TOTAL_FORCE;
	} else { /* USB_DEVICE_ID_APPLE_MAGICTRACKPAD */
		/* input->keybit is initialized with incorrect button info
		 * for Magic Trackpad. There really is only one physical
		 * button (BTN_LEFT == BTN_MOUSE). Make sure we don't
		 * advertise buttons that don't exist...
		 */
		__clear_bit(BTN_RIGHT, input->keybit);
		__clear_bit(BTN_MIDDLE, input->keybit);
		__set_bit(BTN_MOUSE, input->keybit);
		__set_bit(BTN_TOOL_FINGER, input->keybit);
		__set_bit(BTN_TOOL_DOUBLETAP, input->keybit);
		__set_bit(BTN_TOOL_TRIPLETAP, input->keybit);
		__set_bit(BTN_TOOL_QUADTAP, input->keybit);
		__set_bit(BTN_TOOL_QUINTTAP, input->keybit);
		__set_bit(BTN_TOUCH, input->keybit);
		__set_bit(INPUT_PROP_POINTER, input->propbit);
		__set_bit(INPUT_PROP_BUTTONPAD, input->propbit);
	}


	__set_bit(EV_ABS, input->evbit);

	error = input_mt_init_slots(input, 16, mt_flags);
	if (error)
		return error;
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255 << 2,
			     4, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0, 255 << 2,
			     4, 0);

	/* Note: Touch Y position from the device is inverted relative
	 * to how pointer motion is reported (and relative to how USB
	 * HID recommends the coordinates work).  This driver keeps
	 * the origin at the same position, and just uses the additive
	 * inverse of the reported Y.
	 */
	if (input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	    input->id.product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC) {
		input_set_abs_params(input, ABS_MT_ORIENTATION, -31, 32, 1, 0);
		input_set_abs_params(input, ABS_MT_POSITION_X,
				     MOUSE_MIN_X, MOUSE_MAX_X, 4, 0);
		input_set_abs_params(input, ABS_MT_POSITION_Y,
				     MOUSE_MIN_Y, MOUSE_MAX_Y, 4, 0);

		input_abs_set_res(input, ABS_MT_POSITION_X,
				  MOUSE_RES_X);
		input_abs_set_res(input, ABS_MT_POSITION_Y,
				  MOUSE_RES_Y);
	} else if (input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
		   input->id.product ==
			   USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		input_set_abs_params(input, ABS_MT_PRESSURE, 0, 253, 0, 0);
		input_set_abs_params(input, ABS_PRESSURE, 0, 253, 0, 0);
		input_set_abs_params(input, ABS_MT_ORIENTATION, -3, 4, 0, 0);
		input_set_abs_params(input, ABS_X, TRACKPAD2_MIN_X,
				     TRACKPAD2_MAX_X, 0, 0);
		input_set_abs_params(input, ABS_Y, TRACKPAD2_MIN_Y,
				     TRACKPAD2_MAX_Y, 0, 0);
		input_set_abs_params(input, ABS_MT_POSITION_X,
				     TRACKPAD2_MIN_X, TRACKPAD2_MAX_X, 0, 0);
		input_set_abs_params(input, ABS_MT_POSITION_Y,
				     TRACKPAD2_MIN_Y, TRACKPAD2_MAX_Y, 0, 0);

		input_abs_set_res(input, ABS_X, TRACKPAD2_RES_X);
		input_abs_set_res(input, ABS_Y, TRACKPAD2_RES_Y);
		input_abs_set_res(input, ABS_MT_POSITION_X, TRACKPAD2_RES_X);
		input_abs_set_res(input, ABS_MT_POSITION_Y, TRACKPAD2_RES_Y);
	} else { /* USB_DEVICE_ID_APPLE_MAGICTRACKPAD */
		input_set_abs_params(input, ABS_MT_ORIENTATION, -31, 32, 1, 0);
		input_set_abs_params(input, ABS_X, TRACKPAD_MIN_X,
				     TRACKPAD_MAX_X, 4, 0);
		input_set_abs_params(input, ABS_Y, TRACKPAD_MIN_Y,
				     TRACKPAD_MAX_Y, 4, 0);
		input_set_abs_params(input, ABS_MT_POSITION_X,
				     TRACKPAD_MIN_X, TRACKPAD_MAX_X, 4, 0);
		input_set_abs_params(input, ABS_MT_POSITION_Y,
				     TRACKPAD_MIN_Y, TRACKPAD_MAX_Y, 4, 0);

		input_abs_set_res(input, ABS_X, TRACKPAD_RES_X);
		input_abs_set_res(input, ABS_Y, TRACKPAD_RES_Y);
		input_abs_set_res(input, ABS_MT_POSITION_X,
				  TRACKPAD_RES_X);
		input_abs_set_res(input, ABS_MT_POSITION_Y,
				  TRACKPAD_RES_Y);
	}

	input_set_events_per_packet(input, 60);

	if (report_undeciphered &&
	    input->id.product != USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 &&
	    input->id.product != USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) {
		__set_bit(EV_MSC, input->evbit);
		__set_bit(MSC_RAW, input->mscbit);
	}

	/*
	 * hid-input may mark device as using autorepeat, but neither
	 * the trackpad, nor the mouse actually want it.
	 */
	__clear_bit(EV_REP, input->evbit);

	return 0;
}

static int magicmouse_input_mapping(struct hid_device *hdev,
		struct hid_input *hi, struct hid_field *field,
		struct hid_usage *usage, unsigned long **bit, int *max)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);

	if (!msc->input)
		msc->input = hi->input;

	/* Magic Trackpad does not give relative data after switching to MT */
	if ((hi->input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD ||
	     hi->input->id.product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
	     hi->input->id.product ==
		     USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC) &&
	    field->flags & HID_MAIN_ITEM_RELATIVE)
		return -1;

	return 0;
}

static int magicmouse_input_configured(struct hid_device *hdev,
		struct hid_input *hi)

{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);
	int ret;

	if (!msc->input) {
		hid_err(hdev, "magicmouse setup input failed (no input)");
		return -EINVAL;
	}

	ret = magicmouse_setup_input(msc->input, hdev);
	if (ret) {
		hid_err(hdev, "magicmouse setup input failed (%d)\n", ret);
		/* clean msc->input to notify probe() of the failure */
		msc->input = NULL;
		return ret;
	}

	return 0;
}

static int magicmouse_enable_multitouch(struct hid_device *hdev)
{
	const u8 *feature;
	const u8 feature_mt[] = { 0xD7, 0x01 };
	const u8 feature_mt_mouse2[] = { 0xF1, 0x02, 0x01 };
	const u8 feature_mt_trackpad2_usb[] = { 0x02, 0x01 };
	const u8 feature_mt_trackpad2_bt[] = { 0xF1, 0x02, 0x01 };
	u8 *buf;
	int ret;
	int feature_size;

	switch (hdev->product) {
	case USB_DEVICE_ID_APPLE_MAGICTRACKPAD2:
	case USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC:
		switch (hdev->vendor) {
		case BT_VENDOR_ID_APPLE:
			feature_size = sizeof(feature_mt_trackpad2_bt);
			feature = feature_mt_trackpad2_bt;
			break;
		default: /* USB_VENDOR_ID_APPLE */
			feature_size = sizeof(feature_mt_trackpad2_usb);
			feature = feature_mt_trackpad2_usb;
		}
		break;
	case USB_DEVICE_ID_APPLE_MAGICMOUSE2:
	case USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC:
		feature_size = sizeof(feature_mt_mouse2);
		feature = feature_mt_mouse2;
		break;
	default:
		feature_size = sizeof(feature_mt);
		feature = feature_mt;
	}

	buf = kmemdup(feature, feature_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = hid_hw_raw_request(hdev, buf[0], buf, feature_size,
				HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
	kfree(buf);
	return ret;
}

static void magicmouse_enable_mt_work(struct work_struct *work)
{
	struct magicmouse_sc *msc =
		container_of(work, struct magicmouse_sc, work.work);
	int ret;

	ret = magicmouse_enable_multitouch(msc->hdev);
	if (ret < 0)
		hid_err(msc->hdev, "unable to request touch data (%d)\n", ret);
}

static bool is_usb_magicmouse2(__u32 vendor, __u32 product)
{
	if (vendor != USB_VENDOR_ID_APPLE)
		return false;
	return product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	       product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC;
}

static bool is_usb_magictrackpad2(__u32 vendor, __u32 product)
{
	if (vendor != USB_VENDOR_ID_APPLE)
		return false;
	return product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2 ||
	       product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC;
}

static bool is_bt_magictrackpad2(__u32 vendor, __u32 product)
{
	return vendor == BT_VENDOR_ID_APPLE &&
	       product == USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC;
}

static int magicmouse_fetch_battery(struct hid_device *hdev)
{
#ifdef CONFIG_HID_BATTERY_STRENGTH
	struct hid_report_enum *report_enum;
	struct hid_report *report;
	struct hid_battery *bat;

	bat = hid_get_battery(hdev);
	if (!bat ||
	    (!is_usb_magicmouse2(hdev->vendor, hdev->product) &&
	     !is_usb_magictrackpad2(hdev->vendor, hdev->product) &&
	     !is_bt_magictrackpad2(hdev->vendor, hdev->product)))
		return -1;

	report_enum = &hdev->report_enum[bat->report_type];
	report = report_enum->report_id_hash[bat->report_id];

	if (!report || report->maxfield < 1)
		return -1;

	if (bat->capacity == bat->max)
		return -1;

	hid_hw_request(hdev, report, HID_REQ_GET_REPORT);
	return 0;
#else
	return -1;
#endif
}

static void magicmouse_battery_timer_tick(struct timer_list *t)
{
	struct magicmouse_sc *msc = timer_container_of(msc, t, battery_timer);
	struct hid_device *hdev = msc->hdev;

	if (magicmouse_fetch_battery(hdev) == 0) {
		mod_timer(&msc->battery_timer,
			  jiffies + secs_to_jiffies(USB_BATTERY_TIMEOUT_SEC));
	}
}

static int magicmouse_probe(struct hid_device *hdev,
	const struct hid_device_id *id)
{
	struct magicmouse_sc *msc;
	struct hid_report *report;
	int ret;

	msc = devm_kzalloc_obj(&hdev->dev, *msc);
	if (msc == NULL) {
		hid_err(hdev, "can't alloc magicmouse descriptor\n");
		return -ENOMEM;
	}

	msc->scroll_accel = SCROLL_ACCEL_DEFAULT;
	msc->hdev = hdev;
	INIT_DEFERRABLE_WORK(&msc->work, magicmouse_enable_mt_work);
	spin_lock_init(&msc->lock);
	timer_setup(&msc->glide_timer, magicmouse_glide_tick, 0);
	msc->drag.id = -1;

	msc->quirks = id->driver_data;
	hid_set_drvdata(hdev, msc);

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "magicmouse hid parse failed\n");
		return ret;
	}

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "magicmouse hw start failed\n");
		return ret;
	}

	/*
	 * When hidinput_connect() fails it frees every input device it
	 * created, but that does not fail hid_hw_start(): the core simply
	 * does not claim an input. msc->input, cached in ->input_mapping
	 * while the report descriptor was parsed, would then be a dangling
	 * pointer that passes every NULL check. Trust the core's claim.
	 */
	if (!(hdev->claimed & HID_CLAIMED_INPUT))
		msc->input = NULL;

	if (is_usb_magicmouse2(id->vendor, id->product) ||
	    is_usb_magictrackpad2(id->vendor, id->product)) {
		timer_setup(&msc->battery_timer, magicmouse_battery_timer_tick, 0);
		mod_timer(&msc->battery_timer,
			  jiffies + secs_to_jiffies(USB_BATTERY_TIMEOUT_SEC));
		magicmouse_fetch_battery(hdev);
	}

	if (is_usb_magicmouse2(id->vendor, id->product) ||
	    (is_usb_magictrackpad2(id->vendor, id->product) &&
	     hdev->type != HID_TYPE_USBMOUSE))
		return 0;

	if (!msc->input) {
		hid_err(hdev, "magicmouse input not registered\n");
		ret = -ENOMEM;
		goto err_stop_hw;
	}

	switch (id->product) {
	case USB_DEVICE_ID_APPLE_MAGICMOUSE:
		report = hid_register_report(hdev, HID_INPUT_REPORT, MOUSE_REPORT_ID, 0);
		break;
	case USB_DEVICE_ID_APPLE_MAGICMOUSE2:
	case USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC:
		report = hid_register_report(hdev, HID_INPUT_REPORT, MOUSE2_REPORT_ID, 0);
		break;
	case USB_DEVICE_ID_APPLE_MAGICTRACKPAD2:
	case USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC:
		switch (id->vendor) {
		case BT_VENDOR_ID_APPLE:
			report = hid_register_report(hdev, HID_INPUT_REPORT,
				TRACKPAD2_BT_REPORT_ID, 0);
			break;
		default:
			report = hid_register_report(hdev, HID_INPUT_REPORT,
				TRACKPAD2_USB_REPORT_ID, 0);
		}
		break;
	default: /* USB_DEVICE_ID_APPLE_MAGICTRACKPAD */
		report = hid_register_report(hdev, HID_INPUT_REPORT,
			TRACKPAD_REPORT_ID, 0);
		report = hid_register_report(hdev, HID_INPUT_REPORT,
			DOUBLE_REPORT_ID, 0);
	}

	if (!report) {
		hid_err(hdev, "unable to register touch report\n");
		ret = -ENOMEM;
		goto err_stop_hw;
	}
	report->size = 6;

	/*
	 * Some devices repond with 'invalid report id' when feature
	 * report switching it into multitouch mode is sent to it.
	 *
	 * This results in -EIO from the _raw low-level transport callback,
	 * but there seems to be no other way of switching the mode.
	 * Thus the super-ugly hacky success check below.
	 */
	ret = magicmouse_enable_multitouch(hdev);
	if (ret != -EIO && ret < 0) {
		hid_err(hdev, "unable to request touch data (%d)\n", ret);
		goto err_stop_hw;
	}
	if (ret == -EIO && (id->product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
			    id->product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC)) {
		schedule_delayed_work(&msc->work, msecs_to_jiffies(500));
	}

	if (id->product == USB_DEVICE_ID_APPLE_MAGICMOUSE ||
	    id->product == USB_DEVICE_ID_APPLE_MAGICMOUSE2 ||
	    id->product == USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC)
		magicmouse_create_pad(msc);

	/*
	 * Query the Bluetooth Magic Trackpad USB-C battery as done for USB.
	 * Start io first: probe holds driver_input_lock and the synchronous
	 * GET_REPORT reply would otherwise be dropped.
	 */
	if (is_bt_magictrackpad2(id->vendor, id->product)) {
		hid_device_io_start(hdev);
		magicmouse_fetch_battery(hdev);
	}

	return 0;
err_stop_hw:
	if (is_usb_magicmouse2(id->vendor, id->product) ||
	    is_usb_magictrackpad2(id->vendor, id->product))
		timer_delete_sync(&msc->battery_timer);
	timer_shutdown_sync(&msc->glide_timer);

	hid_hw_stop(hdev);
	return ret;
}

static void magicmouse_remove(struct hid_device *hdev)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);

	if (msc) {
		disable_delayed_work_sync(&msc->work);
		if (is_usb_magicmouse2(hdev->vendor, hdev->product) ||
		    is_usb_magictrackpad2(hdev->vendor, hdev->product))
			timer_delete_sync(&msc->battery_timer);
		timer_shutdown_sync(&msc->glide_timer);
	}

	hid_hw_stop(hdev);
}

#ifdef CONFIG_PM
static int magicmouse_reset_resume(struct hid_device *hdev)
{
	struct magicmouse_sc *msc = hid_get_drvdata(hdev);

	/* The device drops out of multitouch mode on resume; re-send the
	 * enable report.  Only the HID_TYPE_USBMOUSE interface accepts it, and
	 * it must be deferred. Sending it inline here is too early.
	 */
	if (msc && hdev->type == HID_TYPE_USBMOUSE)
		schedule_delayed_work(&msc->work, msecs_to_jiffies(500));

	return 0;
}
#endif

static REPORT_FIXUP_CONST __u8 *magicmouse_report_fixup(struct hid_device *hdev, __u8 *rdesc,
					   unsigned int *rsize)
{
	/*
	 * Change the usage from:
	 *   0x06, 0x00, 0xff, // Usage Page (Vendor Defined Page 1)  0
	 *   0x09, 0x0b,       // Usage (Vendor Usage 0x0b)           3
	 * To:
	 *   0x05, 0x01,       // Usage Page (Generic Desktop)        0
	 *   0x09, 0x02,       // Usage (Mouse)                       2
	 */
	if ((is_usb_magicmouse2(hdev->vendor, hdev->product) ||
	     is_usb_magictrackpad2(hdev->vendor, hdev->product)) &&
	    *rsize >= 83 && rdesc[46] == 0x84 && rdesc[58] == 0x85) {
		hid_info(hdev,
			 "fixing up magicmouse battery report descriptor\n");
		*rsize = *rsize - 1;
		rdesc = rdesc + 1;

		rdesc[0] = 0x05;
		rdesc[1] = 0x01;
		rdesc[2] = 0x09;
		rdesc[3] = 0x02;
	}

	return rdesc;
}

static const struct hid_device_id magic_mice[] = {
	{ HID_BLUETOOTH_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICMOUSE), .driver_data = 0 },
	{ HID_BLUETOOTH_DEVICE(BT_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICMOUSE2), .driver_data = 0 },
	{ HID_USB_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICMOUSE2), .driver_data = 0 },
	{ HID_BLUETOOTH_DEVICE(BT_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC), .driver_data = 0 },
	{ HID_USB_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICMOUSE2_USBC), .driver_data = 0 },
	{ HID_BLUETOOTH_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICTRACKPAD), .driver_data = 0 },
	{ HID_BLUETOOTH_DEVICE(BT_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICTRACKPAD2), .driver_data = 0 },
	{ HID_USB_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICTRACKPAD2), .driver_data = 0 },
	{ HID_BLUETOOTH_DEVICE(BT_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC), .driver_data = 0 },
	{ HID_USB_DEVICE(USB_VENDOR_ID_APPLE,
		USB_DEVICE_ID_APPLE_MAGICTRACKPAD2_USBC), .driver_data = 0 },
	{ }
};
MODULE_DEVICE_TABLE(hid, magic_mice);

static struct hid_driver magicmouse_driver = {
	.name = "magicmouse",
	.id_table = magic_mice,
	.probe = magicmouse_probe,
	.remove = magicmouse_remove,
	.report_fixup = magicmouse_report_fixup,
	.raw_event = magicmouse_raw_event,
	.event = magicmouse_event,
	.input_mapping = magicmouse_input_mapping,
	.input_configured = magicmouse_input_configured,
#ifdef CONFIG_PM
	.reset_resume = magicmouse_reset_resume,
#endif
};
module_hid_driver(magicmouse_driver);

MODULE_DESCRIPTION("Apple \"Magic\" Wireless Mouse driver");
MODULE_LICENSE("GPL");
