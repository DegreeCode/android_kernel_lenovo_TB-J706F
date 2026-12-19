// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2018, The Linux Foundation. All rights reserved.*/

#include <linux/cleanup.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_domain.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <soc/qcom/cmd-db.h>
#include <soc/qcom/rpmh.h>
#include <dt-bindings/power/qcom-rpmpd.h>
#include <dt-bindings/power/qcom,rpmhpd.h>

#define domain_to_rpmhpd(domain) container_of(domain, struct rpmhpd, pd)

#define RPMH_ARC_MAX_LEVELS	16

/**
 * struct rpmhpd - top level RPMh power domain resource data structure
 * @dev:		rpmh power domain controller device
 * @pd:			generic_pm_domain corresponding to the power domain
 * @parent:		generic_pm_domain corresponding to the parent's power domain
 * @peer:		A peer power domain in case Active only Voting is
 *			supported
 * @active_only:	True if it represents an Active only peer
 * @corner:		current corner
 * @active_corner:	current active corner
 * @enable_corner:	lowest non-zero corner
 * @level:		An array of level (vlvl) to corner (hlvl) mappings
 *			derived from cmd-db
 * @level_count:	Number of levels supported by the power domain. max
 *			being 16 (0 - 15)
 * @enabled:		true if the power domain is enabled
 * @res_name:		Resource name used for cmd-db lookup
 * @addr:		Resource address as looped up using resource name from
 *			cmd-db
 * @state_synced:	Indicator that sync_state has been invoked for the rpmhpd resource
 */
struct rpmhpd {
	struct device	*dev;
	struct generic_pm_domain pd;
	struct generic_pm_domain *parent;
	struct rpmhpd	*peer;
	const bool	active_only;
	unsigned int	corner;
	unsigned int	active_corner;
	unsigned int	enable_corner;
	u32		level[RPMH_ARC_MAX_LEVELS];
	size_t		level_count;
	bool		enabled;
	const char	*res_name;
	u32		addr;
	bool		state_synced;
};

struct rpmhpd_desc {
	struct rpmhpd **rpmhpds;
	size_t num_pds;
};

static DEFINE_MUTEX(rpmhpd_lock);

/* RPMH powerdomains */

static struct rpmhpd cx_ao;
static struct rpmhpd mx;
static struct rpmhpd mx_ao;
static struct rpmhpd cx = {
	.pd = { .name = "cx", },
	.peer = &cx_ao,
	.res_name = "cx.lvl",
};

static struct rpmhpd cx_ao = {
	.pd = { .name = "cx_ao", },
	.active_only = true,
	.peer = &cx,
	.res_name = "cx.lvl",
};

static struct rpmhpd cx_ao_w_mx_parent;
static struct rpmhpd cx_w_mx_parent = {
	.pd = { .name = "cx", },
	.peer = &cx_ao_w_mx_parent,
	.parent = &mx.pd,
	.res_name = "cx.lvl",
};

static struct rpmhpd cx_ao_w_mx_parent = {
	.pd = { .name = "cx_ao", },
	.active_only = true,
	.peer = &cx_w_mx_parent,
	.parent = &mx_ao.pd,
	.res_name = "cx.lvl",
};

static struct rpmhpd ebi = {
	.pd = { .name = "ebi", },
	.res_name = "ebi.lvl",
};

static struct rpmhpd gfx = {
	.pd = { .name = "gfx", },
	.res_name = "gfx.lvl",
};

static struct rpmhpd lcx = {
	.pd = { .name = "lcx", },
	.res_name = "lcx.lvl",
};

static struct rpmhpd lmx = {
	.pd = { .name = "lmx", },
	.res_name = "lmx.lvl",
};

static struct rpmhpd mmcx_ao;
static struct rpmhpd mmcx = {
	.pd = { .name = "mmcx", },
	.peer = &mmcx_ao,
	.res_name = "mmcx.lvl",
};

static struct rpmhpd mmcx_ao = {
	.pd = { .name = "mmcx_ao", },
	.active_only = true,
	.peer = &mmcx,
	.res_name = "mmcx.lvl",
};

static struct rpmhpd mmcx_ao_w_cx_parent;
static struct rpmhpd mmcx_w_cx_parent = {
	.pd = { .name = "mmcx", },
	.peer = &mmcx_ao_w_cx_parent,
	.parent = &cx.pd,
	.res_name = "mmcx.lvl",
};

static struct rpmhpd mmcx_ao_w_cx_parent = {
	.pd = { .name = "mmcx_ao", },
	.active_only = true,
	.peer = &mmcx_w_cx_parent,
	.parent = &cx_ao.pd,
	.res_name = "mmcx.lvl",
};

static struct rpmhpd mss = {
	.pd = { .name = "mss", },
	.res_name = "mss.lvl",
};

static struct rpmhpd mx_ao;
static struct rpmhpd mx = {
	.pd = { .name = "mx", },
	.peer = &mx_ao,
	.res_name = "mx.lvl",
};

static struct rpmhpd mx_ao = {
	.pd = { .name = "mx_ao", },
	.active_only = true,
	.peer = &mx,
	.res_name = "mx.lvl",
};

static struct rpmhpd mxc_ao;
static struct rpmhpd mxc = {
	.pd = { .name = "mxc", },
	.peer = &mxc_ao,
	.res_name = "mxc.lvl",
};

static struct rpmhpd mxc_ao = {
	.pd = { .name = "mxc_ao", },
	.active_only = true,
	.peer = &mxc,
	.res_name = "mxc.lvl",
};

static struct rpmhpd nsp = {
	.pd = { .name = "nsp", },
	.res_name = "nsp.lvl",
};

static struct rpmhpd nsp0 = {
	.pd = { .name = "nsp0", },
	.res_name = "nsp0.lvl",
};

static struct rpmhpd nsp1 = {
	.pd = { .name = "nsp1", },
	.res_name = "nsp1.lvl",
};

static struct rpmhpd nsp2 = {
	.pd = { .name = "nsp2", },
	.res_name = "nsp2.lvl",
};

static struct rpmhpd qphy = {
	.pd = { .name = "qphy", },
	.res_name = "qphy.lvl",
};

static struct rpmhpd gmxc = {
	.pd = { .name = "gmxc", },
	.res_name = "gmxc.lvl",
};

/* Milos RPMH powerdomains */
static struct rpmhpd *milos_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc milos_desc = {
	.rpmhpds = milos_rpmhpds,
	.num_pds = ARRAY_SIZE(milos_rpmhpds),
};

/* SA8540P RPMH powerdomains */
static struct rpmhpd *sa8540p_rpmhpds[] = {
	[SC8280XP_CX] = &cx,
	[SC8280XP_CX_AO] = &cx_ao,
	[SC8280XP_EBI] = &ebi,
	[SC8280XP_LCX] = &lcx,
	[SC8280XP_LMX] = &lmx,
	[SC8280XP_MMCX] = &mmcx,
	[SC8280XP_MMCX_AO] = &mmcx_ao,
	[SC8280XP_MX] = &mx,
	[SC8280XP_MX_AO] = &mx_ao,
	[SC8280XP_MXC] = &mxc,
	[SC8280XP_MXC_AO] = &mxc_ao,
	[SC8280XP_NSP] = &nsp,
};

static const struct rpmhpd_desc sa8540p_desc = {
	.rpmhpds = sa8540p_rpmhpds,
	.num_pds = ARRAY_SIZE(sa8540p_rpmhpds),
};

/* SA8775P RPMH power domains */
static struct rpmhpd *sa8775p_rpmhpds[] = {
	[SA8775P_CX] = &cx,
	[SA8775P_CX_AO] = &cx_ao,
	[SA8775P_EBI] = &ebi,
	[SA8775P_GFX] = &gfx,
	[SA8775P_LCX] = &lcx,
	[SA8775P_LMX] = &lmx,
	[SA8775P_MMCX] = &mmcx,
	[SA8775P_MMCX_AO] = &mmcx_ao,
	[SA8775P_MXC] = &mxc,
	[SA8775P_MXC_AO] = &mxc_ao,
	[SA8775P_MX] = &mx,
	[SA8775P_MX_AO] = &mx_ao,
	[SA8775P_NSP0] = &nsp0,
	[SA8775P_NSP1] = &nsp1,
};

static const struct rpmhpd_desc sa8775p_desc = {
	.rpmhpds = sa8775p_rpmhpds,
	.num_pds = ARRAY_SIZE(sa8775p_rpmhpds),
};

/* SAR2130P RPMH powerdomains */
static struct rpmhpd *sar2130p_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_NSP] = &nsp,
	[RPMHPD_QPHY] = &qphy,
};

static const struct rpmhpd_desc sar2130p_desc = {
	.rpmhpds = sar2130p_rpmhpds,
	.num_pds = ARRAY_SIZE(sar2130p_rpmhpds),
};

