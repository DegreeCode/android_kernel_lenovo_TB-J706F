// SPDX-License-Identifier: GPL-2.0-only
/* Keep the firmware display intact. No PLL, GDSC, panel or pixel writes. */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <soc/qcom/j706f-diag.h>

#define TAG		J706F_POWER_TAG "SPLASH "
#define GDSC_ON		BIT(31)
#define GDSC_HW		BIT(1)
#define GDSC_COLLAPSE	BIT(0)
#define AHB_HWCG	BIT(1)
#define CBCR_OFF	BIT(31)
#define CBCR_ENABLE	BIT(0)
#define DSI_SCRATCH_1	0x1f8
#define CTL_INTF_ACTIVE	0xf4
#define DSI_PORTS	(BIT(1) | BIT(2))

enum window { GCC, GDSC, BRANCH, DSI0, DSI1, CTL, NR_WINDOWS };

static const struct {
	const char *name;
	phys_addr_t addr;
	unsigned int size;
} windows[] = {
	[GDSC] = { "gdsc", 0xaf03000, SZ_4K },
	[BRANCH] = { "branches", 0xaf02000, SZ_4K },
	[DSI0] = { "dsi0", 0xae94000, SZ_1K },
	[DSI1] = { "dsi1", 0xae96000, SZ_1K },
	[CTL] = { "ctl", 0xae02000, SZ_4K },
};

enum gate {
	GCC_AHB, GCC_XO, GCC_HF, GCC_SF, AHB, MDP, VSYNC,
	BYTE0, BYTE0_INTF, PCLK0, ESC0, BYTE1, BYTE1_INTF, PCLK1, ESC1, NR_GATES,
};

static const struct {
	const char *name;
	unsigned int offset;
} gates[NR_GATES] = {
	[GCC_AHB] = { "row_gcc_disp_ahb", 0xb00c },
	[GCC_XO] = { "row_gcc_disp_xo", 0xb030 },
	[GCC_HF] = { "row_gcc_disp_hf", 0xb024 },
	[GCC_SF] = { "row_gcc_disp_sf", 0xb070 },
	[AHB] = { "row_mdss_ahb", 0x080 },
	[MDP] = { "row_mdss_mdp", 0x00c },
	[VSYNC] = { "row_mdss_vsync", 0x024 },
	[BYTE0] = { "row_mdss_byte0", 0x028 },
	[BYTE0_INTF] = { "row_mdss_byte0_intf", 0x02c },
	[PCLK0] = { "row_mdss_pclk0", 0x004 },
	[ESC0] = { "row_mdss_esc0", 0x038 },
	[BYTE1] = { "row_mdss_byte1", 0x030 },
	[BYTE1_INTF] = { "row_mdss_byte1_intf", 0x034 },
	[PCLK1] = { "row_mdss_pclk1", 0x008 },
	[ESC1] = { "row_mdss_esc1", 0x03c },
};

struct row_clock {
	struct clk_hw hw;
	struct row_splash *display;
	enum gate gate;
};

enum stage { NO_BUS, NO_POWER, NO_CLOCKS, NO_SPLASH, NO_ROUTE, INHERITED };

struct row_state {
	u32 enabled, running, power, hosts, ahb_hwcg;
	u32 paths[6], mixers[6];
	enum stage stage;
};

struct row_splash {
	struct regmap *gcc;
	const void __iomem *base[NR_WINDOWS];
	struct row_state first;
	struct row_clock clocks[NR_GATES];
	struct clk_bulk_data refs[NR_GATES];
	unsigned int held;
	bool fixture;
	int drop;
	bool bad_read;
};

