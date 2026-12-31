# SPDX-License-Identifier: GPL-2.0-only
"""Host fixture for QCA multicast list updates and suspend retries."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest


PMO = Path(__file__).resolve().parents[2] / "drivers/staging/qcacld-3.0/components/pmo"


def fragment(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def run_fixture(fixture):
    with TemporaryDirectory() as tmp:
        binary = Path(tmp) / "pmo-test"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c", "-", "-o", binary],
                       input=fixture, text=True, check=True)
        subprocess.run([binary], cwd=tmp, check=True)


HEADERS = """
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
typedef uint8_t u8;
typedef int QDF_STATUS;
enum { QDF_STATUS_SUCCESS, QDF_STATUS_E_INVAL, QDF_STATUS_E_AGAIN, SEND_FAILED };
enum pmo_offload_trigger { pmo_apps_suspend, pmo_apps_resume,
                           pmo_mc_list_change_notify, pmo_peer_disconnect };
#define QDF_MAC_ADDR_SIZE 6
#define QDF_IS_STATUS_ERROR(status) ((status) != QDF_STATUS_SUCCESS)
#define pmo_err(...)
#define qdf_mem_cmp memcmp
#define qdf_spin_lock_bh(lock) assert(++depth == 1)
#define qdf_spin_unlock_bh(lock) assert(--depth == 0)
#define pmo_vdev_get_priv(vdev) (&(vdev)->ctx)
struct qdf_mac_addr { u8 bytes[QDF_MAC_ADDR_SIZE]; };
"""

TARGET = """
struct pmo_psoc { struct { bool active_mode_offload; } psoc_cfg; };
struct pmo_vdev_priv_obj {
    struct pmo_psoc *pmo_psoc_ctx;
    struct pmo_mc_addr_list vdev_mc_list_req;
};
struct wlan_objmgr_vdev { struct pmo_vdev_priv_obj ctx; };
static int depth, calls, fail, commands[32];
static bool bulk, replace;
static QDF_STATUS send(struct wlan_objmgr_vdev *vdev, int cmd)
{
    assert(!depth && calls < 32);
    commands[calls++] = cmd;
    if (replace)
        vdev->ctx.vdev_mc_list_req.mc_addr[0].bytes[5]++;
    return calls == fail ? SEND_FAILED : QDF_STATUS_SUCCESS;
}
#define pmo_tgt_get_multiple_mc_filter_support(v) bulk
#define pmo_tgt_set_mc_filter_req(v,a) send(v, (a).bytes[5])
#define pmo_tgt_clear_mc_filter_req(v,a) send(v, -(a).bytes[5])
#define pmo_tgt_set_multiple_mc_filter_req(v,l) send(v, 100 + (l)->mc_cnt)
#define pmo_tgt_clear_multiple_mc_filter_req(v,l) send(v, -100 - (l)->mc_cnt)
"""

CASES = """
int main(void)
{
    struct pmo_psoc psoc = { .psoc_cfg.active_mode_offload = true };
    struct wlan_objmgr_vdev v = { .ctx.pmo_psoc_ctx = &psoc };
    struct pmo_mc_addr_list *list = &v.ctx.vdev_mc_list_req;
    struct pmo_mc_addr_list_params req = { .count = 4, .mc_addr = {
        {{1,0,0,0,0,1}}, {{0x33,0x33,0,0,0,2}},
        {{0x33,0x33,0,0,0,3}}, {{1,0,0,0,0,4}}
    }};
#define enable(trigger) pmo_core_handle_enable_mc_list_trigger(&v, trigger)
#define disable(trigger) pmo_core_handle_disable_mc_list_trigger(&v, trigger)
    assert(!enable(pmo_apps_suspend) && !disable(pmo_peer_disconnect));
    assert(!calls);
    assert(!pmo_core_cache_mc_addr_list_in_vdev_priv(&req, &v));
    assert(list->mc_cnt == 3 && !list->is_filter_applied);
    req.count = PMO_MAX_MC_ADDR_LIST + 1;
    assert(pmo_core_cache_mc_addr_list_in_vdev_priv(&req, &v) == QDF_STATUS_E_INVAL);
    assert(list->mc_cnt == 3);

    /* An early cached list is submitted on suspend. Undo a failed add. */
    fail = 3;
    assert(enable(pmo_apps_suspend) == SEND_FAILED && !list->is_filter_applied);
    assert(calls == 5 && !memcmp(commands, (int[]){1,3,4,-3,-1}, 5*sizeof(int)));
    assert(!enable(pmo_apps_suspend) && list->is_filter_applied);
    assert(!enable(pmo_apps_suspend) && !disable(pmo_apps_resume));
    assert(calls == 8 && list->is_filter_applied);
    fail = 11;
    assert(disable(pmo_mc_list_change_notify) == SEND_FAILED);
    assert(calls == 13 && list->is_filter_applied);
    assert(!memcmp(commands + 8, (int[]){-1,-3,-4,3,1}, 5*sizeof(int)));
    assert(!disable(pmo_peer_disconnect) && !list->is_filter_applied);

    /* Non-active offload stays deferred. Bulk errors also reach HDD. */
    psoc.psoc_cfg.active_mode_offload = false;
    bulk = true;
    assert(!enable(pmo_mc_list_change_notify) && calls == 16);
    fail = 17;
    assert(enable(pmo_apps_suspend) == SEND_FAILED && !list->is_filter_applied);
    assert(!enable(pmo_apps_suspend) && commands[17] == 103);
    fail = 19;
    assert(disable(pmo_apps_resume) == SEND_FAILED && list->is_filter_applied);
    assert(!disable(pmo_apps_resume) && commands[19] == -103);
    replace = true;
    assert(enable(pmo_apps_suspend) == QDF_STATUS_E_AGAIN);
    assert(!list->is_filter_applied && !depth);
    return 0;
}
"""


class PmoMulticastTest(unittest.TestCase):
    def test_rx_mode_change_survives_vdev_transition(self):
        src = (PMO.parents[1] / "core/hdd/src/wlan_hdd_main.c").read_text()
        callback = fragment(src, "static void hdd_set_multicast_list(", "\n}") + "\n}\n"
        run_fixture(HEADERS + """