/* SDM670 RPMH powerdomains */
static struct rpmhpd *sdm670_rpmhpds[] = {
	[SDM670_CX] = &cx_w_mx_parent,
	[SDM670_CX_AO] = &cx_ao_w_mx_parent,
	[SDM670_GFX] = &gfx,
	[SDM670_LCX] = &lcx,
	[SDM670_LMX] = &lmx,
	[SDM670_MSS] = &mss,
	[SDM670_MX] = &mx,
	[SDM670_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sdm670_desc = {
	.rpmhpds = sdm670_rpmhpds,
	.num_pds = ARRAY_SIZE(sdm670_rpmhpds),
};

/* SDM845 RPMH powerdomains */
static struct rpmhpd *sdm845_rpmhpds[] = {
	[SDM845_CX] = &cx_w_mx_parent,
	[SDM845_CX_AO] = &cx_ao_w_mx_parent,
	[SDM845_EBI] = &ebi,
	[SDM845_GFX] = &gfx,
	[SDM845_LCX] = &lcx,
	[SDM845_LMX] = &lmx,
	[SDM845_MSS] = &mss,
	[SDM845_MX] = &mx,
	[SDM845_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sdm845_desc = {
	.rpmhpds = sdm845_rpmhpds,
	.num_pds = ARRAY_SIZE(sdm845_rpmhpds),
};

/* SDX55 RPMH powerdomains */
static struct rpmhpd *sdx55_rpmhpds[] = {
	[SDX55_CX] = &cx_w_mx_parent,
	[SDX55_MSS] = &mss,
	[SDX55_MX] = &mx,
};

static const struct rpmhpd_desc sdx55_desc = {
	.rpmhpds = sdx55_rpmhpds,
	.num_pds = ARRAY_SIZE(sdx55_rpmhpds),
};

/* SDX65 RPMH powerdomains */
static struct rpmhpd *sdx65_rpmhpds[] = {
	[SDX65_CX] = &cx_w_mx_parent,
	[SDX65_CX_AO] = &cx_ao_w_mx_parent,
	[SDX65_MSS] = &mss,
	[SDX65_MX] = &mx,
	[SDX65_MX_AO] = &mx_ao,
	[SDX65_MXC] = &mxc,
};

static const struct rpmhpd_desc sdx65_desc = {
	.rpmhpds = sdx65_rpmhpds,
	.num_pds = ARRAY_SIZE(sdx65_rpmhpds),
};

/* SDX75 RPMH powerdomains */
static struct rpmhpd *sdx75_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
};

static const struct rpmhpd_desc sdx75_desc = {
	.rpmhpds = sdx75_rpmhpds,
	.num_pds = ARRAY_SIZE(sdx75_rpmhpds),
};

/* SM4450 RPMH powerdomains */
static struct rpmhpd *sm4450_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
};

static const struct rpmhpd_desc sm4450_desc = {
	.rpmhpds = sm4450_rpmhpds,
	.num_pds = ARRAY_SIZE(sm4450_rpmhpds),
};

/* SM6350 RPMH powerdomains */
static struct rpmhpd *sm6350_rpmhpds[] = {
	[SM6350_CX] = &cx_w_mx_parent,
	[SM6350_GFX] = &gfx,
	[SM6350_LCX] = &lcx,
	[SM6350_LMX] = &lmx,
	[SM6350_MSS] = &mss,
	[SM6350_MX] = &mx,
};

static const struct rpmhpd_desc sm6350_desc = {
	.rpmhpds = sm6350_rpmhpds,
	.num_pds = ARRAY_SIZE(sm6350_rpmhpds),
};

/* SM7150 RPMH powerdomains */
static struct rpmhpd *sm7150_rpmhpds[] = {
	[RPMHPD_CX] = &cx_w_mx_parent,
	[RPMHPD_CX_AO] = &cx_ao_w_mx_parent,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MSS] = &mss,
};

static const struct rpmhpd_desc sm7150_desc = {
	.rpmhpds = sm7150_rpmhpds,
	.num_pds = ARRAY_SIZE(sm7150_rpmhpds),
};

/* SM8150 RPMH powerdomains */
static struct rpmhpd *sm8150_rpmhpds[] = {
	[SM8150_CX] = &cx_w_mx_parent,
	[SM8150_CX_AO] = &cx_ao_w_mx_parent,
	[SM8150_EBI] = &ebi,
	[SM8150_GFX] = &gfx,
	[SM8150_LCX] = &lcx,
	[SM8150_LMX] = &lmx,
	[SM8150_MMCX] = &mmcx,
	[SM8150_MMCX_AO] = &mmcx_ao,
	[SM8150_MSS] = &mss,
	[SM8150_MX] = &mx,
	[SM8150_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sm8150_desc = {
	.rpmhpds = sm8150_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8150_rpmhpds),
};

static struct rpmhpd *sa8155p_rpmhpds[] = {
	[SA8155P_CX] = &cx_w_mx_parent,
	[SA8155P_CX_AO] = &cx_ao_w_mx_parent,
	[SA8155P_EBI] = &ebi,
	[SA8155P_GFX] = &gfx,
	[SA8155P_MSS] = &mss,
	[SA8155P_MX] = &mx,
	[SA8155P_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sa8155p_desc = {
	.rpmhpds = sa8155p_rpmhpds,
	.num_pds = ARRAY_SIZE(sa8155p_rpmhpds),
};

/* SM8250 RPMH powerdomains */
static struct rpmhpd *sm8250_rpmhpds[] = {
	[RPMHPD_CX] = &cx_w_mx_parent,
	[RPMHPD_CX_AO] = &cx_ao_w_mx_parent,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx,
	[RPMHPD_MMCX_AO] = &mmcx_ao,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sm8250_desc = {
	.rpmhpds = sm8250_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8250_rpmhpds),
};

/* SM8350 Power domains */
static struct rpmhpd *sm8350_rpmhpds[] = {
	[RPMHPD_CX] = &cx_w_mx_parent,
	[RPMHPD_CX_AO] = &cx_ao_w_mx_parent,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx,
	[RPMHPD_MMCX_AO] = &mmcx_ao,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
};

static const struct rpmhpd_desc sm8350_desc = {
	.rpmhpds = sm8350_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8350_rpmhpds),
};

/* SM8450 RPMH powerdomains */
static struct rpmhpd *sm8450_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
};

static const struct rpmhpd_desc sm8450_desc = {
	.rpmhpds = sm8450_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8450_rpmhpds),
};

/* SM8550 RPMH powerdomains */
static struct rpmhpd *sm8550_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_NSP] = &nsp,
};

static const struct rpmhpd_desc sm8550_desc = {
	.rpmhpds = sm8550_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8550_rpmhpds),
};

/* SM8650 RPMH powerdomains */
static struct rpmhpd *sm8650_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_NSP] = &nsp,
	[RPMHPD_NSP2] = &nsp2,
};

static const struct rpmhpd_desc sm8650_desc = {
	.rpmhpds = sm8650_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8650_rpmhpds),
};

/* SM8750 RPMH powerdomains */
static struct rpmhpd *sm8750_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_GMXC] = &gmxc,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_NSP] = &nsp,
	[RPMHPD_NSP2] = &nsp2,
};

static const struct rpmhpd_desc sm8750_desc = {
	.rpmhpds = sm8750_rpmhpds,
	.num_pds = ARRAY_SIZE(sm8750_rpmhpds),
};

/* QDU1000/QRU1000 RPMH powerdomains */
static struct rpmhpd *qdu1000_rpmhpds[] = {
	[QDU1000_CX] = &cx,
	[QDU1000_EBI] = &ebi,
	[QDU1000_MSS] = &mss,
	[QDU1000_MX] = &mx,
};

static const struct rpmhpd_desc qdu1000_desc = {
	.rpmhpds = qdu1000_rpmhpds,
	.num_pds = ARRAY_SIZE(qdu1000_rpmhpds),
};

/* SC7180 RPMH powerdomains */
static struct rpmhpd *sc7180_rpmhpds[] = {
	[SC7180_CX] = &cx_w_mx_parent,
	[SC7180_CX_AO] = &cx_ao_w_mx_parent,
	[SC7180_GFX] = &gfx,
	[SC7180_LCX] = &lcx,
	[SC7180_LMX] = &lmx,
	[SC7180_MSS] = &mss,
	[SC7180_MX] = &mx,
	[SC7180_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sc7180_desc = {
	.rpmhpds = sc7180_rpmhpds,
	.num_pds = ARRAY_SIZE(sc7180_rpmhpds),
};

/* SC7280 RPMH powerdomains */
static struct rpmhpd *sc7280_rpmhpds[] = {
	[SC7280_CX] = &cx,
	[SC7280_CX_AO] = &cx_ao,
	[SC7280_EBI] = &ebi,
	[SC7280_GFX] = &gfx,
	[SC7280_LCX] = &lcx,
	[SC7280_LMX] = &lmx,
	[SC7280_MSS] = &mss,
	[SC7280_MX] = &mx,
	[SC7280_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sc7280_desc = {
	.rpmhpds = sc7280_rpmhpds,
	.num_pds = ARRAY_SIZE(sc7280_rpmhpds),
};

/* SC8180x RPMH powerdomains */
static struct rpmhpd *sc8180x_rpmhpds[] = {
	[SC8180X_CX] = &cx_w_mx_parent,
	[SC8180X_CX_AO] = &cx_ao_w_mx_parent,
	[SC8180X_EBI] = &ebi,
	[SC8180X_GFX] = &gfx,
	[SC8180X_LCX] = &lcx,
	[SC8180X_LMX] = &lmx,
	[SC8180X_MMCX] = &mmcx,
	[SC8180X_MMCX_AO] = &mmcx_ao,
	[SC8180X_MSS] = &mss,
	[SC8180X_MX] = &mx,
	[SC8180X_MX_AO] = &mx_ao,
};

static const struct rpmhpd_desc sc8180x_desc = {
	.rpmhpds = sc8180x_rpmhpds,
	.num_pds = ARRAY_SIZE(sc8180x_rpmhpds),
};

/* SC8280xp RPMH powerdomains */
static struct rpmhpd *sc8280xp_rpmhpds[] = {
	[SC8280XP_CX] = &cx,
	[SC8280XP_CX_AO] = &cx_ao,
	[SC8280XP_EBI] = &ebi,
	[SC8280XP_GFX] = &gfx,
	[SC8280XP_LCX] = &lcx,
	[SC8280XP_LMX] = &lmx,
	[SC8280XP_MMCX] = &mmcx,
	[SC8280XP_MMCX_AO] = &mmcx_ao,
	[SC8280XP_MX] = &mx,
	[SC8280XP_MX_AO] = &mx_ao,
	[SC8280XP_MXC] = &mxc,
	[SC8280XP_MXC_AO] = &mxc_ao,
	[SC8280XP_NSP] = &nsp,
	[SC8280XP_QPHY] = &qphy,
};

static const struct rpmhpd_desc sc8280xp_desc = {
	.rpmhpds = sc8280xp_rpmhpds,
	.num_pds = ARRAY_SIZE(sc8280xp_rpmhpds),
};

/* Glymur RPMH powerdomains */
static struct rpmhpd *glymur_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx,
	[RPMHPD_MMCX_AO] = &mmcx_ao,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_MSS] = &mss,
	[RPMHPD_NSP] = &nsp,
	[RPMHPD_NSP2] = &nsp2,
	[RPMHPD_GMXC] = &gmxc,
};

static const struct rpmhpd_desc glymur_desc = {
	.rpmhpds = glymur_rpmhpds,
	.num_pds = ARRAY_SIZE(glymur_rpmhpds),
};

/* X1E80100 RPMH powerdomains */
static struct rpmhpd *x1e80100_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx,
	[RPMHPD_MMCX_AO] = &mmcx_ao,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_NSP] = &nsp,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_GMXC] = &gmxc,
};

static const struct rpmhpd_desc x1e80100_desc = {
	.rpmhpds = x1e80100_rpmhpds,
	.num_pds = ARRAY_SIZE(x1e80100_rpmhpds),
};

/* QCS8300 RPMH power domains */
static struct rpmhpd *qcs8300_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
	[RPMHPD_EBI] = &ebi,
	[RPMHPD_GFX] = &gfx,
	[RPMHPD_LCX] = &lcx,
	[RPMHPD_LMX] = &lmx,
	[RPMHPD_MMCX] = &mmcx_w_cx_parent,
	[RPMHPD_MMCX_AO] = &mmcx_ao_w_cx_parent,
	[RPMHPD_MXC] = &mxc,
	[RPMHPD_MXC_AO] = &mxc_ao,
	[RPMHPD_MX] = &mx,
	[RPMHPD_MX_AO] = &mx_ao,
	[RPMHPD_NSP0] = &nsp0,
	[RPMHPD_NSP1] = &nsp1,
};