/* QEMU only. A forbidden downstream access must fail the test. */
static u32 row_fixture(struct row_splash *d, enum window w, unsigned int off)
{
	unsigned int i;

	if (w == GCC && off == gates[GCC_AHB].offset && d->drop == NR_GATES + 3)
		return CBCR_ENABLE | AHB_HWCG | CBCR_OFF;
	if (w == GCC || w == BRANCH) {
		if (w == BRANCH && d->drop == NR_GATES)
			d->bad_read = true;
		for (i = 0; i < NR_GATES; i++)
			if (gates[i].offset == off)
				return d->drop == i ? CBCR_OFF : CBCR_ENABLE;
	}
	if (w == GDSC && !off) {
		if (d->drop == GCC_AHB || d->drop == GCC_XO)
			d->bad_read = true;
		return d->drop == NR_GATES ? GDSC_COLLAPSE : GDSC_ON;
	}
	if (d->drop >= 0 && d->drop <= NR_GATES && d->drop != GCC_SF)
		d->bad_read = true;
	if ((w == DSI0 || w == DSI1) && off == DSI_SCRATCH_1)
		return !(d->drop == NR_GATES + 1 && w == DSI1);
	if (w == CTL) {
		if (d->drop == NR_GATES + 1)
			d->bad_read = true;
		if (off == CTL_INTF_ACTIVE)
			return d->drop == NR_GATES + 2 ? 0 : DSI_PORTS;
		return off == 0 || (IS_ENABLED(CONFIG_TB_J706F_KMS_RAM) && off == 4);
	}
	d->bad_read = true;
	return U32_MAX;
}

static u32 row_read(struct row_splash *d, enum window w, unsigned int offset)
{
	u32 val;

	if (d->fixture)
		return row_fixture(d, w, offset);
	if (w == GCC)
		return regmap_read(d->gcc, offset, &val) ? U32_MAX : val;
	return readl(d->base[w] + offset);
}

static u32 row_gate(struct row_splash *d, enum gate g)
{
	return row_read(d, g < AHB ? GCC : BRANCH, gates[g].offset);
}

static bool running(u32 v)
{
	return (v & (CBCR_OFF | CBCR_ENABLE)) == CBCR_ENABLE;
}

/*
 * Stock gcc_disp_ahb_clk uses HWCG bit 1. An enabled idle bus can
 * wake on access. Do not extend this exception to other branches.
 */
static bool row_available(enum gate g, u32 val)
{
	if (val == U32_MAX)
		return false;
	if (g == GCC_AHB && (val & AHB_HWCG))
		return val & CBCR_ENABLE;
	return running(val);
}

static u32 row_usable(const struct row_state *s)
{
	return s->enabled & (s->running | s->ahb_hwcg);
}

/* Never read through a gated parent, including on the way back to firmware. */
static bool row_bus_on(struct row_splash *d)
{
	return row_available(GCC_AHB, row_gate(d, GCC_AHB)) && running(row_gate(d, GCC_XO));
}

static bool row_power_on(struct row_splash *d)
{
	return row_bus_on(d) &&
		(row_read(d, GDSC, 0) & (GDSC_ON | GDSC_HW | GDSC_COLLAPSE)) == GDSC_ON;
}

static int row_capture_gates(struct row_splash *d, struct row_state *s)
{
	unsigned int i;
	u32 val;

	for (i = 0; i < NR_GATES; i++) {
		if (i == AHB) {
			if (!row_bus_on(d))
				return 0;
			s->stage = NO_POWER;
			val = row_read(d, GDSC, 0);
			if (val == U32_MAX)
				return -EIO;
			s->power = val & (GDSC_ON | GDSC_HW | GDSC_COLLAPSE);
			if (s->power != GDSC_ON)
				return 0;
			s->stage = NO_CLOCKS;
		}
		if (i >= AHB && !row_power_on(d))
			return -EAGAIN;
		val = row_gate(d, i);
		if (val == U32_MAX)
			return -EIO;
		if (i == GCC_AHB && (val & AHB_HWCG))
			s->ahb_hwcg = BIT(GCC_AHB);
		if (val & CBCR_ENABLE)
			s->enabled |= BIT(i);
		if (!(val & CBCR_OFF))
			s->running |= BIT(i);
	}

	/* SF AXI is optional for the boot plane. Require both command links. */
	if ((row_usable(s) & ~BIT(GCC_SF)) !=
	    (GENMASK(NR_GATES - 1, 0) & ~BIT(GCC_SF)))
		return 0;

	s->stage = NO_SPLASH;
	return 0;
}

