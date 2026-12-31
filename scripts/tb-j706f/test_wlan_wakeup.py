# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for the WCN3990 RX suspend decision. No WLAN device needed."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest


WLAN = Path(__file__).resolve().parents[2] / "drivers/staging/qcacld-3.0/core"
PMO = WLAN.parent / "components/pmo/core"


def function(src, declaration):
    start = src.index(declaration)
    return src[start:src.index("\n}", start) + 2]


HEADERS = """
#include <assert.h>
#include <arpa/inet.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <stdbool.h>
#include <string.h>
struct in_ifaddr { __be32 ifa_local; struct in_ifaddr *ifa_next; };
struct in_device { struct in_ifaddr *ifa_list; };
struct sk_buff {
    int pkt_type;
    __be16 protocol;
    struct in_device *dev;
    unsigned char data[28];
    size_t len;
};

static int depth;
#define rcu_read_lock() assert(++depth == 1)
#define rcu_read_unlock() assert(--depth == 0)
#define __in_dev_get_rcu(dev) (assert(depth == 1), (dev))
#define for_ifa(d) for (struct in_ifaddr *ifa = (d)->ifa_list; ifa; ifa = ifa->ifa_next)
#define endfor_ifa(d)
static int skb_copy_bits(struct sk_buff *skb, int offset, void *dst, size_t len)
{
    if (offset + len > skb->len)
        return -1;
    memcpy(dst, skb->data + offset, len);
    return 0;
}
"""

CASES = """
int main(void)
{
    struct in_ifaddr secondary = {htonl(2), NULL}, primary = {htonl(1), &secondary};
    struct in_device dev = { &primary };
    struct sk_buff skb = {.dev = &dev, .len = sizeof(skb.data)};
    struct arphdr arp = {
        .ar_hrd = htons(ARPHRD_ETHER), .ar_pro = htons(ETH_P_IP),
        .ar_hln = ETH_ALEN, .ar_pln = 4, .ar_op = htons(ARPOP_REQUEST),
    };

    /* A unicast packet always gets the configured handoff interval. */
    skb.protocol = htons(ETH_P_IP);
    skb.pkt_type = PACKET_HOST;
    assert(hdd_is_rx_wake_lock_needed(&skb));

    /* The payload can resemble ARP even when the protocol is unrelated. */
    memcpy(skb.data, &arp, sizeof(arp));
    memcpy(skb.data + 24, &primary.ifa_local, 4);
    skb.pkt_type = PACKET_MULTICAST;
    assert(!hdd_is_rx_wake_lock_needed(&skb));
    skb.pkt_type = PACKET_BROADCAST;
    assert(!hdd_is_rx_wake_lock_needed(&skb));
    skb.protocol = htons(ETH_P_ARP);
    assert(hdd_is_rx_wake_lock_needed(&skb));
    memcpy(skb.data + 24, &secondary.ifa_local, 4);
    assert(hdd_is_rx_wake_lock_needed(&skb));
    skb.dev = NULL;
    assert(!hdd_is_rx_wake_lock_needed(&skb));
    skb.dev = &dev;
    for (skb.len = 0; skb.len < sizeof(skb.data); ++skb.len)
        assert(!hdd_is_rx_wake_lock_needed(&skb));
    skb.data[27] = 3;
    assert(!hdd_is_rx_wake_lock_needed(&skb));
    skb.data[27] = 1;
    skb.data[7] = ARPOP_REPLY;
    assert(!hdd_is_rx_wake_lock_needed(&skb));
    assert(depth == 0);
    return 0;
}
"""