static const struct rpmhpd_desc qcs8300_desc = {
	.rpmhpds = qcs8300_rpmhpds,
	.num_pds = ARRAY_SIZE(qcs8300_rpmhpds),
};

/* QCS615 RPMH powerdomains */
static struct rpmhpd *qcs615_rpmhpds[] = {
	[RPMHPD_CX] = &cx,
	[RPMHPD_CX_AO] = &cx_ao,
};

static const struct rpmhpd_desc qcs615_desc = {
	.rpmhpds = qcs615_rpmhpds,
	.num_pds = ARRAY_SIZE(qcs615_rpmhpds),
};

static const struct of_device_id rpmhpd_match_table[] = {
	{ .compatible = "qcom,glymur-rpmhpd", .data = &glymur_desc },
	{ .compatible = "qcom,milos-rpmhpd", .data = &milos_desc },
	{ .compatible = "qcom,qcs615-rpmhpd", .data = &qcs615_desc },
	{ .compatible = "qcom,qcs8300-rpmhpd", .data = &qcs8300_desc },
	{ .compatible = "qcom,qdu1000-rpmhpd", .data = &qdu1000_desc },
	{ .compatible = "qcom,sa8155p-rpmhpd", .data = &sa8155p_desc },
	{ .compatible = "qcom,sa8540p-rpmhpd", .data = &sa8540p_desc },
	{ .compatible = "qcom,sa8775p-rpmhpd", .data = &sa8775p_desc },
	{ .compatible = "qcom,sar2130p-rpmhpd", .data = &sar2130p_desc},
	{ .compatible = "qcom,sc7180-rpmhpd", .data = &sc7180_desc },
	{ .compatible = "qcom,sc7280-rpmhpd", .data = &sc7280_desc },
	{ .compatible = "qcom,sc8180x-rpmhpd", .data = &sc8180x_desc },
	{ .compatible = "qcom,sc8280xp-rpmhpd", .data = &sc8280xp_desc },
	{ .compatible = "qcom,sdm670-rpmhpd", .data = &sdm670_desc },
	{ .compatible = "qcom,sdm845-rpmhpd", .data = &sdm845_desc },
	{ .compatible = "qcom,sdx55-rpmhpd", .data = &sdx55_desc},
	{ .compatible = "qcom,sdx65-rpmhpd", .data = &sdx65_desc},
	{ .compatible = "qcom,sdx75-rpmhpd", .data = &sdx75_desc},
	{ .compatible = "qcom,sm4450-rpmhpd", .data = &sm4450_desc },
	{ .compatible = "qcom,sm6350-rpmhpd", .data = &sm6350_desc },
	{ .compatible = "qcom,sm7150-rpmhpd", .data = &sm7150_desc },
	{ .compatible = "qcom,sm8150-rpmhpd", .data = &sm8150_desc },
	{ .compatible = "qcom,sm8250-rpmhpd", .data = &sm8250_desc },
	{ .compatible = "qcom,sm8350-rpmhpd", .data = &sm8350_desc },
	{ .compatible = "qcom,sm8450-rpmhpd", .data = &sm8450_desc },
	{ .compatible = "qcom,sm8550-rpmhpd", .data = &sm8550_desc },
	{ .compatible = "qcom,sm8650-rpmhpd", .data = &sm8650_desc },
	{ .compatible = "qcom,sm8750-rpmhpd", .data = &sm8750_desc },
	{ .compatible = "qcom,x1e80100-rpmhpd", .data = &x1e80100_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, rpmhpd_match_table);

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
static int j706f_owner_capture(struct rpmhpd *pd, int state, const struct tcs_cmd *cmd,
			       bool sync);
#endif

static int rpmhpd_send_corner(struct rpmhpd *pd, int state,
			      unsigned int corner, bool sync)
{
	struct tcs_cmd cmd = {
		.addr = pd->addr,
		.data = corner,
	};

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
	/* No path to RPMh in this profile, even outside a trial or during cleanup. */
	return j706f_owner_capture(pd, state, &cmd, sync);
#else
	/*
	 * Wait for an ack only when we are increasing the
	 * perf state of the power domain
	 */
	if (sync)
		return rpmh_write(pd->dev, state, &cmd, 1);
	else
		return rpmh_write_async(pd->dev, state, &cmd, 1);
#endif
}

static void to_active_sleep(struct rpmhpd *pd, unsigned int corner,
			    unsigned int *active, unsigned int *sleep)
{
	*active = corner;

	if (pd->active_only)
		*sleep = 0;
	else
		*sleep = *active;
}

/*
 * This function is used to aggregate the votes across the active only
 * resources and its peers. The aggregated votes are sent to RPMh as
 * ACTIVE_ONLY votes (which take effect immediately), as WAKE_ONLY votes
 * (applied by RPMh on system wakeup) and as SLEEP votes (applied by RPMh
 * on system sleep).
 * We send ACTIVE_ONLY votes for resources without any peers. For others,
 * which have an active only peer, all 3 votes are sent.
 */
static int rpmhpd_aggregate_corner(struct rpmhpd *pd, unsigned int corner)
{
	int ret;
	struct rpmhpd *peer = pd->peer;
	unsigned int active_corner, sleep_corner;
	unsigned int this_active_corner = 0, this_sleep_corner = 0;
	unsigned int peer_active_corner = 0, peer_sleep_corner = 0;
	unsigned int peer_enabled_corner;

	if (pd->state_synced) {
		to_active_sleep(pd, corner, &this_active_corner, &this_sleep_corner);
	} else {
		/* Clamp to highest corner if sync_state hasn't happened */
		this_active_corner = pd->level_count - 1;
		this_sleep_corner = pd->level_count - 1;
	}

	if (peer && peer->enabled) {
		peer_enabled_corner = max(peer->corner, peer->enable_corner);
		to_active_sleep(peer, peer_enabled_corner, &peer_active_corner,
				&peer_sleep_corner);
	}

	active_corner = max(this_active_corner, peer_active_corner);

	ret = rpmhpd_send_corner(pd, RPMH_ACTIVE_ONLY_STATE, active_corner,
				 active_corner > pd->active_corner);
	if (ret)
		return ret;

	pd->active_corner = active_corner;

	if (peer) {
		peer->active_corner = active_corner;

		ret = rpmhpd_send_corner(pd, RPMH_WAKE_ONLY_STATE,
					 active_corner, false);
		if (ret)
			return ret;

		sleep_corner = max(this_sleep_corner, peer_sleep_corner);

		return rpmhpd_send_corner(pd, RPMH_SLEEP_STATE, sleep_corner,
					  false);
	}

	return ret;
}

static int rpmhpd_power_on(struct generic_pm_domain *domain)
{
	struct rpmhpd *pd = domain_to_rpmhpd(domain);
	unsigned int corner;
	int ret;

	mutex_lock(&rpmhpd_lock);

	corner = max(pd->corner, pd->enable_corner);
	ret = rpmhpd_aggregate_corner(pd, corner);
	if (!ret)
		pd->enabled = true;

	mutex_unlock(&rpmhpd_lock);

	return ret;
}

static int rpmhpd_power_off(struct generic_pm_domain *domain)
{
	struct rpmhpd *pd = domain_to_rpmhpd(domain);
	int ret;

	mutex_lock(&rpmhpd_lock);

	ret = rpmhpd_aggregate_corner(pd, 0);
	if (!ret)
		pd->enabled = false;

	mutex_unlock(&rpmhpd_lock);

	return ret;
}

static int rpmhpd_set_performance_state(struct generic_pm_domain *domain,
					unsigned int level)
{
	struct rpmhpd *pd = domain_to_rpmhpd(domain);
	int ret, i;

	guard(mutex)(&rpmhpd_lock);

	for (i = 0; i < pd->level_count; i++)
		if (level <= pd->level[i])
			break;

	/*
	 * If the level requested is more than that supported by the
	 * max corner, just set it to max anyway.
	 */
	if (i == pd->level_count)
		i--;

	if (pd->enabled) {
		/* Ensure that the domain isn't turn off */
		if (i < pd->enable_corner)
			i = pd->enable_corner;

		ret = rpmhpd_aggregate_corner(pd, i);
		if (ret)
			return ret;
	}

	pd->corner = i;

	return 0;
}

static int rpmhpd_update_level_mapping(struct rpmhpd *rpmhpd)
{
	int i;
	const u16 *buf;

	buf = cmd_db_read_aux_data(rpmhpd->res_name, &rpmhpd->level_count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	/* 2 bytes used for each command DB aux data entry */
	rpmhpd->level_count >>= 1;

	if (rpmhpd->level_count > RPMH_ARC_MAX_LEVELS)
		return -EINVAL;

	for (i = 0; i < rpmhpd->level_count; i++) {
		/*
		 * Most HW won't function properly at Retention. The minimum
		 * operational level is the first level above Retention. The
		 * small subset of HW that can operate at Retention isn't
		 * controlled by HLOS. Skip the Retention level to avoid HW
		 * failures when the PD is enabled without first having an
		 * explicit OPP level set.
		 */
		if (buf[i] == RPMH_REGULATOR_LEVEL_RETENTION)
			continue;

		rpmhpd->level[i] = buf[i];

		/* Remember the first corner with non-zero level */
		if (!rpmhpd->level[rpmhpd->enable_corner] && rpmhpd->level[i])
			rpmhpd->enable_corner = i;

		/*
		 * The AUX data may be zero padded.  These 0 valued entries at
		 * the end of the map must be ignored.
		 */
		if (i > 0 && rpmhpd->level[i] == 0) {
			rpmhpd->level_count = i;
			break;
		}
		pr_debug("%s: ARC hlvl=%2d --> vlvl=%4u\n", rpmhpd->res_name, i,
			 rpmhpd->level[i]);
	}

	return 0;
}

static int rpmhpd_probe(struct platform_device *pdev)
{
	int i, ret;
	size_t num_pds;
	struct device *dev = &pdev->dev;
	struct genpd_onecell_data *data;
	struct rpmhpd **rpmhpds;
	const struct rpmhpd_desc *desc;

	desc = of_device_get_match_data(dev);
	if (!desc)
		return -EINVAL;

	rpmhpds = desc->rpmhpds;
	num_pds = desc->num_pds;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->domains = devm_kcalloc(dev, num_pds, sizeof(*data->domains),
				     GFP_KERNEL);
	if (!data->domains)
		return -ENOMEM;

	data->num_domains = num_pds;

	for (i = 0; i < num_pds; i++) {
		if (!rpmhpds[i])
			continue;

		rpmhpds[i]->dev = dev;
		rpmhpds[i]->addr = cmd_db_read_addr(rpmhpds[i]->res_name);
		if (!rpmhpds[i]->addr) {
			dev_err(dev, "Could not find RPMh address for resource %s\n",
				rpmhpds[i]->res_name);
			return -ENODEV;
		}

		ret = cmd_db_read_slave_id(rpmhpds[i]->res_name);
		if (ret != CMD_DB_HW_ARC) {
			dev_err(dev, "RPMh slave ID mismatch\n");
			return -EINVAL;
		}

		ret = rpmhpd_update_level_mapping(rpmhpds[i]);
		if (ret)
			return ret;

		rpmhpds[i]->pd.power_off = rpmhpd_power_off;
		rpmhpds[i]->pd.power_on = rpmhpd_power_on;
		rpmhpds[i]->pd.set_performance_state = rpmhpd_set_performance_state;
		pm_genpd_init(&rpmhpds[i]->pd, NULL, true);

		data->domains[i] = &rpmhpds[i]->pd;
	}

	/* Add subdomains */
	for (i = 0; i < num_pds; i++) {
		if (!rpmhpds[i])
			continue;
		if (rpmhpds[i]->parent)
			pm_genpd_add_subdomain(rpmhpds[i]->parent,
					       &rpmhpds[i]->pd);
	}

	return of_genpd_add_provider_onecell(pdev->dev.of_node, data);
}

static void rpmhpd_sync_state(struct device *dev)
{
	const struct rpmhpd_desc *desc = of_device_get_match_data(dev);
	struct rpmhpd **rpmhpds = desc->rpmhpds;
	unsigned int corner;
	struct rpmhpd *pd;
	unsigned int i;
	int ret;

	/* A provider-only RAM boot must not drop the firmware's corner votes. */
	if (IS_ENABLED(CONFIG_TB_J706F_POWER_RAM))
		return;

	of_genpd_sync_state(dev->of_node);

	mutex_lock(&rpmhpd_lock);
	for (i = 0; i < desc->num_pds; i++) {
		pd = rpmhpds[i];
		if (!pd)
			continue;

		pd->state_synced = true;
		if (pd->enabled)
			corner = max(pd->corner, pd->enable_corner);
		else
			corner = 0;

		ret = rpmhpd_aggregate_corner(pd, corner);
		if (ret)
			dev_err(dev, "failed to sync %s\n", pd->res_name);
	}
	mutex_unlock(&rpmhpd_lock);
}

static struct platform_driver rpmhpd_driver = {
	.driver = {
		.name = "qcom-rpmhpd",
		.of_match_table = rpmhpd_match_table,
		.suppress_bind_attrs = true,
		.sync_state = rpmhpd_sync_state,
	},
	.probe = rpmhpd_probe,
};

static int __init rpmhpd_init(void)
{
	return platform_driver_register(&rpmhpd_driver);
}
core_initcall(rpmhpd_init);

MODULE_DESCRIPTION("Qualcomm Technologies, Inc. RPMh Power Domain Driver");
MODULE_LICENSE("GPL v2");

#ifdef CONFIG_TB_J706F_TOUCH_POWER_RAM
#include <linux/of_platform.h>
#include <linux/unaligned.h>
#include <soc/qcom/j706f-touch-power.h>

/*
 * The two peers use one ARC resource. Check the original table against both
 * probe-time copies, accounting for the retention entries skipped at probe.
 * Neither the supported levels nor the driver's bookkeeping gives live CX.
 */
static int j706f_cx_snapshot(struct device *dev, u32 *levels, u32 *low_svs,
			     u32 *enabled, u32 *synced)
{
	const struct rpmhpd *normal = sm7150_rpmhpds[RPMHPD_CX];
	const struct rpmhpd *ao = sm7150_rpmhpds[RPMHPD_CX_AO];
	const u8 *table;
	u32 addr, previous = 0;
	size_t bytes, i;
	bool found = false;

	guard(mutex)(&rpmhpd_lock);
	if (!normal || !ao || normal->dev != dev || ao->dev != dev ||
	    normal->peer != ao || ao->peer != normal || normal->active_only || !ao->active_only)
		return -ENODEV;
	addr = cmd_db_read_addr("cx.lvl");
	if (!addr || normal->addr != addr || ao->addr != addr ||
	    cmd_db_read_slave_id("cx.lvl") != CMD_DB_HW_ARC)
		return -ENODEV;
	table = cmd_db_read_aux_data("cx.lvl", &bytes);
	if (IS_ERR(table))
		return PTR_ERR(table);
	if (!table || !normal->level_count || normal->level_count != ao->level_count ||
	    bytes % sizeof(u16) || bytes > RPMH_ARC_MAX_LEVELS * sizeof(u16) ||
	    normal->level_count > bytes / sizeof(u16))
		return -EINVAL;

	for (i = 0; i < bytes / sizeof(u16); i++) {
		u32 raw = get_unaligned_le16(table + i * sizeof(u16));
		u32 cached = raw == RPMH_REGULATOR_LEVEL_RETENTION ? 0 : raw;

		/* Off at index zero is a level. Zeros after the table are padding. */
		if (i >= normal->level_count) {
			if (raw)
				return -EINVAL;
			continue;
		}
		if ((i && !raw) || raw < previous || raw == U16_MAX ||
		    normal->level[i] != cached || ao->level[i] != cached)
			return -EINVAL;
		previous = raw;
		if (raw == RPMH_REGULATOR_LEVEL_LOW_SVS)
			found = true;
	}

	*levels = normal->level_count;
	*low_svs = found;
	*enabled = normal->enabled | (ao->enabled << 1);
	*synced = normal->state_synced | (ao->state_synced << 1);
	return 0;
}

int j706f_cx_observe(u32 *levels, u32 *low_svs, u32 *enabled, u32 *synced)
{
	struct platform_device *pdev;
	struct device_node *node;
	int ret = -ENODEV;

	if (!levels || !low_svs || !enabled || !synced)
		return -EINVAL;
	*levels = *low_svs = *enabled = *synced = 0;
#ifdef CONFIG_TB_J706F_TOUCH_BOB_RAM
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-bob"))
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-ao"))
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-sync"))
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-owner"))
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-bias"))
#else
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-power"))
#endif
		return -ENODEV;
	node = of_find_node_by_path("/soc@0/rsc@18200000/power-controller");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;

	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev) && pdev->dev.driver == &rpmhpd_driver.driver &&
	    of_device_get_match_data(&pdev->dev) == &sm7150_desc)
		ret = j706f_cx_snapshot(&pdev->dev, levels, low_svs, enabled, synced);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}