static int row_capture(struct row_splash *d, struct row_state *s)
{
	unsigned int i, j;
	u32 val, routes = 0;
	int ret;

	ret = row_capture_gates(d, s);
	if (ret || s->stage != NO_SPLASH)
		return ret;

	for (i = 0; i < 2; i++) {
		if (!row_power_on(d) || !running(row_gate(d, AHB)))
			return -EAGAIN;
		val = row_read(d, DSI0 + i, DSI_SCRATCH_1);
		if (val == U32_MAX)
			return -EIO;
		if (val == 1)
			s->hosts |= BIT(i);
	}
	if (s->hosts != 3)
		return 0;

	s->stage = NO_ROUTE;
	for (i = 0; i < ARRAY_SIZE(s->paths); i++) {
		if (!row_power_on(d) || !running(row_gate(d, AHB)) || !running(row_gate(d, MDP)))
			return -EAGAIN;
		val = row_read(d, CTL, i * 0x200 + CTL_INTF_ACTIVE);
		if (val == U32_MAX)
			return -EIO;
		s->paths[i] = val & DSI_PORTS;
		if (!s->paths[i])
			continue;
		for (j = 0; j < 4; j++) {
			val = row_read(d, CTL, i * 0x200 + j * 4);
			if (val == U32_MAX)
				return -EIO;
			if (val)
				s->mixers[i] |= BIT(j);
		}
		if (s->mixers[i])
			routes |= s->paths[i];
	}
	if (routes == DSI_PORTS)
		s->stage = INHERITED;
	return 0;
}

/* Firmware owns the gates. Validate an inherited gate instead of retuning it. */
static int row_prepare(struct clk_hw *hw)
{
	struct row_clock *c = container_of(hw, struct row_clock, hw);

	if (c->gate >= AHB && !row_power_on(c->display))
		return -EHOSTDOWN;
	return row_available(c->gate, row_gate(c->display, c->gate)) ? 0 : -EAGAIN;
}

static const struct clk_ops row_ops = {
	.prepare = row_prepare,
};

static int row_hold(struct device *dev, struct row_splash *d)
{
	unsigned int i;
	int ret;

	for (i = 0; i < NR_GATES; i++) {
		struct clk_init_data init = {
			.name = gates[i].name,
			.ops = &row_ops,
			.flags = CLK_IGNORE_UNUSED,
		};
		struct row_clock *c = &d->clocks[i];
		struct clk *clk;

		if (!(row_usable(&d->first) & BIT(i)))
			continue;
		c->gate = i;
		c->display = d;
		c->hw.init = &init;
		ret = devm_clk_hw_register(dev, &c->hw);
		if (ret)
			return ret;
		clk = devm_clk_hw_get_clk(dev, &c->hw, NULL);
		if (IS_ERR(clk))
			return PTR_ERR(clk);
		d->refs[d->held++].clk = clk;
	}
	return clk_bulk_prepare_enable(d->held, d->refs);
}

static void row_release(void *data)
{
	struct row_splash *d = data;
	struct row_state last = {};
	int ret = 0;

	pr_info(TAG "RECHECK\n");
	ret = row_capture(d, &last);
	/* Only the instantaneous busy bit may differ for an enabled HWCG bus. */
	if (!ret && last.ahb_hwcg && (last.enabled & BIT(GCC_AHB)) &&
	    last.ahb_hwcg == d->first.ahb_hwcg) {
		if ((last.running ^ d->first.running) & BIT(GCC_AHB))
			pr_info(TAG "AHB ACTIVITY\n");
		last.running = (last.running & ~BIT(GCC_AHB)) |
			       (d->first.running & BIT(GCC_AHB));
	}
	if (ret || d->bad_read || memcmp(&last, &d->first, sizeof(last)))
		pr_err(TAG "CHANGED\n");
	else
		pr_info(TAG "UNCHANGED\n");
	clk_bulk_disable_unprepare(d->held, d->refs);
	pr_info(TAG "RELEASED\n");
}

static void row_unmap(void *addr)
{
	iounmap((void __iomem *)addr);
}

static void row_put_gcc(void *dev)
{
	put_device(dev);
}

