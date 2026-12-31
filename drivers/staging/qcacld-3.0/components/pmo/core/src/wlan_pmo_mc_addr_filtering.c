/*
 * Copyright (c) 2017-2020 The Linux Foundation. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for
 * any purpose with or without fee is hereby granted, provided that the
 * above copyright notice and this permission notice appear in all
 * copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 * PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * DOC: Implements mc addr filtering offload feature API's
 */

#include "wlan_pmo_mc_addr_filtering.h"
#include "wlan_pmo_tgt_api.h"
#include "wlan_pmo_main.h"
#include "wlan_pmo_obj_mgmt_public_struct.h"

#define PMO_INVALID_MC_ADDR_COUNT (-1)

static QDF_STATUS pmo_core_cache_mc_addr_list_in_vdev_priv(
		struct pmo_mc_addr_list_params *mc_list_config,
		struct wlan_objmgr_vdev *vdev)
{
	static const u8 ipv6_rs[] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x02};
	struct pmo_vdev_priv_obj *vdev_ctx = pmo_vdev_get_priv(vdev);
	struct pmo_mc_addr_list list = {0};
	int i;

	if (mc_list_config->count > PMO_MAX_MC_ADDR_LIST)
		return QDF_STATUS_E_INVAL;

	/* HDD has applied the requested RX filter. Keep skipping IPv6 RS. */
	for (i = 0; i < mc_list_config->count; i++) {
		if (!qdf_mem_cmp(mc_list_config->mc_addr[i].bytes, ipv6_rs,
				 QDF_MAC_ADDR_SIZE))
			continue;

		list.mc_addr[list.mc_cnt++] = mc_list_config->mc_addr[i];
	}

	/* Publish one complete, unapplied list to the suspend path. */
	qdf_spin_lock_bh(&vdev_ctx->pmo_vdev_lock);
	vdev_ctx->vdev_mc_list_req = list;
	qdf_spin_unlock_bh(&vdev_ctx->pmo_vdev_lock);

	return QDF_STATUS_SUCCESS;
}

static QDF_STATUS pmo_core_flush_mc_addr_list_from_vdev_priv(
			struct wlan_objmgr_vdev *vdev)
{
	struct pmo_vdev_priv_obj *vdev_ctx;

	vdev_ctx = pmo_vdev_get_priv(vdev);