#endif /* CONFIG_TB_J706F_TOUCH_POWER_RAM */

#ifdef CONFIG_TB_J706F_TOUCH_BIAS_RAM
#include <linux/pm_runtime.h>
#include <soc/qcom/j706f-touch-cx.h>

struct j706f_cx_record {
	struct j706f_cx_state state;
	u32 corner[4], active[4], requests[4], flags[4];
	u32 status, performance;
};

struct j706f_cx_lease {
	struct device *provider, *client, *candidate, *held;
	struct j706f_cx_record initial;
};

enum j706f_cx_phase {
	CX_BEFORE, CX_ATTACHED, CX_TAKE, CX_AFTER,
};

/* Only a direct client already using the requested corner may be pinned. */
static bool j706f_cx_in_use(struct device *dev, bool held)
{
	unsigned long flags;
	bool active;

	/* Never wait on an owner that may be detaching from this domain. */
	if (!device_trylock(dev))
		return false;
	spin_lock_irqsave(&dev->power.lock, flags);
	active = device_is_bound(dev) && dev->pm_domain == &cx_w_mx_parent.pd.domain &&
		 pm_runtime_enabled(dev) && pm_runtime_active(dev) &&
		 !dev->power.runtime_error && atomic_read(&dev->power.usage_count) > held;
	spin_unlock_irqrestore(&dev->power.lock, flags);
	device_unlock(dev);
	return active;
}

/*
 * Take the same lock order as genpd then rpmhpd. RPMh domains use a mutex.
 * Inspect both CX peers and both MX peers without attaching to the parent.
 * Never call a provider power callback, even to try to undo a failed hold.
 */
static int j706f_cx_record(struct j706f_cx_lease *lease, struct j706f_cx_record *r,
			   enum j706f_cx_phase phase)
{
	const struct rpmhpd * const rails[] = {
		&cx_w_mx_parent, &cx_ao_w_mx_parent, &mx, &mx_ao,
	};
	struct generic_pm_domain *pd = &cx_w_mx_parent.pd;
	struct j706f_cx_state *s = &r->state;
	struct device *dev = lease->provider, *owner = NULL;
	bool attached = phase == CX_ATTACHED || phase == CX_TAKE;
	struct pm_domain_data *pdd;
	u32 levels, low_svs, enabled, synced;
	unsigned int i;
	int ret;

	*r = (struct j706f_cx_record){};
	guard(device)(dev);
	if (!device_is_bound(dev) || dev->driver != &rpmhpd_driver.driver ||
	    of_device_get_match_data(dev) != &sm7150_desc || !pd->has_provider ||
	    pd->provider != of_fwnode_handle(dev->of_node) ||
	    pd->flags & (GENPD_FLAG_CPU_DOMAIN | GENPD_FLAG_IRQ_SAFE) ||
	    pd->attach_dev || pd->detach_dev || pd->get_hwmode_dev)
		return -ENODEV;
	ret = j706f_cx_snapshot(dev, &levels, &low_svs, &enabled, &synced);
	if (ret)
		return ret;
	guard(mutex)(&pd->mlock);
	guard(mutex)(&rpmhpd_lock);
	if (pd->prepared_count || rails[0]->parent != &mx.pd || rails[1]->parent != &mx_ao.pd)
		return -EBUSY;
	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		const struct rpmhpd *p = rails[i];
		u32 requested = max(p->corner, p->enable_corner);

		if (p->dev != dev || !p->level_count || p->level_count > RPMH_ARC_MAX_LEVELS ||
		    requested >= p->level_count || p->active_corner >= p->level_count)
			return -EINVAL;
		r->corner[i] = p->corner;
		r->active[i] = p->active_corner;
		r->requests[i] = p->enabled ? p->level[requested] : 0;
		r->flags[i] = p->enabled | (p->state_synced << 1);
	}
	r->status = pd->status;
	r->performance = pd->performance_state;
	s->enabled = rails[0]->enabled | (rails[1]->enabled << 1);
	s->synced = rails[0]->state_synced | (rails[1]->state_synced << 1);
	s->level = r->requests[0];
	s->peer = r->requests[1];
	if (enabled != s->enabled || synced != s->synced)
		return -ESTALE;

	list_for_each_entry(pdd, &pd->dev_list, list_node) {
		struct generic_pm_domain_data *data = to_gpd_data(pdd);

		if (pdd->dev == lease->client) {
			if (data->performance_state || lease->client->pm_domain != &pd->domain)
				return -ESTALE;
			s->attached++;
			continue;
		}
		s->clients++;
		if (data->performance_state == s->level && !data->hw_mode &&
		    j706f_cx_in_use(pdd->dev, lease->held == pdd->dev))
			owner = pdd->dev;
	}
	if (s->attached != attached || pd->device_count != s->clients + s->attached)
		return -ESTALE;
	s->owner = owner && s->clients == 1 && low_svs && s->synced == 3 &&
		(s->enabled & 1) && (s->level == RPMH_REGULATOR_LEVEL_LOW_SVS ||
				    s->level == RPMH_REGULATOR_LEVEL_SVS) &&
		r->status == GENPD_STATE_ON && r->performance == s->level &&
		s->peer <= s->level && rails[0]->level[r->active[0]] == s->level &&
		r->active[0] == r->active[1] && r->flags[2] == 3 && (r->flags[3] & 2) &&
		r->requests[2] >= s->level && rails[2]->level[r->active[2]] >= s->level &&
		r->active[2] == r->active[3];
	if (phase == CX_BEFORE && s->owner)
		lease->candidate = get_device(owner);
	if ((s->owner && owner != lease->candidate) || (lease->held && !s->owner))
		return -ESTALE;
	if (phase == CX_TAKE) {
		if (memcmp(r, &lease->initial, sizeof(*r)))
			return -ESTALE;
		if (!s->owner || pm_runtime_get_if_in_use(owner) != 1)
			return -EAGAIN;
		lease->held = owner;
	}
	return 0;
}