static int row_map(struct platform_device *pdev, struct row_splash *d)
{
	struct device_node *node;
	struct platform_device *gcc;
	struct device *dev = &pdev->dev;
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	int ret, i;

	if (!of_machine_is_compatible(IS_ENABLED(CONFIG_TB_J706F_KMS_RAM) ?
				      "lenovo,tb-j706f-kms" : "lenovo,tb-j706f-splash") ||
	    !(pgprot_val(prot) & PTE_RDONLY) || (pgprot_val(prot) & (PTE_WRITE | PTE_USER)))
		return -EINVAL;
	node = of_find_compatible_node(NULL, NULL, "qcom,sm7150-gcc");
	if (!node)
		return -ENODEV;
	gcc = of_find_device_by_node(node);
	of_node_put(node);
	if (!gcc)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, row_put_gcc, &gcc->dev);
	if (ret)
		return ret;
	d->gcc = dev_get_regmap(&gcc->dev, NULL);
	if (!d->gcc)
		return -ENODEV;

	for (i = GDSC; i < NR_WINDOWS; i++) {
		const struct resource *res;
		void __iomem *base;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, windows[i].name);
		if (!res || res->start != windows[i].addr || resource_size(res) != windows[i].size)
			return -EINVAL;
		if (!devm_request_mem_region(dev, res->start, windows[i].size, dev_name(dev)))
			return -EBUSY;
		base = __ioremap_prot(res->start, windows[i].size, prot);
		if (!base)
			return -ENOMEM;
		ret = devm_add_action_or_reset(dev, row_unmap, (__force void *)base);
		if (ret)
			return ret;
		d->base[i] = base;
	}
	return 0;
}

static int row_simulate(struct row_splash *d)
{
	int i;

	for (i = 0; i <= NR_GATES + 3; i++) {
		struct row_state test = {};
		enum stage want = NO_CLOCKS;

		if (i == GCC_AHB || i == GCC_XO)
			want = NO_BUS;
		else if (i == GCC_SF || i == NR_GATES + 3)
			want = INHERITED;
		else if (i == NR_GATES)
			want = NO_POWER;
		else if (i == NR_GATES + 1)
			want = NO_SPLASH;
		else if (i == NR_GATES + 2)
			want = NO_ROUTE;
		d->drop = i;
		if (row_capture(d, &test) || test.stage != want || d->bad_read)
			return -EINVAL;
	}
	if (row_available(GCC_AHB, AHB_HWCG | CBCR_OFF) ||
	    row_available(GCC_AHB, CBCR_ENABLE | CBCR_OFF) ||
	    row_available(GCC_AHB, U32_MAX) ||
	    row_available(GCC_XO, AHB_HWCG | CBCR_OFF | CBCR_ENABLE))
		return -EINVAL;
	d->drop = -1;
	pr_info(TAG "VM-HWCG\n");
	return 0;
}

static void row_report(const struct row_state *s)
{
	static const char * const stages[] = {
		"BUS-OFF", "POWER-GUARD", "CLOCKS-OFF", "NO-SPLASH", "NO-ROUTE", "ACTIVE",
	};
	unsigned int i, ctl = 0, ports = 0;

	for (i = 0; i < ARRAY_SIZE(s->paths); i++) {
		if (s->mixers[i]) {
			ctl++;
			ports |= s->paths[i];
		}
	}

	pr_info(TAG "AHB hwcg=%u\n", !!s->ahb_hwcg);
	pr_info(TAG "GCC ahb=%u xo=%u hf=%u sf=%u\n",
		!!(row_usable(s) & BIT(GCC_AHB)),
		!!(s->running & s->enabled & BIT(GCC_XO)),
		!!(s->running & s->enabled & BIT(GCC_HF)),
		!!(s->running & s->enabled & BIT(GCC_SF)));
	pr_info(TAG "POWER sampled=%u on=%u auto=%u collapse=%u\n",
		s->stage >= NO_POWER, !!(s->power & GDSC_ON),
		!!(s->power & GDSC_HW), !!(s->power & GDSC_COLLAPSE));
	pr_info(TAG "CLOCKS enabled=%u running=%u hosts=%u\n",
		s->enabled, s->running, s->hosts);
	pr_info(TAG "ROUTE ctl=%u ports=%u\n", ctl, hweight32(ports));
	pr_info(TAG "STATE %s\n", stages[s->stage]);
}

