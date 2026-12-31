# SPDX-License-Identifier: GPL-2.0-only
"""Source checks for the Pearl boot-attached DCP to PD handoff."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
QCOM = ROOT / "drivers/power/supply/qcom"
SMB = (QCOM / "smb5-lib.c").read_text()
PD = (ROOT / "drivers/usb/pd/policy_engine.c").read_text()


def function(source, name):
    start = re.search(rf"^(?:static )?[\w *]+\b{name}\([^;]*?\)\s*{{", source, re.M).start()
    return " ".join(source[start:source.index("\n}", start)].split())


class ChargingPolicy(unittest.TestCase):
    def test_boot_attached_dcp_does_not_limit_negotiated_pd(self):
        # Boot APSD status 0x41 (done + HVDCP timeout) and result 0x08,
        # with Rp high. The 2 A BC1.2 vote otherwise survives a 3 A PDO.
        regs = (QCOM / "smb5-reg.h").read_text()
        for bit, pos in (("APSD_DTC_STATUS_DONE_BIT", 0), ("QC_CHARGER_BIT", 1),
                         ("HVDCP_CHECK_TIMEOUT_BIT", 6), ("DCP_CHARGER_BIT", 3)):
            self.assertRegex(regs, rf"#define {bit}\s+BIT\({pos}\)")
        dts = (ROOT / "arch/arm64/boot/dts/qcom/sdmmagpie-idp.dtsi").read_text()
        self.assertIn("qcom,usb-icl-ua = <2000000>;", dts)
        self.assertRegex((QCOM / "battery.c").read_text(),
                         r'create_votable\("USB_ICL",\s*VOTE_MIN,')
        handoff = function(SMB, "smblib_set_pd_icl_locked")
        guard = handoff.index("PD_VOTER, active, active ? USBIN_100MA : 0)")
        fail = handoff.index("if (rc < 0 || !active || !(chg->wa_flags & PEARL_POWER_WA)")
        release = handoff.index("DCP_VOTER, false, 0)")
        self.assertLess(guard, fail)
        self.assertIn("chg->sink_src_mode != SINK_MODE) return rc;", handoff[fail:release])
        self.assertIn("is_client_vote_enabled(chg->usb_icl_votable, DCP_VOTER)",
                      handoff[fail:release])
        active = function(SMB, "smblib_set_prop_pd_active")
        self.assertIn("smblib_set_pd_icl_locked(chg, true); if (pearl && rc < 0) goto unlock;", active)
        self.assertIn("smblib_set_pd_icl_locked(chg, false)", active)

    def test_dcp_fallback_is_cable_scoped(self):
        handoff = function(SMB, "smblib_set_pd_icl_locked")
        self.assertIn("if (!active && chg->dcp_icl_deferred)", handoff)
        restore = handoff.index("DCP_VOTER, true, chg->dcp_icl_ua)")
        drop = handoff.index("PD_VOTER, active,")
        self.assertIn("if (rc < 0) return rc;", handoff[restore:drop])
        self.assertLess(handoff.index("lockdep_assert_held(&chg->ps_change_lock)"), restore)
        self.assertNotIn("vote_override(", handoff)
        unplug = function(SMB, "typec_src_removal")
        self.assertIn("chg->dcp_icl_deferred = false; vote(chg->usb_icl_votable, "
                      "DCP_VOTER, false, 0);", unplug)
        mode = function(SMB, "typec_attach_detach_irq_handler")
        self.assertLess(mode.index("chg->sink_src_mode = UNATTACHED_MODE;"),
                        mode.index("typec_src_removal(chg)"))
        self.assertIn("if (recheck_apsd) usb_source_change_irq_handler(irq, data);", mode)

    def test_pd_and_apsd_icl_operations_share_the_mutex(self):
        locked = "mutex_lock(&chg->ps_change_lock);"
        unlock = "mutex_unlock(&chg->ps_change_lock);"
        for name, sequence in (
                ("usb_source_change_irq_handler",
                 ("if (smblib_typec_detached(chg))", "if (chg->pd_active)",
                  "APSD_STATUS_REG", "update_sw_icl_max(", "smblib_handle_hvdcp_check_timeout(",
                  unlock, "smblib_notify_apsd_done(")),
                ("smblib_set_prop_pd_active",
                 ("WRITE_ONCE(chg->pd_active,", "update_sw_icl_max(",
                  "smblib_set_pd_icl_locked(chg, true)", "SW_ICL_MAX_VOTER, false",
                  "smblib_set_pd_icl_locked(chg, false)", unlock, "smblib_select_sec_charger(")),
                ("typec_state_change_irq_handler",
                 ("smblib_get_prop_typec_mode(", "smblib_handle_rp_change(", unlock)),
                ("smblib_set_prop_sdp_current_max",
                 ("smblib_typec_detached(", "smblib_handle_usb_current(", unlock)),
                ("typec_src_removal",
                 ("SW_ICL_MAX_VOTER, true", "PD_VOTER, false", "DCP_VOTER, false", unlock))):
            body = function(SMB, name)
            with self.subTest(name=name):
                pos = body.index(locked)
                for step in sequence:
                    pos = body.index(step, pos) + len(step)
        for helper in ("update_sw_icl_max", "smblib_handle_hvdcp_check_timeout"):
            self.assertIn("lockdep_assert_held(&chg->ps_change_lock);",
                          function(SMB, helper))

    def test_spr_query_keeps_the_legacy_format_and_selects_no_pdo(self):
        self.assertRegex(PD, r"#define PD_SRC_CAP_EXT_DB_LEN\s+24\b")
        self.assertRegex(PD, r"#define PD_SRC_CAP_EXT_DB_LEN_31\s+25\b")
        body = function(PD, "pd_src_cap_ext_reply")
        self.assertIn("port->query != &pd->send_get_src_cap_ext", body)
        self.assertIn("READ_ONCE(pd->send_get_src_cap_ext)) goto out;", body)
        self.assertIn("msg->data_len != PD_SRC_CAP_EXT_DB_LEN && "
                      "msg->data_len != PD_SRC_CAP_EXT_DB_LEN_31", body)
        self.assertIn("memcpy(pd->src_cap_ext_db, msg->payload, sizeof(pd->src_cap_ext_db))",
                      body)
        receive = function(PD, "pd_ext_msg_received")
        self.assertIn("if (IS_EXT(rx_msg, MSG_SOURCE_CAPABILITIES_EXTENDED)) "
                      "{ rx_msg->data_len = 0; goto queue_rx;", receive)
        for result in ("-EPROTO", "-EOPNOTSUPP"):
            self.assertLess(body.index(result), body.index("pd_finish_query_locked(port, ret)"))
        self.assertNotIn("pd_select_pdo(", body)
        self.assertNotIn("power_supply_set_property(", body)
        self.assertIn("pd_select_pdo(pd, 1, 0, 0)", function(PD, "pd_eval_src_caps"))
        self.assertRegex(PD, r"#define PEARL_FIXED_SINK_MAX_MW\s+18000\b")
        self.assertIn("i < PD_SRC_CAP_EXT_DB_LEN;", function(PD, "get_src_cap_ext_show"))