/*
 * A driverless root device cannot match a bus driver or inherit a DT OPP.
 * The direct genpd add/remove pair performs no resume or power-off work.
 */
static int j706f_cx_attach(struct device *client, bool attach)
{
	guard(device)(client);
	if (attach)
		return pm_genpd_add_device(&cx_w_mx_parent.pd, client);
	return pm_genpd_remove_device(client);
}

static void j706f_cx_free(struct j706f_cx_lease *lease)
{
	/* A failed detach must leave the device in the genpd list alive. */
	if (!lease->client->pm_domain)
		root_device_unregister(lease->client);
	if (lease->candidate)
		put_device(lease->candidate);
	put_device(lease->provider);
	kfree(lease);
}

int j706f_cx_open(struct j706f_cx_lease **out, struct j706f_cx_state *before)
{
	struct j706f_cx_record initial;
	struct j706f_cx_lease *lease;
	struct platform_device *pdev;
	struct device_node *node;
	int ret;

	if (!out || *out || !before)
		return -EINVAL;
	*before = (struct j706f_cx_state){};
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-bias"))
		return -ENODEV;
	node = of_find_node_by_path("/soc@0/rsc@18200000/power-controller");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	lease = kzalloc(sizeof(*lease), GFP_KERNEL);
	if (!lease) {
		put_device(&pdev->dev);
		return -ENOMEM;
	}
	lease->provider = &pdev->dev;
	lease->client = root_device_register("j706f-touch-cx");
	if (IS_ERR(lease->client)) {
		ret = PTR_ERR(lease->client);
		put_device(lease->provider);
		kfree(lease);
		return ret;
	}
	ret = j706f_cx_record(lease, &initial, CX_BEFORE);
	if (ret)
		goto free;
	ret = j706f_cx_attach(lease->client, true);
	if (ret)
		goto free;
	ret = j706f_cx_record(lease, &lease->initial, CX_ATTACHED);
	initial.state.attached = 1;
	if (ret || memcmp(&initial, &lease->initial, sizeof(initial))) {
		ret = ret ?: -ESTALE;
		if (j706f_cx_attach(lease->client, false))
			ret = -EBUSY;
		goto free;
	}
	*before = lease->initial.state;
	*out = lease;
	return 0;
free:
	j706f_cx_free(lease);
	return ret;
}

bool j706f_cx_safe(struct j706f_cx_lease *lease)
{
	struct j706f_cx_record live;

	return lease && lease->held && !j706f_cx_record(lease, &live, CX_ATTACHED) &&
		!memcmp(&live, &lease->initial, sizeof(live));
}

int j706f_cx_drop(struct j706f_cx_lease *lease)
{
	bool ok;

	if (!lease || !lease->held)
		return -EINVAL;
	ok = j706f_cx_safe(lease);
	pm_runtime_put_noidle(lease->held);
	lease->held = NULL;
	return ok ? 0 : -ESTALE;
}

int j706f_cx_hold(struct j706f_cx_lease *lease)
{
	struct j706f_cx_record live;
	int ret;

	if (!lease || lease->held)
		return -EINVAL;
	ret = j706f_cx_record(lease, &live, CX_TAKE);
	if (!ret && !j706f_cx_safe(lease)) {
		j706f_cx_drop(lease);
		return -ESTALE;
	}
	return ret;
}

int j706f_cx_close(struct j706f_cx_lease *lease, struct j706f_cx_state *after)
{
	struct j706f_cx_record live;
	int ret, check;

	if (!lease || !after)
		return -EINVAL;
	*after = (struct j706f_cx_state){};
	ret = lease->held ? j706f_cx_drop(lease) : 0;
	check = j706f_cx_attach(lease->client, false);
	if (check)
		after->attached = 1;
	else
		check = j706f_cx_record(lease, &live, CX_AFTER);
	if (!check) {
		*after = live.state;
		lease->initial.state.attached = 0;
		if (memcmp(&live, &lease->initial, sizeof(live)))
			check = -ESTALE;
	}
	j706f_cx_free(lease);
	return ret ?: check;
}
#endif /* CONFIG_TB_J706F_TOUCH_BIAS_RAM */

#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM
#include <linux/pm_runtime.h>
#include <soc/qcom/j706f-owner-cx.h>

/*
 * One synchronous first-user cycle in the isolated tree. Count only the
 * commands that the real rpmhpd callbacks would have submitted to RPMh.
 * Unsolicited requests, including during cleanup, cannot reach the transport.
 */
static struct {
	struct rpmhpd *cx, *mx;
	struct device *provider, *client;
	struct task_struct *issuer;
	struct j706f_owner_cx_status report;
	u32 cx_corner, mx_corner;
	bool started, attached, runtime, held, releasing, failed;
	bool vm_cx, vm_mx;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	bool vm_cx_ao, vm_mx_ao, syncing;
	u32 release_commands;
#endif
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	struct device *ao_client;
	bool ao_attached, ao_runtime, ao_getting, ao_held, ao_dropping;
	u32 ao_drops, last[2][3];
#endif
} owner_cx;

#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
#define J706F_BOOT_COMMANDS 12
#define J706F_CYCLE_COMMANDS 30
#else
#define J706F_BOOT_COMMANDS 6
#define J706F_CYCLE_COMMANDS 24
#endif

/* Order the child before its parent when lowering the boot clamp. */
static bool j706f_sync_request(struct rpmhpd *pd, const struct tcs_cmd *cmd)
{
	const struct j706f_owner_cx_status *s = &owner_cx.report;
	struct rpmhpd *expected;
	u32 value, n = s->commands;
	bool parent;

	if (owner_cx.syncing) {
		if (owner_cx.releasing || n < J706F_BOOT_COMMANDS || n >= J706F_BOOT_COMMANDS + 12)
			return false;
		n = (n - J706F_BOOT_COMMANDS) / 3;
		if (s->synced != GENMASK(n, 0) || !pd->state_synced)
			return false;
		parent = n >= 2;
		expected = parent ? owner_cx.mx : owner_cx.cx;
		if (n & 1)
			expected = expected->peer;
		value = parent ? s->mx_target : s->cx_target;
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	} else if (owner_cx.ao_dropping) {
		if (owner_cx.ao_drops >= 6 || owner_cx.held ||
		    pd->state_synced != !!s->synced)
			return false;
		parent = owner_cx.ao_drops >= 3;
		expected = parent ? owner_cx.mx->peer : owner_cx.cx->peer;
		value = s->synced ? 0 : (parent ? s->mx_max : s->cx_max);
#endif
	} else if (owner_cx.releasing) {
		if (owner_cx.release_commands >= 6 || (s->synced && s->synced != 15) ||
		    pd->state_synced != !!s->synced)
			return false;
		parent = owner_cx.release_commands >= 3;
		expected = parent ? owner_cx.mx : owner_cx.cx;
		/* A rolled-back sync still has the original maximum clamp. */
		value = s->synced ? 0 : (parent ? s->mx_max : s->cx_max);
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
		if (s->synced && owner_cx.ao_held && owner_cx.release_commands % 3 != 2)
			value = parent ? s->mx_target : s->cx_target;
#endif
	} else {
		if (n >= J706F_BOOT_COMMANDS || s->synced || pd->state_synced)
			return false;
		parent = n % 6 < 3;
		expected = parent ? owner_cx.mx : owner_cx.cx;
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
		if (owner_cx.ao_getting != (n < 6) || owner_cx.ao_held != (n >= 6))
			return false;
		if (owner_cx.ao_getting)
			expected = expected->peer;
#endif
		value = parent ? s->mx_max : s->cx_max;
	}
	return pd == expected && cmd->data == value;
}
#endif