int j706f_splash_acquire(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct row_splash *d;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->fixture = of_machine_is_compatible("linux,dummy-virt");
	if (!d->fixture) {
		ret = row_map(pdev, d);
		if (ret)
			goto fail;
		pr_info(TAG "READONLY\n");
	} else {
		ret = row_simulate(d);
		if (ret)
			goto fail;
		pr_info(TAG "VM-GUARDS\n");
	}

	ret = row_capture(d, &d->first);
	if (ret)
		goto fail;
	row_report(&d->first);
	ret = row_hold(dev, d);
	if (ret)
		goto fail;
	ret = devm_add_action_or_reset(dev, row_release, d);
	if (ret)
		goto fail;
#ifdef CONFIG_TB_J706F_KMS_RAM
	platform_set_drvdata(pdev, d);
#endif
	pr_info(TAG "HELD refs=%u\n", d->held);
	if (d->first.stage == INHERITED)
		pr_info(TAG "ADOPTED\n");
	else
		pr_info(TAG "SKIPPED\n");
	return 0;
fail:
	pr_err(TAG "REJECT code=%d\n", ret);
	return ret;
}

#ifdef CONFIG_TB_J706F_KMS_RAM
#define KMS_TAG J706F_POWER_TAG "KMS "

/* 4.14 dsi_ctrl_hw_cmn.c: command MDP/DMA underflow and four HS lane pairs. */
#define DSI_FIFO_MDP_UNDER	BIT(7)
#define DSI_FIFO_ERRORS		(DSI_FIFO_MDP_UNDER | BIT(10) | 0xcccc0000U)

enum row_dsi_reg {
	ROW_CTRL, ROW_FMT, ROW_STREAM, ROW_TOTAL, ROW_DSC, ROW_FIFO, ROW_STATUS, ROW_IRQ,
};

/* Relative to the DSI block, including its version word. */
static const struct {
	const char *name;
	unsigned int offset;
	u32 fixture;
} dsi_regs[] = {
	[ROW_CTRL] = { "ctrl", 0x004, 5 },
	[ROW_FMT] = { "fmt", 0x040, 8 },
	[ROW_STREAM] = { "stream", 0x058, (3841 << 16) | 0x39 },
	[ROW_TOTAL] = { "total", 0x05c, (1600 << 16) | 1280 },
	[ROW_DSC] = { "dsc", 0x2a8, 0 },
	[ROW_FIFO] = { "fifo", 0x00c, 0 },
	[ROW_STATUS] = { "status", 0x008, BIT(2) },
	[ROW_IRQ] = { "irq", 0x110, 0 },
};

static const char *row_mdp_guard(struct platform_device *pdev, struct row_splash *d)
{
	if (!d || d->first.stage != INHERITED || !j706f_mdp_ready(pdev))
		return "state";
	if (!row_power_on(d))
		return "power";
	if (!running(row_gate(d, AHB)))
		return "ahb";
	if (!running(row_gate(d, GCC_HF)) || !running(row_gate(d, MDP)) ||
	    !running(row_gate(d, VSYNC)))
		return "clock";
	return NULL;
}

bool j706f_kms_mdp_ready(struct platform_device *pdev)
{
	return !row_mdp_guard(pdev, platform_get_drvdata(pdev));
}

static bool row_link_on(struct row_splash *d, unsigned int link)
{
	enum gate byte = link ? BYTE1 : BYTE0;

	return running(row_gate(d, byte)) && running(row_gate(d, byte + 1)) &&
		running(row_gate(d, byte + 2)) && running(row_gate(d, byte + 3));
}

static int row_dsi_read(struct platform_device *pdev, unsigned int sample, unsigned int link,
			enum row_dsi_reg reg, u32 *value)
{
	struct row_splash *d = platform_get_drvdata(pdev);
	const char *reason = row_mdp_guard(pdev, d);
	u32 v;

	/* Stop before accessing a gated host, including between status reads. */
	if (!reason && !row_link_on(d, link))
		reason = "clock";
	if (reason) {
		pr_err(KMS_TAG "GUARD sample=%u link=%u reason=%s\n", sample, link, reason);
		return -EAGAIN;
	}

	if (d->fixture) {
		v = dsi_regs[reg].fixture;
		if (reg == ROW_STATUS && sample % 6 < 2)
			v = 0;
		if (sample && reg == ROW_IRQ)
			v = BIT(8);
	} else {
		v = row_read(d, DSI0 + link, dsi_regs[reg].offset);
	}
	if (v == U32_MAX) {
		pr_err(KMS_TAG "INVALID sample=%u link=%u reg=%s\n",
		       sample, link, dsi_regs[reg].name);
		return -EIO;
	}
	*value = v;
	return 0;
}