struct hdd_adapter { bool mc_list_dirty; };
struct net_device { struct hdd_adapter adapter; };
struct osif_vdev_sync { int unused; };
static int busy, invalid, calls, stops;
#define WLAN_HDD_GET_PRIV_PTR(dev) (&(dev)->adapter)
#define osif_vdev_sync_op_start(dev, sync) (*(sync) = NULL, busy)
#define osif_vdev_sync_op_stop(sync) (++stops)
#define hdd_get_conparam() 0
#define QDF_GLOBAL_FTM_MODE 1
#define hdd_validate_adapter(adapter) invalid
#define hdd_debug(...) ((void)0)
static int hdd_sync_mc_addr_list(struct hdd_adapter *adapter, enum pmo_offload_trigger trigger)
{
    assert(!busy && !invalid && trigger == pmo_mc_list_change_notify);
    ++calls;
    adapter->mc_list_dirty = false;
    return 0;
}
""" + callback + """
int main(void)
{
    struct net_device dev = {0};
    busy = 1;
    hdd_set_multicast_list(&dev);
    assert(dev.adapter.mc_list_dirty && !calls && !stops);
    busy = 0;
    hdd_set_multicast_list(&dev);
    assert(!dev.adapter.mc_list_dirty && calls == 1 && stops == 1);
    invalid = 1;
    hdd_set_multicast_list(&dev);
    assert(dev.adapter.mc_list_dirty && calls == 1 && stops == 2);
    return 0;
}
""")

    def test_multicast_state_and_firmware_errors(self):
        src = (PMO / "core/src/wlan_pmo_mc_addr_filtering.c").read_text()
        public = (PMO / "dispatcher/inc/wlan_pmo_mc_addr_filtering_public_struct.h").read_text()
        fixture = "".join([
            HEADERS,
            fragment(public, "#define PMO_MAX_MC_ADDR_LIST", "struct pmo_mcast_filter_params {"),
            TARGET,
            fragment(src, "static QDF_STATUS pmo_core_cache_mc_addr_list_in_vdev_priv(",
                     "static QDF_STATUS pmo_core_flush_mc_addr_list_from_vdev_priv("),
            fragment(src, "static QDF_STATUS pmo_update_mc_addr(", "uint8_t pmo_core_max_mc_addr_supported("),
            fragment(src, "static QDF_STATUS pmo_core_handle_enable_mc_list_trigger(",
                     "QDF_STATUS pmo_core_enable_mc_addr_filtering_in_fwr("),
            fragment(src, "static QDF_STATUS pmo_core_handle_disable_mc_list_trigger(",
                     "QDF_STATUS pmo_core_disable_mc_addr_filtering_in_fwr("),
            CASES,
        ])
        run_fixture(fixture)