static int j706f_owner_capture(struct rpmhpd *pd, int state, const struct tcs_cmd *cmd,
			       bool sync)
{
	static const int order[] = {
		RPMH_ACTIVE_ONLY_STATE, RPMH_WAKE_ONLY_STATE, RPMH_SLEEP_STATE,
	};
	u32 n = owner_cx.report.commands;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	u32 slot = owner_cx.releasing ? owner_cx.release_commands : n;

#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (owner_cx.ao_dropping)
		slot = owner_cx.ao_drops;
#endif
	lockdep_assert_held(&rpmhpd_lock);
	if (owner_cx.issuer != current ||
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	    n >= 36 ||
#else
	    n >= 24 ||
#endif
	    !j706f_sync_request(pd, cmd) ||
	    state != order[slot % 3] || sync != (n == 0 || n == 3) ||
	    cmd->addr != pd->addr || cmd->wait) {
#else
	bool parent = n < 3 || n >= 9;

	lockdep_assert_held(&rpmhpd_lock);
	if (owner_cx.issuer != current || n >= 12 || owner_cx.releasing != (n >= 6) ||
	    pd != (parent ? owner_cx.mx : owner_cx.cx) || pd->state_synced ||
	    state != order[n % 3] || sync != (n == 0 || n == 3) ||
	    cmd->addr != pd->addr || cmd->wait ||
	    cmd->data != (parent ? owner_cx.report.mx_max : owner_cx.report.cx_max)) {
#endif
		owner_cx.failed = true;
		return -EPERM;
	}
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	owner_cx.last[pd == owner_cx.mx || pd == owner_cx.mx->peer][slot % 3] = cmd->data;
	if (owner_cx.ao_dropping)
		owner_cx.ao_drops++;
	else if (owner_cx.releasing)
		owner_cx.release_commands++;
#else
	if (owner_cx.releasing)
		owner_cx.release_commands++;
#endif
#endif
	owner_cx.report.commands++;
	return 0;
}

void j706f_owner_cx_status(struct j706f_owner_cx_status *s)
{
	guard(mutex)(&rpmhpd_lock);
	*s = owner_cx.report;
}

/* No hardware provider is present on this virtual machine. */
static int j706f_owner_vm_init(void)
{
	static struct rpmhpd peers[2] = { { .active_only = true }, { .active_only = true } };
	static struct rpmhpd domains[2] = {
		{ .pd.name = "j706f-mx" }, { .pd.name = "j706f-cx" },
	};
	static const u32 levels[] = { 0, 0, 48, 64, 128, 192, 256 };
	unsigned int i;
	int ret;

	owner_cx.mx = &domains[0];
	owner_cx.cx = &domains[1];
	owner_cx.cx->parent = &owner_cx.mx->pd;
	for (i = 0; i < 2; i++) {
		struct rpmhpd *p = &domains[i];

		p->peer = &peers[i];
		p->peer->peer = p;
		p->addr = p->peer->addr = 0x30000 + i * 4;
		p->level_count = p->peer->level_count = ARRAY_SIZE(levels);
		p->enable_corner = p->peer->enable_corner = 2;
		memcpy(p->level, levels, sizeof(levels));
		memcpy(p->peer->level, levels, sizeof(levels));
		p->pd.power_on = rpmhpd_power_on;
		p->pd.power_off = rpmhpd_power_off;
		p->pd.set_performance_state = rpmhpd_set_performance_state;
		ret = pm_genpd_init(&p->pd, NULL, true);
		if (ret)
			return ret;
		if (i)
			owner_cx.vm_cx = true;
		else
			owner_cx.vm_mx = true;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
		p->peer->pd.name = i ? "j706f-cx-ao" : "j706f-mx-ao";
		p->peer->pd.power_on = rpmhpd_power_on;
		p->peer->pd.power_off = rpmhpd_power_off;
		p->peer->pd.set_performance_state = rpmhpd_set_performance_state;
		ret = pm_genpd_init(&p->peer->pd, NULL, true);
		if (ret)
			return ret;
		if (i)
			owner_cx.vm_cx_ao = true;
		else
			owner_cx.vm_mx_ao = true;
#endif
	}
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	owner_cx.cx->peer->parent = &owner_cx.mx->peer->pd;
	ret = pm_genpd_add_subdomain(owner_cx.cx->peer->parent, &owner_cx.cx->peer->pd);
	if (ret)
		return ret;
#endif
	return pm_genpd_add_subdomain(&owner_cx.mx->pd, &owner_cx.cx->pd);
}

static int j706f_owner_row_init(void)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct device *dev;
	u32 levels, low_svs, enabled, synced;
	int ret;

	node = of_find_node_by_path("/soc@0/rsc@18200000/power-controller");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	owner_cx.provider = dev = &pdev->dev;
	guard(device)(dev);
	if (!device_is_bound(dev) || dev->driver != &rpmhpd_driver.driver ||
	    of_device_get_match_data(dev) != &sm7150_desc)
		return -ENODEV;
	ret = j706f_cx_snapshot(dev, &levels, &low_svs, &enabled, &synced);
	if (ret)
		return ret;
	if (!low_svs || enabled || synced || levels != 7)
		return -EBUSY;
	owner_cx.cx = &cx_w_mx_parent;
	owner_cx.mx = &mx;
	return 0;
}

#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
/* Re-read both independent ARC tables. A raw retention entry is a hole in
 * the provider cache. A zero beyond index zero starts trailing padding.
 */
static bool j706f_sync_table(const struct rpmhpd *p, const char *name)
{
	const u8 *table;
	size_t bytes, i;
	u32 prev = 0;

	if (!p->level_count || p->level_count > RPMH_ARC_MAX_LEVELS ||
	    p->level_count != p->peer->level_count ||
	    strcmp(p->res_name, name) || strcmp(p->peer->res_name, name) ||
	    !p->addr || p->peer->addr != p->addr || cmd_db_read_addr(name) != p->addr ||
	    cmd_db_read_slave_id(name) != CMD_DB_HW_ARC)
		return false;
	table = cmd_db_read_aux_data(name, &bytes);
	if (IS_ERR_OR_NULL(table) || !IS_ALIGNED((unsigned long)table, sizeof(u16)) ||
	    bytes > RPMH_ARC_MAX_LEVELS * sizeof(u16) || bytes % sizeof(u16) ||
	    p->level_count > bytes / sizeof(u16))
		return false;
	for (i = 0; i < bytes / sizeof(u16); i++) {
		u32 raw = get_unaligned_le16(table + i * sizeof(u16));
		u32 cached = raw == RPMH_REGULATOR_LEVEL_RETENTION ? 0 : raw;

		if (i >= p->level_count) {
			if (raw)
				return false;
			continue;
		}
		if ((i && !raw) || raw < prev || raw == U16_MAX ||
		    cached != p->level[i] || cached != p->peer->level[i])
			return false;
		prev = raw;
	}
	return true;
}
#endif

/* Mirror the provider's ceiling lookup. MX has its own ARC table. */
static int j706f_owner_map(struct rpmhpd *p, u32 *maximum, u32 *target)
{
	struct device *dev = owner_cx.provider;
	unsigned int i;

	if (!p->addr || !p->peer || p->active_only || !p->peer->active_only ||
	    p->peer->peer != p || p->addr != p->peer->addr ||
	    !p->level_count || p->level_count > RPMH_ARC_MAX_LEVELS ||
	    p->level_count != p->peer->level_count ||
	    memcmp(p->level, p->peer->level, sizeof(p->level)) ||
	    p->pd.flags || p->pd.attach_dev || p->pd.detach_dev || p->pd.get_hwmode_dev ||
	    p->pd.power_on != rpmhpd_power_on || p->pd.power_off != rpmhpd_power_off ||
	    p->pd.set_performance_state != rpmhpd_set_performance_state)
		return -EINVAL;
	if (dev && (p->dev != dev || p->peer->dev != dev ||
		    !p->pd.has_provider || p->pd.provider != of_fwnode_handle(dev->of_node) ||
		    cmd_db_read_addr(p->res_name) != p->addr ||
		    cmd_db_read_slave_id(p->res_name) != CMD_DB_HW_ARC))
		return -ENODEV;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (p->peer->pd.flags || !p->peer->pd.lock_ops ||
	    (dev && (!p->peer->pd.has_provider || p->peer->pd.provider != p->pd.provider)) ||
	    p->peer->pd.power_on != rpmhpd_power_on || p->peer->pd.power_off != rpmhpd_power_off ||
	    p->peer->pd.set_performance_state != rpmhpd_set_performance_state ||
	    p->enable_corner != p->peer->enable_corner || p->level[0])
		return -EINVAL;
	for (i = 1; i < p->level_count; i++)
		if (p->level[i] < p->level[i - 1] || p->level[i] == U16_MAX)
			return -EINVAL;
#endif
	for (i = 0; i < p->level_count; i++)
		if (p->level[i] >= RPMH_REGULATOR_LEVEL_LOW_SVS)
			break;
	if (i == p->level_count || i < p->enable_corner ||
	    (p == owner_cx.cx && p->level[i] != RPMH_REGULATOR_LEVEL_LOW_SVS))
		return -ERANGE;
	*maximum = p->level_count - 1;
	*target = i;
	return 0;
}

static bool j706f_owner_match(struct rpmhpd *p, bool on, u32 corner, u32 active)
{
	bool synced = false;
	bool peer = false;

#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	synced = owner_cx.report.synced == 15;
#endif
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	peer = owner_cx.ao_held;
#endif
	return p->pd.status == (on ? GENPD_STATE_ON : GENPD_STATE_OFF) &&
		p->pd.performance_state == (on ? RPMH_REGULATOR_LEVEL_LOW_SVS : 0) &&
		!p->pd.prepared_count && !p->pd.stay_on &&
		p->enabled == on && p->peer->enabled == peer &&
		p->peer->corner == (peer ? corner : 0) &&
		p->state_synced == synced && p->peer->state_synced == synced &&
		p->corner == (on ? corner : 0) &&
		p->active_corner == active && p->peer->active_corner == active;
}

#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
/* The AO client owns its own child domain. The ordinary client must never
 * contribute to its device count, runtime reference or parent link.
 */
static bool j706f_ao_exclusive(struct generic_pm_domain *ao,
				struct generic_pm_domain *parent)
{
	const struct j706f_owner_cx_status *s = &owner_cx.report;
	struct device *d = owner_cx.ao_client;
	bool held = owner_cx.ao_held;
	u32 level = held ? RPMH_REGULATOR_LEVEL_LOW_SVS : 0;
	int status = held ? GENPD_STATE_ON : GENPD_STATE_OFF;

	if (ao->status != status || parent->status != status || parent->device_count ||
	    ao->prepared_count || parent->prepared_count || ao->stay_on || parent->stay_on ||
	    ao->performance_state != level || parent->performance_state != level ||
	    atomic_read(&ao->sd_count) || atomic_read(&parent->sd_count) != held ||
	    ao->device_count != owner_cx.ao_attached || !list_empty(&parent->dev_list) ||
	    s->ao_level != level || s->ao_users != held)
		return false;
	if (!owner_cx.ao_attached)
		return !held && !d && list_empty(&ao->dev_list);
	return d && owner_cx.ao_runtime && list_is_singular(&ao->dev_list) &&
		list_first_entry(&ao->dev_list, struct pm_domain_data, list_node)->dev == d &&
		d->pm_domain == &ao->domain && atomic_read(&d->power.usage_count) == held &&
		!d->power.runtime_error && pm_runtime_enabled(d) && pm_runtime_active(d) == held &&
		pm_runtime_suspended(d) != held && dev_gpd_data(d)->performance_state == level &&
		dev_gpd_data(d)->rpm_pstate == RPMH_REGULATOR_LEVEL_LOW_SVS;
}

/* Validate the most recent captured ACTIVE, WAKE and SLEEP independently. */
static bool j706f_ao_sets(bool on, u32 cx, u32 mx)
{
	bool awake_only = !on && owner_cx.ao_held && owner_cx.report.synced == 15;
	u32 (*last)[3] = owner_cx.last;

	return last[0][0] == cx && last[0][1] == cx && last[0][2] == (awake_only ? 0 : cx) &&
		last[1][0] == mx && last[1][1] == mx && last[1][2] == (awake_only ? 0 : mx);
}
#endif