	qdf_spin_lock_bh(&vdev_ctx->pmo_vdev_lock);
	qdf_mem_zero(&vdev_ctx->vdev_mc_list_req,
		sizeof(vdev_ctx->vdev_mc_list_req));
	qdf_spin_unlock_bh(&vdev_ctx->pmo_vdev_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS pmo_core_enhanced_mc_filter_enable(struct wlan_objmgr_vdev *vdev)
{
	QDF_STATUS status;

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto exit_with_status;

	status = pmo_tgt_send_enhance_multicast_offload_req(vdev, true);

	pmo_vdev_put_ref(vdev);

exit_with_status:

	return status;
}

QDF_STATUS pmo_core_enhanced_mc_filter_disable(struct wlan_objmgr_vdev *vdev)
{
	QDF_STATUS status;

	pmo_enter();

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto exit_with_status;

	status = pmo_tgt_send_enhance_multicast_offload_req(vdev, false);

	pmo_vdev_put_ref(vdev);

exit_with_status:
	pmo_exit();

	return status;
}

static QDF_STATUS pmo_update_mc_addr(struct wlan_objmgr_vdev *vdev,
				     struct qdf_mac_addr addr, bool enable)
{
	if (enable)
		return pmo_tgt_set_mc_filter_req(vdev, addr);

	return pmo_tgt_clear_mc_filter_req(vdev, addr);
}

static QDF_STATUS pmo_core_update_single_mc_filters(
		struct wlan_objmgr_vdev *vdev,
		struct pmo_mc_addr_list *list, bool enable)
{
	QDF_STATUS status, undo;
	int i;

	for (i = 0; i < list->mc_cnt; i++) {
		status = pmo_update_mc_addr(vdev, list->mc_addr[i], enable);
		if (QDF_IS_STATUS_ERROR(status))
			goto rollback;
	}

	return QDF_STATUS_SUCCESS;

rollback:
	/* Undo only commands accepted before the first failed submission. */
	while (i > 0) {
		i--;
		undo = pmo_update_mc_addr(vdev, list->mc_addr[i], !enable);
		if (QDF_IS_STATUS_ERROR(undo))
			pmo_err("Failed to roll back multicast filter %d", i);
	}

	return status;
}

QDF_STATUS pmo_core_set_mc_filter_req(struct wlan_objmgr_vdev *vdev,
				      struct pmo_mc_addr_list *mc_list)
{
	if (pmo_tgt_get_multiple_mc_filter_support(vdev))
		return pmo_tgt_set_multiple_mc_filter_req(vdev, mc_list);

	return pmo_core_update_single_mc_filters(vdev, mc_list, true);
}

QDF_STATUS pmo_core_clear_mc_filter_req(struct wlan_objmgr_vdev *vdev,
					struct pmo_mc_addr_list *mc_list)
{
	if (pmo_tgt_get_multiple_mc_filter_support(vdev))
		return pmo_tgt_clear_multiple_mc_filter_req(vdev, mc_list);

	return pmo_core_update_single_mc_filters(vdev, mc_list, false);
}

static QDF_STATUS pmo_core_update_mc_addr_list(struct wlan_objmgr_vdev *vdev,
					       bool enable)
{
	struct pmo_vdev_priv_obj *ctx = pmo_vdev_get_priv(vdev);
	struct pmo_mc_addr_list list;
	QDF_STATUS status;

	qdf_spin_lock_bh(&ctx->pmo_vdev_lock);
	list = ctx->vdev_mc_list_req;
	qdf_spin_unlock_bh(&ctx->pmo_vdev_lock);

	if (!list.mc_cnt || list.is_filter_applied == enable)
		return QDF_STATUS_SUCCESS;

	if (enable)
		status = pmo_core_set_mc_filter_req(vdev, &list);
	else
		status = pmo_core_clear_mc_filter_req(vdev, &list);

	if (QDF_IS_STATUS_ERROR(status))
		return status;

	/* Never mark a newer cache entry as submitted for this snapshot. */
	qdf_spin_lock_bh(&ctx->pmo_vdev_lock);
	if (!qdf_mem_cmp(&ctx->vdev_mc_list_req, &list, sizeof(list)))
		ctx->vdev_mc_list_req.is_filter_applied = enable;
	else
		status = QDF_STATUS_E_AGAIN;
	qdf_spin_unlock_bh(&ctx->pmo_vdev_lock);

	return status;
}

uint8_t pmo_core_max_mc_addr_supported(struct wlan_objmgr_psoc *psoc)
{
	return PMO_MAX_MC_ADDR_LIST;
}

int pmo_core_get_mc_addr_list_count(struct wlan_objmgr_psoc *psoc,
		uint8_t vdev_id)
{
	QDF_STATUS status;
	struct wlan_objmgr_vdev *vdev;
	struct pmo_vdev_priv_obj *vdev_ctx;
	uint8_t mc_cnt;

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		return PMO_INVALID_MC_ADDR_COUNT;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status)) {
		pmo_warn("failed to get vdev reference");
		return PMO_INVALID_MC_ADDR_COUNT;
	}

	vdev_ctx = pmo_vdev_get_priv(vdev);
	qdf_spin_lock_bh(&vdev_ctx->pmo_vdev_lock);
	mc_cnt = vdev_ctx->vdev_mc_list_req.mc_cnt;
	qdf_spin_unlock_bh(&vdev_ctx->pmo_vdev_lock);

	pmo_vdev_put_ref(vdev);

	return mc_cnt;
}

void pmo_core_set_mc_addr_list_count(struct wlan_objmgr_psoc *psoc,
		uint8_t vdev_id, uint8_t count)
{
	QDF_STATUS status;
	struct pmo_vdev_priv_obj *vdev_ctx;
	struct wlan_objmgr_vdev *vdev;

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		return;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status)) {
		pmo_warn("failed to get vdev reference");
		return;
	}

	vdev_ctx = pmo_vdev_get_priv(vdev);
	qdf_spin_lock_bh(&vdev_ctx->pmo_vdev_lock);
	vdev_ctx->vdev_mc_list_req.mc_cnt = count;
	qdf_spin_unlock_bh(&vdev_ctx->pmo_vdev_lock);

	pmo_vdev_put_ref(vdev);
}

static QDF_STATUS pmo_core_mc_addr_flitering_sanity(
			struct wlan_objmgr_vdev *vdev)
{
	struct pmo_vdev_priv_obj *vdev_ctx;

	if (!vdev) {
		pmo_err("vdev is NULL");
		return QDF_STATUS_E_NULL_VALUE;
	}