/* Read status without acknowledging or altering any interrupt. */
int j706f_kms_tx(struct platform_device *pdev, struct j706f_tx *tx, unsigned int sample)
{
	unsigned int i;
	int ret;

	*tx = (struct j706f_tx){};
	for (i = 0; i < 2; i++) {
		u32 status, fifo, irq;

		ret = row_dsi_read(pdev, sample, i, ROW_STATUS, &status);
		if (ret)
			return ret;
		ret = row_dsi_read(pdev, sample, i, ROW_FIFO, &fifo);
		if (ret)
			return ret;
		tx->fifo[i] = fifo & DSI_FIFO_ERRORS;
		if (fifo & DSI_FIFO_MDP_UNDER)
			tx->under |= BIT(i);
		ret = row_dsi_read(pdev, sample, i, ROW_IRQ, &irq);
		if (ret)
			return ret;
		if (status & BIT(2))
			tx->busy |= BIT(i);
		if (irq & BIT(8))
			tx->done |= BIT(i);
		if (irq & BIT(10))
			tx->done |= BIT(i + 2);
	}
	return 0;
}

static int row_dsi_streams(struct platform_device *pdev, bool report)
{
	unsigned int i;
	int ret;

	for (i = 0; i < 2; i++) {
		u32 ctrl, stream, total, fmt, dsc, fifo;

		ret = row_dsi_read(pdev, 0, i, ROW_CTRL, &ctrl);
		if (ret)
			return ret;
		ret = row_dsi_read(pdev, 0, i, ROW_FMT, &fmt);
		if (ret)
			return ret;
		ret = row_dsi_read(pdev, 0, i, ROW_STREAM, &stream);
		if (ret)
			return ret;
		ret = row_dsi_read(pdev, 0, i, ROW_TOTAL, &total);
		if (ret)
			return ret;
		ret = row_dsi_read(pdev, 0, i, ROW_DSC, &dsc);
		if (ret)
			return ret;
		if (report) {
			ret = row_dsi_read(pdev, 0, i, ROW_FIFO, &fifo);
			if (ret)
				return ret;
			pr_info(KMS_TAG "DSI link=%u w=%u h=%u wc=%u fmt=%u mode=%u dsc=%u dt=%u under=%u\n",
				i, total & 0xffff, total >> 16, stream >> 16, fmt & 15,
				ctrl & 7, dsc & 1, stream & 0x3f, !!(fifo & DSI_FIFO_MDP_UNDER));
			if (fifo & DSI_FIFO_ERRORS)
				return -EIO;
		}
		/* Only accept full-width, uncompressed RGB888, VC0 DCS long writes. */
		if ((ctrl & 7) != 5 || (fmt & 15) != 8 || (dsc & 1) ||
		    (stream & 0x33f) != 0x39 || (stream >> 16) != 3841 ||
		    total != ((1600 << 16) | 1280))
			return -EINVAL;
	}
	return 0;
}

int j706f_kms_streams(struct platform_device *pdev)
{
	return row_dsi_streams(pdev, true);
}

/* Recheck configuration separately from the paired FIFO samples. */
int j706f_kms_streams_valid(struct platform_device *pdev)
{
	return row_dsi_streams(pdev, false);
}

static bool row_same_gates(const struct row_state *s, const struct row_state *first)
{
	return s->power == first->power && s->ahb_hwcg == first->ahb_hwcg &&
		s->enabled == first->enabled && row_usable(s) == row_usable(first);
}

struct row_clk_reg {
	unsigned int offset;
	u32 fixture;
};

static int row_clk_read(struct platform_device *pdev, const struct row_clk_reg *reg,
			u32 *value)
{
	struct row_splash *d = platform_get_drvdata(pdev);

	if (row_mdp_guard(pdev, d) || !row_link_on(d, 0) || !row_link_on(d, 1))
		return -EAGAIN;
	*value = d->fixture ? reg->fixture : row_read(d, BRANCH, reg->offset);
	return *value == U32_MAX ? -EIO : 0;
}