/* All four genpd locks and the provider lock are held in this section. */
static bool j706f_sync_exclusive(struct rpmhpd *child, struct rpmhpd *parent)
{
	struct generic_pm_domain *pd = &child->pd, *ao = &child->peer->pd;
	struct generic_pm_domain *mx_ao_pd = &parent->peer->pd;
	const struct j706f_owner_cx_status *s = &owner_cx.report;
	struct gpd_link *link;

	if (owner_cx.provider &&
	    (!j706f_sync_table(child, "cx.lvl") || !j706f_sync_table(parent, "mx.lvl")))
		return false;
	if (!list_empty(&pd->parent_links) || !list_empty(&parent->pd.child_links) ||
	    !list_is_singular(&parent->pd.parent_links) || !list_empty(&parent->pd.dev_list) ||
	    !list_empty(&ao->parent_links) || !list_empty(&mx_ao_pd->child_links) ||
	    !list_is_singular(&ao->child_links) || !list_is_singular(&mx_ao_pd->parent_links) ||
	    child->peer->parent != mx_ao_pd)
		return false;
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (!j706f_ao_exclusive(ao, mx_ao_pd))
		return false;
#else
	if (!list_empty(&ao->dev_list) ||
	    !list_empty(&mx_ao_pd->dev_list) || ao->device_count || mx_ao_pd->device_count ||
	    ao->status != GENPD_STATE_OFF || mx_ao_pd->status != GENPD_STATE_OFF ||
	    ao->performance_state || mx_ao_pd->performance_state || ao->prepared_count ||
	    mx_ao_pd->prepared_count || atomic_read(&ao->sd_count) ||
	    atomic_read(&mx_ao_pd->sd_count))
		return false;
#endif
	link = list_first_entry(&ao->child_links, struct gpd_link, child_node);
	if (link->parent != mx_ao_pd || link->child != ao ||
	    link->performance_state != ao->performance_state ||
	    link != list_first_entry(&mx_ao_pd->parent_links, struct gpd_link, parent_node))
		return false;
	if (owner_cx.attached) {
		if (!list_is_singular(&pd->dev_list) ||
		    list_first_entry(&pd->dev_list, struct pm_domain_data, list_node)->dev !=
		    owner_cx.client)
			return false;
	} else if (!list_empty(&pd->dev_list)) {
		return false;
	}
	return (s->synced == 0 || s->synced == 15) && s->cx_target && s->mx_target &&
		s->cx_target == owner_cx.cx_corner && s->mx_target == owner_cx.mx_corner &&
		s->cx_target <= s->cx_max && s->mx_target <= s->mx_max &&
		s->cx_max + 1 == child->level_count && s->mx_max + 1 == parent->level_count &&
		child->level[s->cx_target - 1] < RPMH_REGULATOR_LEVEL_LOW_SVS &&
		parent->level[s->mx_target - 1] < RPMH_REGULATOR_LEVEL_LOW_SVS &&
		child->level[s->cx_target] == RPMH_REGULATOR_LEVEL_LOW_SVS &&
		parent->level[s->mx_target] == s->mx_level &&
		s->mx_level >= RPMH_REGULATOR_LEVEL_LOW_SVS;
}

/* Mirror the per-domain loop in rpmhpd_sync_state(), without global sync.
 * Each AO peer must aggregate its normal peer's request for all three sets.
 * Lower CX first while MX retains its maximum.
 */
static int j706f_sync_locked(struct rpmhpd *child, struct rpmhpd *parent)
{
	struct rpmhpd * const sequence[] = { child, child->peer, parent, parent->peer };
	struct j706f_owner_cx_status *s = &owner_cx.report;
	unsigned int i;
	int ret = 0;

	if (owner_cx.issuer || owner_cx.failed || owner_cx.releasing || owner_cx.syncing ||
	    s->synced || s->commands != J706F_BOOT_COMMANDS)
		return -ESTALE;
	owner_cx.syncing = true;
	owner_cx.issuer = current;
	for (i = 0; i < ARRAY_SIZE(sequence); i++) {
		struct rpmhpd *p = sequence[i];
		u32 mx_expected = i < 2 ? s->mx_max : s->mx_target;
		u32 corner = p->enabled ? max(p->corner, p->enable_corner) : 0;

		p->state_synced = true;
		s->synced |= BIT(i);
		ret = rpmhpd_aggregate_corner(p, corner);
		if (ret || s->commands != J706F_BOOT_COMMANDS + 3 * (i + 1) || owner_cx.failed ||
		    child->active_corner != s->cx_target ||
		    child->peer->active_corner != s->cx_target ||
		    parent->active_corner != mx_expected ||
		    parent->peer->active_corner != mx_expected) {
			ret = ret ?: -EPROTO;
			break;
		}
	}
	owner_cx.issuer = NULL;
	owner_cx.syncing = false;
	if (ret) {
		/* ACTIVE can have succeeded before a WAKE/SLEEP failure. Roll
		 * back the isolated provider cache, never the command count.
		 */
		for (i = 0; i < ARRAY_SIZE(sequence); i++) {
			sequence[i]->state_synced = false;
			sequence[i]->active_corner = i < 2 ? s->cx_max : s->mx_max;
		}
		s->synced = 0;
		owner_cx.failed = true;
	}
	return ret;
}
#endif

/*
 * Count direct devices separately from active subdomains. pm_runtime_suspend
 * can succeed even if genpd kept a domain powered, so verify both domains.
 */
