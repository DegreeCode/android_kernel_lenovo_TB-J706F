// SPDX-License-Identifier: GPL-2.0-only
/* TB-J706F has an always-present I2C controller and a detachable keyboard. */
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/workqueue.h>

#include "hid-ids.h"

#define J706F_STATUS		6
#define J706F_CONNECTED		BIT(0)

struct j706f_cover {
	struct hid_device *hid;
	struct delayed_work update;
	bool attached;
	bool stopping;
};

static void j706f_disconnect(struct hid_device *hid)
{
	struct hid_report *report;

	hid->claimed &= ~HID_CLAIMED_INPUT;
	hidinput_disconnect(hid);

	/* Reuse the parsed reports, never an old input or pressed-key state. */
	for (int type = HID_INPUT_REPORT; type <= HID_OUTPUT_REPORT; type++) {
		list_for_each_entry(report, &hid->report_enum[type].report_list, list) {
			INIT_LIST_HEAD(&report->hidinput_list);
			for (unsigned int i = 0; i < report->maxfield; i++) {
				struct hid_field *field = report->field[i];

				field->hidinput = NULL;
				if (type == HID_INPUT_REPORT)
					memset(field->value, 0,
					       field->report_count * sizeof(*field->value));
			}
		}
	}
}

static void j706f_cover_update(struct work_struct *work)
{
	struct j706f_cover *cover = container_of(to_delayed_work(work), struct j706f_cover,
						update);
	struct hid_device *hid = cover->hid;
	bool active;

	/*
	 * Serialize with HID report dispatch. Removal holds the same semaphore
	 * while draining this work, so never wait on it here.
	 */
	if (down_trylock(&hid->driver_input_lock)) {
		if (!READ_ONCE(cover->stopping))
			mod_delayed_work(system_freezable_wq, &cover->update, msecs_to_jiffies(5));
		return;
	}

	active = hid->claimed & HID_CLAIMED_INPUT;
	if (cover->attached && !active) {
		if (!hidinput_connect(hid, 0))
			hid->claimed |= HID_CLAIMED_INPUT;
		else
			hid_warn(hid, "Failed to register the keyboard cover\n");
	} else if (!cover->attached && active) {
		j706f_disconnect(hid);
	}

	up(&hid->driver_input_lock);
}

static int j706f_raw_event(struct hid_device *hid, struct hid_report *report, u8 *data, int size)
{
	struct j706f_cover *cover = hid_get_drvdata(hid);

	if (!cover || report->type != HID_INPUT_REPORT)
		return 0;
	if (report->id == J706F_STATUS) {
		bool attached;

		/* Six bytes of MCU status follow the report ID. */
		if (size != 7 || data[0] != J706F_STATUS)
			return -EINVAL;
		attached = data[1] & J706F_CONNECTED;
		cover->attached = attached;
		if (attached != !!(hid->claimed & HID_CLAIMED_INPUT))
			mod_delayed_work(system_freezable_wq, &cover->update, 0);
		return -ENODATA;
	}

	if (!cover->attached)
		return -ENODATA;
	/* Let the threaded transport retain the first report during attach. */
	return hid->claimed & HID_CLAIMED_INPUT ? 0 : -EBUSY;
}

static int j706f_probe(struct hid_device *hid, const struct hid_device_id *id)
{
	struct j706f_cover *cover;
	struct hid_report *status;
	int ret;

	hid_set_drvdata(hid, NULL);
	hid->quirks |= HID_QUIRK_INPUT_PER_APP;
	ret = hid_parse(hid);
	if (ret)
		return ret;
	status = hid->report_enum[HID_INPUT_REPORT].report_id_hash[J706F_STATUS];
	if (!hid->dev.parent ||
	    device_property_match_string(hid->dev.parent, "compatible",
					 "lenovo,tb-j706f-keyboard") < 0 ||
	    !status || status->size != 48 || status->application != 0xffa00001)
		return hid_hw_start(hid, HID_CONNECT_DEFAULT);

	cover = devm_kzalloc(&hid->dev, sizeof(*cover), GFP_KERNEL);
	if (!cover)
		return -ENOMEM;
	cover->hid = hid;
	INIT_DELAYED_WORK(&cover->update, j706f_cover_update);
	hid_set_drvdata(hid, cover);

	/* Keep receiving presence notifications while there is no input device. */
	ret = hid_hw_start(hid, HID_CONNECT_DRIVER);
	if (ret)
		return ret;
	ret = hid_hw_open(hid);
	if (ret)
		hid_hw_stop(hid);
	return ret;
}

static void j706f_remove(struct hid_device *hid)
{
	struct j706f_cover *cover = hid_get_drvdata(hid);

	if (cover) {
		WRITE_ONCE(cover->stopping, true);
		cancel_delayed_work_sync(&cover->update);
		hid_hw_close(hid);
		hid_set_drvdata(hid, NULL);
	}
	hid_hw_stop(hid);
}

static const struct hid_device_id j706f_ids[] = {
	{ HID_I2C_DEVICE(USB_VENDOR_ID_LENOVO, 0x610b) },
	{ }
};
MODULE_DEVICE_TABLE(hid, j706f_ids);

static struct hid_driver j706f_driver = {
	.name = "lenovo-j706f-cover",
	.id_table = j706f_ids,
	.probe = j706f_probe,
	.remove = j706f_remove,
	.raw_event = j706f_raw_event,
};
module_hid_driver(j706f_driver);

MODULE_DESCRIPTION("Lenovo TB-J706F detachable keyboard status");
MODULE_LICENSE("GPL");