	vdev_ctx = pmo_vdev_get_priv(vdev);

	/* Check if INI is enabled or not, otherwise just return */
	if (!vdev_ctx->pmo_psoc_ctx->psoc_cfg.enable_mc_list) {
		pmo_debug("user disabled mc_addr_list using INI");
		return QDF_STATUS_E_INVAL;
	}

	if (!pmo_core_is_vdev_supports_offload(vdev)) {
		pmo_debug("vdev in invalid opmode for mc addr filtering %d",
			  pmo_get_vdev_opmode(vdev));
		return QDF_STATUS_E_INVAL;
	}

	if (vdev_ctx->vdev_mc_list_req.mc_cnt > PMO_MAX_MC_ADDR_LIST) {
		pmo_debug("Passed more than max supported MC address count :%d",
			  vdev_ctx->vdev_mc_list_req.mc_cnt);
		return QDF_STATUS_E_INVAL;
	}

	return QDF_STATUS_SUCCESS;
}
QDF_STATUS pmo_core_cache_mc_addr_list(
		struct pmo_mc_addr_list_params *mc_list_config)
{
	struct wlan_objmgr_vdev *vdev;
	QDF_STATUS status;

	if (!mc_list_config || !mc_list_config->psoc) {
		pmo_err("psoc is NULL");
		status = QDF_STATUS_E_NULL_VALUE;
		goto out;
	}

	vdev = pmo_psoc_get_vdev(mc_list_config->psoc, mc_list_config->vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		status = QDF_STATUS_E_NULL_VALUE;
		goto out;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status)) {
		pmo_warn("failed to get vdev reference");
		status = QDF_STATUS_E_INVAL;
		goto out;
	}

	status = pmo_core_mc_addr_flitering_sanity(vdev);
	if (status != QDF_STATUS_SUCCESS)
		goto dec_ref;

	pmo_debug("Cache mc addr list for vdev id: %d psoc: %pK",
		  mc_list_config->vdev_id, mc_list_config->psoc);

	status = pmo_core_cache_mc_addr_list_in_vdev_priv(mc_list_config, vdev);

dec_ref:
	pmo_vdev_put_ref(vdev);
out:

	return status;
}

QDF_STATUS pmo_core_flush_mc_addr_list(struct wlan_objmgr_psoc *psoc,
	uint8_t vdev_id)
{
	struct wlan_objmgr_vdev *vdev;
	QDF_STATUS status = QDF_STATUS_SUCCESS;

	if (!psoc) {
		pmo_err("psoc is NULL");
		status = QDF_STATUS_E_NULL_VALUE;
		goto out;
	}

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		status = QDF_STATUS_E_NULL_VALUE;
		goto out;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status)) {
		pmo_warn("failed to get vdev reference");
		status = QDF_STATUS_E_INVAL;
		goto out;
	}

	status = pmo_core_mc_addr_flitering_sanity(vdev);
	if (status != QDF_STATUS_SUCCESS)
		goto dec_ref;

	pmo_debug("Flush mc addr list for vdev id: %d psoc: %pK",
		  vdev_id, psoc);

	status = pmo_core_flush_mc_addr_list_from_vdev_priv(vdev);

dec_ref:
	pmo_vdev_put_ref(vdev);
out:

	return status;
}

static QDF_STATUS pmo_core_handle_enable_mc_list_trigger(
			struct wlan_objmgr_vdev *vdev,
			enum pmo_offload_trigger trigger)
{
	struct pmo_vdev_priv_obj *ctx = pmo_vdev_get_priv(vdev);

	switch (trigger) {
	case pmo_mc_list_change_notify:
		if (!ctx->pmo_psoc_ctx->psoc_cfg.active_mode_offload)
			return QDF_STATUS_SUCCESS;
		break;
	case pmo_apps_suspend:
		/*
		 * The list may have been cached before association or a
		 * previous active-mode submission may have failed.
		 */
		break;
	default:
		return QDF_STATUS_E_INVAL;
	}

	return pmo_core_update_mc_addr_list(vdev, true);
}

QDF_STATUS pmo_core_enable_mc_addr_filtering_in_fwr(
		struct wlan_objmgr_psoc *psoc,
		uint8_t vdev_id,
		enum pmo_offload_trigger trigger)
{
	QDF_STATUS status;
	struct wlan_objmgr_vdev *vdev;