static int j706f_owner_validate(bool on, bool retained, bool apply)
{
	struct rpmhpd *child = owner_cx.cx, *parent = owner_cx.mx;
	struct generic_pm_domain *pd = &child->pd;
	struct device *d = owner_cx.client;
	u32 cx_active = retained ? owner_cx.report.cx_max : 0;
	u32 mx_active = retained ? owner_cx.report.mx_max : 0;
	struct gpd_link *link;
	int ret = -ESTALE;

	mutex_lock(&pd->mlock);
	mutex_lock_nested(&parent->pd.mlock, SINGLE_DEPTH_NESTING);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	mutex_lock_nested(&child->peer->pd.mlock, 2);
	mutex_lock_nested(&parent->peer->pd.mlock, 3);
#endif
	mutex_lock(&rpmhpd_lock);
	if (!list_is_singular(&pd->child_links))
		goto out;
	link = list_first_entry(&pd->child_links, struct gpd_link, child_node);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (!j706f_sync_exclusive(child, parent) || link->child != pd ||
	    link != list_first_entry(&parent->pd.parent_links, struct gpd_link, parent_node))
		goto out;
	if (owner_cx.report.synced) {
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
		cx_active = (on || owner_cx.ao_held) ? owner_cx.cx_corner : 0;
		mx_active = (on || owner_cx.ao_held) ? owner_cx.mx_corner : 0;
#else
		cx_active = on ? owner_cx.cx_corner : 0;
		mx_active = on ? owner_cx.mx_corner : 0;
#endif
	}
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (retained && !j706f_ao_sets(on, cx_active, mx_active))
		goto out;
#endif
#endif
	if (link->parent != &parent->pd || link->performance_state != pd->performance_state ||
	    parent->pd.device_count || pd->device_count != owner_cx.attached ||
	    atomic_read(&pd->sd_count) || atomic_read(&parent->pd.sd_count) != on ||
	    !j706f_owner_match(child, on, owner_cx.cx_corner, cx_active) ||
	    !j706f_owner_match(parent, on, owner_cx.mx_corner, mx_active))
		goto out;
	if (owner_cx.attached &&
	    (d->pm_domain != &pd->domain || atomic_read(&d->power.usage_count) != on ||
	     d->power.runtime_error || !pm_runtime_enabled(d) || pm_runtime_active(d) != on ||
	     pm_runtime_suspended(d) == on ||
	     dev_gpd_data(d)->performance_state != pd->performance_state ||
	     dev_gpd_data(d)->rpm_pstate != RPMH_REGULATOR_LEVEL_LOW_SVS))
		goto out;
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (apply) {
		ret = j706f_sync_locked(child, parent);
		goto out;
	}
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (retained && !owner_cx.attached && !on && !owner_cx.ao_attached &&
	    !owner_cx.ao_held && owner_cx.ao_drops == 6) {
#else
	if (retained && !owner_cx.attached && !on && owner_cx.release_commands == 6) {
#endif
		/* Drop only the four software flags set during this trial. */
		child->state_synced = false;
		child->peer->state_synced = false;
		parent->state_synced = false;
		parent->peer->state_synced = false;
		owner_cx.report.synced = 0;
		child->active_corner = 0;
		child->peer->active_corner = 0;
		parent->active_corner = 0;
		parent->peer->active_corner = 0;
	}
#else
	/*
	 * An unsynced power-off produces another maximum vote. Only discard
	 * this synthetic cache after observing that behavior and detaching
	 * the sole client. No command was ever forwarded to hardware.
	 */
	if (retained && !owner_cx.attached && !on && owner_cx.report.commands == 12 &&
	    !owner_cx.failed) {
		child->active_corner = 0;
		child->peer->active_corner = 0;
		parent->active_corner = 0;
		parent->peer->active_corner = 0;
	}
#endif
	ret = 0;
out:
	mutex_unlock(&rpmhpd_lock);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	mutex_unlock(&parent->peer->pd.mlock);
	mutex_unlock(&child->peer->pd.mlock);
#endif
	mutex_unlock(&parent->pd.mlock);
	mutex_unlock(&pd->mlock);
	return ret;
}

static int j706f_owner_check(bool on, bool retained)
{
	return j706f_owner_validate(on, retained, false);
}

static int j706f_owner_attach(bool add)
{
	guard(device)(owner_cx.client);
	if (add)
		return pm_genpd_add_device(&owner_cx.cx->pd, owner_cx.client);
	return pm_genpd_remove_device(owner_cx.client);
}

int j706f_owner_cx_open(bool fixture)
{
	int ret;

	if (owner_cx.started)
		return -EBUSY;
#ifdef CONFIG_TB_J706F_TOUCH_BOB_RAM
	if (!of_machine_is_compatible(fixture ? "linux,dummy-virt" :
				      "lenovo,tb-j706f-touch-bob"))
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
	if (!of_machine_is_compatible(fixture ? "linux,dummy-virt" :
				      "lenovo,tb-j706f-touch-ao"))
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
	if (!of_machine_is_compatible(fixture ? "linux,dummy-virt" :
				      "lenovo,tb-j706f-touch-sync"))
#else
	if (!of_machine_is_compatible(fixture ? "linux,dummy-virt" :
				      "lenovo,tb-j706f-touch-owner"))
#endif
		return -ENODEV;
	owner_cx.started = true;
	ret = fixture ? j706f_owner_vm_init() : j706f_owner_row_init();
	if (ret)
		goto fail;
	if (owner_cx.cx->parent != &owner_cx.mx->pd || owner_cx.cx->addr == owner_cx.mx->addr) {
		ret = -EINVAL;
		goto fail;
	}
	ret = j706f_owner_map(owner_cx.cx, &owner_cx.report.cx_max, &owner_cx.cx_corner);
	if (!ret)
		ret = j706f_owner_map(owner_cx.mx, &owner_cx.report.mx_max, &owner_cx.mx_corner);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (!ret) {
		owner_cx.report.cx_target = owner_cx.cx_corner;
		owner_cx.report.mx_target = owner_cx.mx_corner;
		owner_cx.report.mx_level = owner_cx.mx->level[owner_cx.mx_corner];
	}
#endif
	if (!ret)
		ret = j706f_owner_check(false, false);
	if (ret)
		goto fail;
	owner_cx.client = root_device_register("j706f-first-cx");
	if (IS_ERR(owner_cx.client)) {
		ret = PTR_ERR(owner_cx.client);
		owner_cx.client = NULL;
		goto fail;
	}
	ret = j706f_owner_attach(true);
	if (ret)
		goto fail;
	owner_cx.attached = true;
	pm_runtime_enable(owner_cx.client);
	owner_cx.runtime = true;
	ret = dev_pm_genpd_set_performance_state(owner_cx.client, RPMH_REGULATOR_LEVEL_LOW_SVS);
	if (!ret)
		ret = j706f_owner_check(false, false);
	if (!ret)
		return 0;
fail:
	owner_cx.failed = true;
	j706f_owner_cx_close();
	return ret;
}

#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
static int j706f_ao_attach(bool add)
{
	guard(device)(owner_cx.ao_client);
	if (add)
		return pm_genpd_add_device(&owner_cx.cx->peer->pd, owner_cx.ao_client);
	return pm_genpd_remove_device(owner_cx.ao_client);
}

/* A software stand-in for the CPU bus consumer. No GCC or remote writes. */
int j706f_owner_ao_get(void)
{
	struct device *d;
	int ret;

	if (!owner_cx.runtime || owner_cx.failed || owner_cx.held || owner_cx.ao_client ||
	    owner_cx.report.commands || owner_cx.issuer)
		return -EINVAL;
	ret = j706f_owner_check(false, false);
	if (ret)
		goto fail;
	d = root_device_register("j706f-cpuss-ahb");
	if (IS_ERR(d)) {
		ret = PTR_ERR(d);
		goto fail;
	}
	owner_cx.ao_client = d;
	ret = j706f_ao_attach(true);
	if (ret)
		goto fail;
	owner_cx.ao_attached = true;
	pm_runtime_enable(d);
	owner_cx.ao_runtime = true;
	ret = dev_pm_genpd_set_performance_state(d, RPMH_REGULATOR_LEVEL_LOW_SVS);
	if (!ret)
		ret = j706f_owner_check(false, false);
	if (ret)
		goto fail;
	owner_cx.ao_getting = true;
	owner_cx.issuer = current;
	ret = pm_runtime_resume_and_get(d);
	owner_cx.issuer = NULL;
	owner_cx.ao_getting = false;
	if (ret)
		goto fail;
	owner_cx.ao_held = true;
	owner_cx.report.ao_users = atomic_read(&d->power.usage_count);
	owner_cx.report.ao_level = dev_gpd_data(d)->performance_state;
	ret = j706f_owner_check(false, true);
	if (!ret && owner_cx.report.commands == 6 && !owner_cx.failed)
		return 0;
fail:
	owner_cx.failed = true;
	return ret ?: -EPROTO;
}

bool j706f_owner_ao_safe(void)
{
	return owner_cx.ao_held && !owner_cx.held && !owner_cx.failed && !owner_cx.issuer &&
		owner_cx.report.commands == J706F_CYCLE_COMMANDS && owner_cx.report.synced == 15 &&
		owner_cx.release_commands == 6 && !owner_cx.ao_drops &&
		!j706f_owner_check(false, true);
}

/* Error path only. Release the AO reference strictly after the normal one. */
static int j706f_ao_unwind(void)
{
	struct device *d = owner_cx.ao_client;
	int ret = 0, check;

	owner_cx.report.retained = 0;
	owner_cx.report.exact = 0;
	if (owner_cx.ao_held) {
		owner_cx.ao_dropping = true;
		owner_cx.issuer = current;
		ret = pm_runtime_put_sync_suspend(d);
		owner_cx.issuer = NULL;
		owner_cx.ao_dropping = false;
		owner_cx.ao_held = false;
		owner_cx.report.ao_users = atomic_read(&d->power.usage_count);
		owner_cx.report.ao_level = dev_gpd_data(d)->performance_state;
		if (ret || owner_cx.ao_drops != 6 || owner_cx.report.ao_users ||
		    owner_cx.report.ao_level)
			ret = ret < 0 ? ret : -EPROTO;
	}
	if (owner_cx.ao_runtime) {
		check = dev_pm_genpd_set_performance_state(d, 0);
		pm_runtime_disable(d);
		owner_cx.ao_runtime = false;
		ret = ret ?: check;
	}
	if (owner_cx.ao_attached) {
		check = j706f_ao_attach(false);
		if (check)
			return check;
		owner_cx.ao_attached = false;
	}
	root_device_unregister(d);
	owner_cx.ao_client = NULL;
	if (!ret && owner_cx.ao_drops == 6) {
		ret = j706f_owner_check(false, true);
		if (!ret)
			ret = j706f_owner_check(false, false);
	}
	return ret;
}
#endif

int j706f_owner_cx_get(void)
{
	int ret;

#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (!owner_cx.runtime || owner_cx.held || owner_cx.failed || !owner_cx.ao_held ||
	    owner_cx.report.commands != 6 || j706f_owner_check(false, true))
#else
	if (!owner_cx.runtime || owner_cx.held || owner_cx.failed || owner_cx.report.commands)
#endif
		return -EINVAL;
	owner_cx.issuer = current;
	ret = pm_runtime_resume_and_get(owner_cx.client);
	owner_cx.issuer = NULL;
	if (!ret) {
		owner_cx.held = true;
		ret = j706f_owner_check(true, true);
	}
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (ret || owner_cx.failed || owner_cx.report.commands != 12) {
#else
	if (ret || owner_cx.failed || owner_cx.report.commands != 6) {
#endif
		owner_cx.failed = true;
		return ret ?: -EPROTO;
	}
	return 0;
}

#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
int j706f_owner_cx_sync(void)
{
	int ret;

	if (!owner_cx.runtime || !owner_cx.held || owner_cx.failed ||
	    owner_cx.report.commands != J706F_BOOT_COMMANDS || owner_cx.report.synced)
		return -EINVAL;
	ret = j706f_owner_validate(true, true, true);
	if (!ret)
		ret = j706f_owner_check(true, true);
	if (ret || owner_cx.report.commands != J706F_BOOT_COMMANDS + 12 ||
	    owner_cx.report.synced != 15) {
		owner_cx.failed = true;
		return ret ?: -EPROTO;
	}
	return 0;
}
#endif

int j706f_owner_cx_put(void)
{
	int ret;

	if (!owner_cx.held)
		return owner_cx.failed ? 0 : -EINVAL;
	owner_cx.releasing = true;
	owner_cx.issuer = current;
	ret = pm_runtime_put_sync_suspend(owner_cx.client);
	owner_cx.issuer = NULL;
	owner_cx.held = false;
	if (!ret)
		ret = j706f_owner_check(false, true);
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (ret || owner_cx.failed || owner_cx.report.commands != J706F_CYCLE_COMMANDS ||
	    owner_cx.report.synced != 15 || owner_cx.release_commands != 6) {
#else
	if (ret || owner_cx.failed || owner_cx.report.commands != 12) {
#endif
		owner_cx.failed = true;
		return ret < 0 ? ret : -EPROTO;
	}
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	if (!j706f_owner_ao_safe()) {
		owner_cx.failed = true;
		return -ESTALE;
	}
	owner_cx.report.retained = 1;
#endif
	return 0;
}

int j706f_owner_cx_close(void)
{
	int ret = 0, check;

	if (owner_cx.held)
		ret = j706f_owner_cx_put();
	if (owner_cx.runtime) {
		check = dev_pm_genpd_set_performance_state(owner_cx.client, 0);
		pm_runtime_disable(owner_cx.client);
		owner_cx.runtime = false;
		if (check)
			ret = check;
	}
	if (owner_cx.attached) {
		check = j706f_owner_attach(false);
		if (check)
			return check;
		owner_cx.attached = false;
	}
	if (owner_cx.client) {
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
		if (owner_cx.report.retained && !j706f_owner_ao_safe())
			ret = -ESTALE;
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
		if (owner_cx.release_commands == 6) {
			check = j706f_owner_check(false, true);
			if (!check)
				check = j706f_owner_check(false, false);
			ret = ret ?: check;
		}
#else
		if (!ret && !owner_cx.failed && owner_cx.report.commands == 12) {
			ret = j706f_owner_check(false, true);
			if (!ret)
				ret = j706f_owner_check(false, false);
		}
#endif
		root_device_unregister(owner_cx.client);
		owner_cx.client = NULL;
	}
#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
	/* A successful cycle deliberately leaves the isolated AO consumer
	 * and both parent links alive through the diagnostic restart.
	 */
	if (!ret && owner_cx.report.retained && j706f_owner_ao_safe()) {
		owner_cx.report.exact = 1;
		return 0;
	}
	if (owner_cx.report.retained)
		ret = ret ?: -ESTALE;
	owner_cx.failed = true;
	if (owner_cx.ao_client) {
		check = j706f_ao_unwind();
		if (owner_cx.ao_attached)
			return check;
		ret = ret ?: check;
	}
#endif
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (owner_cx.vm_cx_ao) {
		check = pm_genpd_remove(&owner_cx.cx->peer->pd);
		if (check)
			ret = check;
		owner_cx.vm_cx_ao = false;
	}
	if (owner_cx.vm_mx_ao) {
		check = pm_genpd_remove(&owner_cx.mx->peer->pd);
		if (check)
			ret = check;
		owner_cx.vm_mx_ao = false;
	}
#endif
	if (owner_cx.vm_cx) {
		check = pm_genpd_remove(&owner_cx.cx->pd);
		if (check)
			ret = check;
		owner_cx.vm_cx = false;
	}
	if (owner_cx.vm_mx) {
		check = pm_genpd_remove(&owner_cx.mx->pd);
		if (check)
			ret = check;
		owner_cx.vm_mx = false;
	}
	if (owner_cx.provider) {
		put_device(owner_cx.provider);
		owner_cx.provider = NULL;
	}
#ifdef CONFIG_TB_J706F_TOUCH_SYNC_RAM
	if (ret)
		owner_cx.failed = true;
	if (!owner_cx.failed && owner_cx.report.commands == 24 && !owner_cx.report.synced &&
	    owner_cx.release_commands == 6)
#else
	if (!ret && !owner_cx.failed && owner_cx.report.commands == 12)
#endif
		owner_cx.report.exact = 1;
	return ret;
}

#ifdef CONFIG_TB_J706F_TOUCH_AO_RAM
int j706f_owner_ao_abort(void)
{
	if (!owner_cx.ao_client && !owner_cx.client)
		return 0;
	owner_cx.failed = true;
	owner_cx.report.retained = 0;
	owner_cx.report.exact = 0;
	return j706f_owner_cx_close();
}
#endif
#endif /* CONFIG_TB_J706F_TOUCH_OWNER_RAM */