/*
 * 4.14 dispcc-sdmmagpie.c and clk-rcg2.c. Offsets are relative to
 * DISP_CC + 0x2000. Read CFG, pixel M/N and byte interface dividers
 * only. Report the register encodings, since PLL rates are unknown.
 */
int j706f_kms_clocks(struct platform_device *pdev, unsigned int phase)
{
	enum { BYTE_CFG, INTF_DIV, PIXEL_CFG, PIXEL_M, PIXEL_N, NR_LINK_REGS };
	static const struct row_clk_reg mdp_cfg = { 0x0cc, 0x103 };
	static const struct row_clk_reg link_regs[2][NR_LINK_REGS] = {
		{
			[BYTE_CFG] = { 0x114, 0x101 }, [INTF_DIV] = { 0x128, 1 },
			[PIXEL_CFG] = { 0x09c, 0x101 }, [PIXEL_M] = { 0x0a0, 0 },
			[PIXEL_N] = { 0x0a4, 0 },
		}, {
			[BYTE_CFG] = { 0x130, 0x201 }, [INTF_DIV] = { 0x144, 1 },
			[PIXEL_CFG] = { 0x0b4, 0x201 }, [PIXEL_M] = { 0x0b8, 0 },
			[PIXEL_N] = { 0x0bc, 0 },
		},
	};
	struct row_splash *d = platform_get_drvdata(pdev);
	struct row_state s = {};
	u32 mdp, link[2][NR_LINK_REGS];
	unsigned int i, j;
	int ret;

	if (!j706f_kms_mdp_ready(pdev))
		return -EAGAIN;
	ret = row_capture_gates(d, &s);
	if (ret)
		return ret;
	if (s.stage != NO_SPLASH || !row_same_gates(&s, &d->first))
		return -EAGAIN;
	ret = row_clk_read(pdev, &mdp_cfg, &mdp);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(link_regs); i++) {
		for (j = 0; j < NR_LINK_REGS; j++) {
			ret = row_clk_read(pdev, &link_regs[i][j], &link[i][j]);
			if (ret)
				return ret;
		}
	}

	pr_info(KMS_TAG "CLOCKS phase=%u enabled=%u running=%u hwcg=%u\n",
		phase, s.enabled, s.running, !!s.ahb_hwcg);
	pr_info(KMS_TAG "MDPCLK phase=%u src=%u hid=%u\n",
		phase, (mdp >> 8) & 7, mdp & 31);
	for (i = 0; i < ARRAY_SIZE(link_regs); i++) {
		u32 byte = link[i][BYTE_CFG], pixel = link[i][PIXEL_CFG];

		pr_info(KMS_TAG "DSICLK phase=%u link=%u bsrc=%u bhid=%u intf=%u psrc=%u phid=%u mode=%u m=%u nreg=%u\n",
			phase, i, (byte >> 8) & 7, byte & 31, link[i][INTF_DIV] & 3,
			(pixel >> 8) & 7, pixel & 31, (pixel >> 12) & 3,
			link[i][PIXEL_M] & 255, link[i][PIXEL_N] & 255);
	}
	return 0;
}

/* Require the very same command links, clock requests and mixer routing. */
int j706f_kms_route(struct platform_device *pdev, unsigned int *ctl, unsigned int *mixers)
{
	struct row_splash *d = platform_get_drvdata(pdev);
	struct row_state s = {};
	unsigned int i, found = 0;

	if (!d || !j706f_mdp_ready(pdev) || d->first.stage != INHERITED ||
	    row_capture(d, &s) || s.stage != INHERITED || !row_same_gates(&s, &d->first) ||
	    memcmp(s.paths, d->first.paths, sizeof(s.paths)) ||
	    memcmp(s.mixers, d->first.mixers, sizeof(s.mixers)))
		return -EAGAIN;

	for (i = 0; i < ARRAY_SIZE(s.paths); i++) {
		if (!s.paths[i])
			continue;
		if (s.paths[i] != DSI_PORTS || !s.mixers[i] || (s.mixers[i] & ~3U))
			return -ENODEV;
		*ctl = i;
		*mixers = s.mixers[i];
		found++;
	}
	return found == 1 ? 0 : -EINVAL;
}
#endif