class WlanWakeupTest(unittest.TestCase):
    def test_rx_wake_selection(self):
        src = (WLAN / "hdd/src/wlan_hdd_tx_rx.c").read_text()
        start = src.index("static bool hdd_is_arp_local(")
        end = src.index("\n}", src.index("static bool hdd_is_rx_wake_lock_needed(")) + 2
        with TemporaryDirectory() as tmp:
            binary = Path(tmp) / "rx-test"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c",
                            "-", "-o", str(binary)], input=HEADERS + src[start:end] + CASES,
                           text=True, check=True)
            subprocess.run([binary], cwd=tmp, check=True)

    def test_firmware_wakeup_still_vetoes_suspend(self):
        src = (WLAN / "hdd/src/wlan_hdd_driver_ops.c").read_text()
        start = src.index("int wlan_hdd_bus_suspend_noirq(void)\n{")
        fn = src[start:src.index("\n}", start)]
        pending = fn.index("ucfg_pmo_psoc_is_target_wake_up_received(")
        self.assertRegex(fn[pending:fn.index("wma_critical_events_in_flight()")],
                         r"if \(errno\)\s+goto resume_hif_noirq;")
        self.assertIn("hif_bus_resume_noirq(hif_ctx)", fn)
        self.assertIn("return errno;", fn)

    def test_system_wow_first_wakeup_is_one_shot(self):
        src = (PMO / "src/wlan_pmo_suspend_resume.c").read_text()
        enable = function(src, "\npmo_core_enable_wow_in_fw(")
        arm = enable.index("qdf_atomic_set_bit(0, &psoc_ctx->wow.system_wake_armed)")
        self.assertIn("type == QDF_SYSTEM_SUSPEND && !wow_params->is_unit_test", enable[:arm])
        self.assertIn("== QDF_BUS_TYPE_SNOC", enable[:arm])
        self.assertLess(arm, enable.index("pmo_tgt_psoc_send_wow_enable_req("))
        self.assertIn("qdf_atomic_clear_bit(0, &psoc_ctx->wow.system_wake_armed)", enable[arm:])
        wake = function(src, "void pmo_core_psoc_handle_initial_wake_up(")
        latch = wake.index("pmo_core_update_wow_initial_wake_up(psoc_ctx, 1)")
        self.assertLess(latch, wake.index("qdf_atomic_test_and_clear_bit("))
        self.assertRegex(wake, r"if \(qdf_atomic_test_and_clear_bit\(0, "
                               r"&psoc_ctx->wow.system_wake_armed\)\)\s+qdf_pm_system_wakeup\(\);")
        self.assertNotIn("wake_lock", wake)
        for fn in ("pmo_core_psoc_bus_resume_req", "pmo_core_psoc_clear_target_wake_up"):
            self.assertIn("pmo_core_update_wow_initial_wake_up(psoc_ctx, 0)",
                          function(src, " " + fn + "(struct wlan_objmgr_psoc"))
        clear = function((PMO / "inc/wlan_pmo_wow.h").read_text(),
                         "\nvoid pmo_core_update_wow_initial_wake_up(")
        self.assertRegex(clear, r"if \(!value\)\s+qdf_atomic_clear_bit\(")

    def test_android_multicast_add_allows_and_remove_filters_v4_only(self):
        ioctl = (WLAN / "hdd/src/wlan_hdd_ioctl.c").read_text()
        for cmd, allow in (("add", "true"), ("remove", "false")):
            fn = function(ioctl, f"static int drv_cmd_rx_filter_{cmd}(")
            self.assertIn(f"hdd_driver_rxfilter_command_handler(command, adapter, {allow})", fn)
        command = function(ioctl, "static int hdd_driver_rxfilter_command_handler(")
        self.assertEqual(command.count("case "), 1)
        self.assertIn("case 2:", command)
        setter = function(ioctl, "static int hdd_set_rx_filter(")
        self.assertIn("adapter->filter_ipv4_multicast = !allow;", setter)
        self.assertNotIn("sme_8023_multicast_list", setter)
        call = "hdd_sync_mc_addr_list(adapter, pmo_mc_list_change_notify)"
        self.assertLess(setter.index("netif_addr_lock_bh("), setter.index(call))
        self.assertLess(setter.index(call), setter.index("netif_addr_unlock_bh("))
        main = (WLAN / "hdd/src/wlan_hdd_main.c").read_text()
        self.assertIn(call, function(main, "static void hdd_set_multicast_list("))
        create = function(main, "int hdd_vdev_create(struct hdd_adapter *adapter)")
        self.assertLess(create.index("qdf_spin_unlock_bh(&adapter->vdev_lock)"),
                        create.index("adapter->mc_list_dirty = true;"))
        power = (WLAN / "hdd/src/wlan_hdd_power.c").read_text()
        collect = function(power, "static void hdd_collect_mc_addrs(")
        for token in ("IFF_ALLMULTI | IFF_PROMISC", "ucfg_pmo_max_mc_addr_supported(",
                      "netdev_for_each_mc_addr(", "filter_ipv4_multicast", "ha->addr[0] == 0x01",
                      "ha->addr[1] == 0", "ha->addr[2] == 0x5e", "!(ha->addr[3] & 0x80)"):
            self.assertIn(token, collect)
        sync = function(power, "int hdd_sync_mc_addr_list(")
        clear = sync.index("ucfg_pmo_disable_mc_addr_filtering_in_fwr(")
        cache = sync.index("ucfg_pmo_cache_mc_addr_list(")
        self.assertIn("return qdf_status_to_os_return(status);", sync[clear:cache])
        self.assertLess(cache, sync.index("adapter->mc_list_dirty = false;"))
