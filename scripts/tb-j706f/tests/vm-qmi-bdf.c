// SPDX-License-Identifier: GPL-2.0-only
/* WCN3990 board data in QEMU. No QRTR endpoint, radio or firmware execution. */
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qmi.h>

#include "qmi_wlfw_v01.h"

#define BOARD_FILE "ath10k/WCN3990/hw1.0/board.bin"
#define BOARD_SIZE 26328

static int check_segment(struct wlfw_bdf_download_req_msg_v01 *tx,
			 struct wlfw_bdf_download_req_msg_v01 *rx)
{
	const struct qmi_elem_info *ei = wlfw_bdf_download_req_msg_v01_ei;
	size_t len = WLFW_BDF_DOWNLOAD_REQ_MSG_V01_MAX_MSG_LEN;
	struct qmi_header *hdr;
	int ret;

	hdr = qmi_encode_message(QMI_REQUEST, QMI_WLFW_BDF_DOWNLOAD_REQ_V01,
				 &len, tx->seg_id + 1, ei, tx);
	if (IS_ERR(hdr))
		return PTR_ERR(hdr);

	ret = -EBADMSG;
	if (len < sizeof(*hdr) || len > sizeof(*hdr) + WLFW_BDF_DOWNLOAD_REQ_MSG_V01_MAX_MSG_LEN ||
	    hdr->type != QMI_REQUEST || le16_to_cpu(hdr->msg_id) != 0x25 ||
	    le16_to_cpu(hdr->txn_id) != tx->seg_id + 1 ||
	    le16_to_cpu(hdr->msg_len) != len - sizeof(*hdr))
		goto out;

	memset(rx, 0, sizeof(*rx));
	ret = qmi_decode_message(hdr, len, ei, rx);
	if (ret < 0)
		goto out;
	ret = -EBADMSG;
	if (rx->valid != 1 || !rx->file_id_valid || rx->file_id ||
	    !rx->total_size_valid || rx->total_size != BOARD_SIZE ||
	    !rx->seg_id_valid || rx->seg_id != tx->seg_id ||
	    !rx->end_valid || rx->end != tx->end ||
	    !rx->data_valid || rx->data_len != tx->data_len ||
	    memcmp(rx->data, tx->data, tx->data_len))
		goto out;
	ret = 0;
out:
	kfree(hdr);
	return ret;
}

static int check_board(const struct firmware *fw)
{
	struct wlfw_bdf_download_req_msg_v01 *tx, *rx;
	unsigned int pos = 0;
	int ret;

	if (fw->size != BOARD_SIZE)
		return -EINVAL;

	tx = kzalloc(sizeof(*tx), GFP_KERNEL);
	if (!tx)
		return -ENOMEM;
	rx = kmalloc(sizeof(*rx), GFP_KERNEL);
	if (!rx) {
		ret = -ENOMEM;
		goto out;
	}

	tx->valid = 1;
	tx->file_id_valid = 1;
	tx->total_size_valid = 1;
	tx->total_size = fw->size;
	tx->seg_id_valid = 1;
	tx->data_valid = 1;
	tx->end_valid = 1;

	while (pos < fw->size) {
		tx->data_len = min_t(size_t, sizeof(tx->data), fw->size - pos);
		tx->end = pos + tx->data_len == fw->size;
		memcpy(tx->data, fw->data + pos, tx->data_len);
		ret = check_segment(tx, rx);
		if (ret)
			goto out;
		pos += rx->data_len;
		tx->seg_id++;
	}
	ret = tx->seg_id == 5 && rx->end && rx->data_len == 1752 ? 0 : -EINVAL;
out:
	kfree(rx);
	kfree(tx);
	return ret;
}

static int __init vm_qmi_init(void)
{
	const struct firmware *fw;
	struct device *dev;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	dev = root_device_register("j706f-wcn3990-fixture");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	ret = request_firmware_direct(&fw, BOARD_FILE, dev);
	if (!ret) {
		ret = check_board(fw);
		release_firmware(fw);
	}
	root_device_unregister(dev);
	if (!ret)
		pr_info("J706F QMI PASS 26328 bytes in five WLFW board data requests\n");
	return ret;
}

static void __exit vm_qmi_exit(void)
{
}

module_init(vm_qmi_init);
module_exit(vm_qmi_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Offline WCN3990 QMI board-file round trip for QEMU");