	status = pmo_psoc_get_ref(psoc);
	if (QDF_IS_STATUS_ERROR(status))
		goto exit_with_status;

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		status = QDF_STATUS_E_INVAL;
		goto put_psoc;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto put_psoc;

	status = pmo_core_mc_addr_flitering_sanity(vdev);
	if (status != QDF_STATUS_SUCCESS)
		goto put_vdev;

	if (wlan_vdev_is_up(vdev) != QDF_STATUS_SUCCESS) {
		status = QDF_STATUS_E_INVAL;
		goto put_vdev;
	}

	pmo_debug("enable mclist trigger: %d", trigger);
	status = pmo_core_handle_enable_mc_list_trigger(vdev, trigger);

put_vdev:
	pmo_vdev_put_ref(vdev);

put_psoc:
	pmo_psoc_put_ref(psoc);

exit_with_status:

	return status;
}

static QDF_STATUS pmo_core_handle_disable_mc_list_trigger(
			struct wlan_objmgr_vdev *vdev,
			enum pmo_offload_trigger trigger)
{
	struct pmo_vdev_priv_obj *ctx = pmo_vdev_get_priv(vdev);
	bool active = ctx->pmo_psoc_ctx->psoc_cfg.active_mode_offload;

	switch (trigger) {
	case pmo_peer_disconnect:
	case pmo_mc_list_change_notify:
		/* Also retry a suspend-only list left by a failed resume. */
		break;
	case pmo_apps_resume:
		if (active)
			return QDF_STATUS_SUCCESS;
		break;
	default:
		return QDF_STATUS_E_INVAL;
	}

	return pmo_core_update_mc_addr_list(vdev, false);
}

QDF_STATUS pmo_core_disable_mc_addr_filtering_in_fwr(
		struct wlan_objmgr_psoc *psoc,
		uint8_t vdev_id,
		enum pmo_offload_trigger trigger)
{
	QDF_STATUS status;
	struct wlan_objmgr_vdev *vdev;

	if (!psoc) {
		pmo_err("psoc is NULL");
		status = QDF_STATUS_E_INVAL;
		goto out;
	}

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		status = QDF_STATUS_E_NULL_VALUE;
		goto out;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto out;

	status = pmo_core_mc_addr_flitering_sanity(vdev);
	if (status != QDF_STATUS_SUCCESS)
		goto put_ref;

	if (wlan_vdev_is_up(vdev) != QDF_STATUS_SUCCESS) {
		status = QDF_STATUS_E_INVAL;
		goto put_ref;
	}

	pmo_debug("disable mclist trigger: %d", trigger);

	status = pmo_core_handle_disable_mc_list_trigger(vdev, trigger);

put_ref:
	pmo_vdev_put_ref(vdev);

out:

	return status;
}

QDF_STATUS
pmo_core_get_mc_addr_list(struct wlan_objmgr_psoc *psoc,
			  uint8_t vdev_id,
			  struct pmo_mc_addr_list *mc_list_req)
{
	QDF_STATUS status;
	struct wlan_objmgr_vdev *vdev;
	struct pmo_vdev_priv_obj *vdev_ctx;

	pmo_enter();

	if (!mc_list_req)
		return QDF_STATUS_E_INVAL;

	qdf_mem_zero(mc_list_req, sizeof(*mc_list_req));

	status = pmo_psoc_get_ref(psoc);
	if (QDF_IS_STATUS_ERROR(status))
		goto exit_with_status;

	vdev = pmo_psoc_get_vdev(psoc, vdev_id);
	if (!vdev) {
		pmo_err("vdev is NULL");
		status = QDF_STATUS_E_INVAL;
		goto put_psoc;
	}

	status = pmo_vdev_get_ref(vdev);
	if (QDF_IS_STATUS_ERROR(status))
		goto put_psoc;

	status = pmo_core_mc_addr_flitering_sanity(vdev);
	if (status != QDF_STATUS_SUCCESS)
		goto put_vdev;

	vdev_ctx = pmo_vdev_get_priv(vdev);
	qdf_spin_lock_bh(&vdev_ctx->pmo_vdev_lock);
	*mc_list_req = vdev_ctx->vdev_mc_list_req;
	qdf_spin_unlock_bh(&vdev_ctx->pmo_vdev_lock);

put_vdev:
	pmo_vdev_put_ref(vdev);

put_psoc:
	pmo_psoc_put_ref(psoc);

exit_with_status:
	pmo_exit();

	return status;
}
