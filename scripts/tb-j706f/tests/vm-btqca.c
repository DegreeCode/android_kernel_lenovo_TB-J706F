// SPDX-License-Identifier: GPL-2.0-only
/* In-memory HCI transport for QEMU. No UART or execution of radio firmware. */
#include <crypto/sha2.h>
#include <linux/module.h>
#include <linux/of.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include "btqca.h"

struct qca_case {
	u16 rom;
	u8 mode;
	u32 lengths[2];
	u32 transfers;
	u8 digest[2][SHA256_DIGEST_SIZE];
};

static const struct qca_case cases[] = {
#include "qca-data.h"
};

struct virtual_radio {
	const struct qca_case *test;
	struct sha256_ctx hash;
	unsigned int stage, pos, count, resets;
	unsigned int reject_at;
	int result;
};

static int controller_idle(struct hci_dev *hdev)
{
	return 0;
}

static int receive_event(struct hci_dev *hdev, u8 event, const void *payload, size_t len)
{
	struct sk_buff *skb = bt_skb_alloc(sizeof(struct hci_event_hdr) + len, GFP_ATOMIC);

	if (!skb)
		return -ENOMEM;
	skb_put_u8(skb, event);
	skb_put_u8(skb, len);
	skb_put_data(skb, payload, len);
	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
	return hci_recv_frame(hdev, skb);
}

static int complete_command(struct hci_dev *hdev, u16 opcode)
{
	const u8 ack[] = { 1, opcode & 0xff, opcode >> 8, 0 };

	return receive_event(hdev, HCI_EV_CMD_COMPLETE, ack, sizeof(ack));
}

static int receive_segment(struct hci_dev *hdev, const u8 *data, unsigned int size)
{
	struct virtual_radio *ctrl = hci_get_drvdata(hdev);
	const struct qca_case *test = ctrl->test;
	u8 ack[] = { EDL_CMD_REQ_RES_EVT, EDL_TVL_DNLD_RES_EVT, 0 };
	u8 digest[SHA256_DIGEST_SIZE];
	unsigned int stage = ctrl->stage;
	bool last, quiet;
	int ret;

	if (stage >= 2 || size <= 2 || data[0] != EDL_PATCH_TLV_REQ_CMD ||
	    data[1] != size - 2 || size - 2 > MAX_SIZE_PER_TLV_SEGMENT ||
	    size - 2 > test->lengths[stage] - ctrl->pos)
		return -EBADMSG;

	if (!ctrl->pos)
		sha256_init(&ctrl->hash);
	sha256_update(&ctrl->hash, data + 2, size - 2);
	ctrl->pos += size - 2;
	ctrl->count++;
	last = ctrl->pos == test->lengths[stage];
	if (last) {
		sha256_final(&ctrl->hash, digest);
		if (memcmp(digest, test->digest[stage], sizeof(digest)))
			return -EBADMSG;
		ctrl->stage++;
		ctrl->pos = 0;
	}

	quiet = !stage && test->mode == QCA_SKIP_EVT_VSE_CC;
	if (quiet && !last)
		return 0;
	if (ctrl->count == ctrl->reject_at)
		ack[2] = 1;
	ret = receive_event(hdev, HCI_EV_VENDOR, ack, sizeof(ack));
	if (ret || quiet)
		return ret;
	return complete_command(hdev, EDL_PATCH_CMD_OPCODE);
}

static int controller_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	const struct hci_command_hdr *cmd = (const void *)skb->data;
	struct virtual_radio *ctrl = hci_get_drvdata(hdev);
	u16 opcode;
	int ret;

	if (hci_skb_pkt_type(skb) != HCI_COMMAND_PKT || skb->len < sizeof(*cmd) ||
	    skb->len != sizeof(*cmd) + cmd->plen)
		return -EBADMSG;
	opcode = le16_to_cpu(cmd->opcode);
	switch (opcode) {
	case EDL_PATCH_CMD_OPCODE:
		ret = receive_segment(hdev, skb->data + sizeof(*cmd), cmd->plen);
		break;
	case HCI_OP_RESET:
		if (ctrl->stage != 2 || cmd->plen)
			return -EPROTO;
		ctrl->resets++;
		ret = complete_command(hdev, opcode);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (!ret)
		kfree_skb(skb);
	return ret;
}

static int controller_setup(struct hci_dev *hdev)
{
	struct virtual_radio *ctrl = hci_get_drvdata(hdev);
	struct qca_btsoc_version ver = { .rom_ver = cpu_to_le16(ctrl->test->rom) };

	ctrl->result = qca_uart_setup(hdev, QCA_BAUDRATE_3000000, QCA_WCN3990,
				      ver, NULL, NULL);
	return ctrl->result;
}

static int check_controller(const struct qca_case *test, unsigned int reject_at)
{
	struct virtual_radio ctrl = {
		.test = test,
		.reject_at = reject_at,
		.result = -EINPROGRESS,
	};
	struct hci_dev *hdev;
	int ret;

	hdev = hci_alloc_dev();
	if (!hdev)
		return -ENOMEM;
	hci_set_drvdata(hdev, &ctrl);
	hdev->bus = HCI_VIRTUAL;
	hdev->open = controller_idle;
	hdev->close = controller_idle;
	hdev->send = controller_send;
	hdev->setup = controller_setup;
	/* A synthetic address keeps this fixture independent of the tablet. */
	hdev->public_addr.b[5] = 2;
	hci_set_quirk(hdev, HCI_QUIRK_RAW_DEVICE);
	ret = hci_register_dev(hdev);
	if (ret >= 0) {
		flush_work(&hdev->power_on);
		hci_unregister_dev(hdev);
		ret = ctrl.result;
		if (reject_at) {
			if (ret != -EIO || ctrl.count != reject_at || ctrl.resets) {
				pr_err("J706F rejected segment %u, got count %u, reset %u, result %d\n",
				       reject_at, ctrl.count, ctrl.resets, ret);
				ret = -EPROTO;
			} else {
				ret = 0;
			}
		} else if (!ret && (ctrl.stage != 2 || ctrl.count != test->transfers ||
				    ctrl.resets != 1)) {
			ret = -EINVAL;
		}
	}
	hci_free_dev(hdev);
	return ret;
}

static int __init vm_btqca_init(void)
{
	int err;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		err = check_controller(&cases[i], 0);
		if (err) {
			pr_err("J706F WCN3990 virtual ROM %x failed (%d)\n", cases[i].rom, err);
			return err;
		}
		pr_info("J706F BTQCA PASS virtual ROM %x, %u segments\n",
			cases[i].rom, cases[i].transfers);
	}
	/* Reject a patch with suppressed intermediate replies, then an NVM. */
	err = check_controller(&cases[2], DIV_ROUND_UP(cases[2].lengths[0], 243));
	if (err)
		return err;
	err = check_controller(&cases[0], DIV_ROUND_UP(cases[0].lengths[0], 243) + 1);
	if (err)
		return err;
	pr_info("J706F BTQCA PASS controller rejection stops patch and NVM transfers\n");
	return 0;
}

static void __exit vm_btqca_exit(void)
{
}

module_init(vm_btqca_init);
module_exit(vm_btqca_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Offline WCN3990 HCI transport for QEMU");
