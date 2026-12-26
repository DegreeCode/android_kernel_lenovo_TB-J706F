/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef HID_PEARL_H
#define HID_PEARL_H

#include <linux/input.h>

/* CPU boost can open the HID device before evdev has a reader. */
static inline bool pearl_has_evdev(struct input_dev *input, bool need_open)
{
	struct input_handle *handle, *grab;
	bool found = false;

	rcu_read_lock();
	grab = rcu_dereference(input->grab);
	list_for_each_entry_rcu(handle, &input->h_list, d_node) {
		if (need_open && (!READ_ONCE(handle->open) ||
				  (grab && grab != handle)))
			continue;
		if (handle->handler->name &&
		    !strcmp(handle->handler->name, "evdev")) {
			found = true;
			break;
		}
	}
	rcu_read_unlock();
	return found;
}

static inline bool pearl_can_wake(struct input_dev *input)
{
	return test_bit(EV_KEY, input->evbit) &&
	       test_bit(KEY_POWER, input->keybit) &&
	       pearl_has_evdev(input, true);
}

#endif
