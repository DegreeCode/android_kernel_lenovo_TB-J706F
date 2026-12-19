// SPDX-License-Identifier: GPL-2.0-only
/*
 * One-shot DRM primary plane for the TB-J706F RAM diagnostic. The only
 * representable framebuffer is four solid bands. Use the inherited command
 * mode timing and four unused mixer fill stages, never a new fetch address.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <soc/qcom/j706f-diag.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

#define TAG J706F_POWER_TAG "KMS "
#define CTL_FLUSH	0x018
#define CTL_START	0x01c
#define CTL_PREPARE	0x0d0
#define CTL_WB		0x0ec
#define CTL_CWB		0x0f0
#define CTL_INTF	0x0f4
#define LM_OP		0x000
#define LM_SIZE		0x004
#define LM_RIGHT	BIT(31)
#define FILL_ENABLE	BIT(16)
#define FILL_MODE	(FILL_ENABLE | BIT(8))
#define BAND_HEIGHT	400
#define ROW_HEIGHT	1600
#define DRM_IOCTL_J706F_STATUS DRM_IOR(DRM_COMMAND_BASE, __u32)

static const u32 palette[] = { 0x982020, 0x209840, 0x2048b0, 0x909090 };
static const u32 stages[] = { 0xc8, 0xe0, 0xf8, 0x110 };
static const struct drm_display_mode row_mode = {
	.clock = 266734, .hdisplay = 2560, .hsync_start = 2624,
	.hsync_end = 2648, .htotal = 2724, .vdisplay = ROW_HEIGHT,
	.vsync_start = 1620, .vsync_end = 1624, .vtotal = 1632,
	.width_mm = 248, .height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

struct row_lm {
	void __iomem *base;
	u32 op, size;
	u32 saved[4][6];
	u32 programmed[4][6];
	unsigned int count;
};

struct row_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct platform_device *pdev;
	void __iomem *ctl;
	unsigned int index, mask;
	struct row_lm lm[2];
	bool fixture, dirty;
	u32 status;
};

static int row_idle(struct row_kms *k)
{
	u32 v;

	if (readl_poll_timeout(k->ctl + CTL_START, v, !v, 100, 120000))
		return -ETIMEDOUT;
	return readl_poll_timeout(k->ctl + CTL_FLUSH, v, !v, 100, 120000);
}

static int row_route_valid(struct row_kms *k)
{
	unsigned int ctl, mask;

	if (j706f_kms_route(k->pdev, &ctl, &mask) ||
	    ctl != k->index || mask != k->mask)
		return -ENODEV;
	if (readl(k->ctl + CTL_INTF) != (BIT(1) | BIT(2)) ||
	    readl(k->ctl + CTL_WB) || readl(k->ctl + CTL_CWB))
		return -EBUSY;
	return row_idle(k);
}

static int row_wait_frame(struct row_kms *k, const struct j706f_tx *prior, bool restore)
{
	struct j706f_tx tx;
	u32 busy = 0, under = 0, fresh = 0;
	unsigned int i;
	int ret;

	/* A latched DONE bit from firmware alone cannot confirm this frame. */
	for (i = 0; i < 500; i++) {
		if (k->fixture) {
			tx = (struct j706f_tx){ .busy = i ? 0 : 3, .done = i ? 3 : 0 };
		} else {
			ret = j706f_kms_tx(k->pdev, &tx);
			if (ret)
				return ret;
		}
		busy |= tx.busy;
		under |= tx.under;
		fresh |= tx.done & ~prior->done;
		if (!tx.busy && ((busy | fresh | (fresh >> 2)) & 3) == 3)
			break;
		usleep_range(80, 120);
	}
	pr_info(TAG "TX restore=%u busy=%u fresh=%u idle=%u under=%u\n",
		restore, busy, fresh, !tx.busy, under);
	return tx.busy ? -ETIMEDOUT : 0;
}

static int row_latch(struct row_kms *k, const struct j706f_tx *prior, bool restore)
{
	u32 bits = BIT(17) | (k->mask << 6);

	/* Commit all staged mixer words before the CTL latch and kickoff. */
	wmb();
	writel(bits, k->ctl + CTL_FLUSH);
	writel(1, k->ctl + CTL_START);
	if (k->fixture) {
		/* Emulate consumption only in the in-memory QEMU controller. */
		writel(0, k->ctl + CTL_START);
		writel(0, k->ctl + CTL_FLUSH);
	}
	if (row_idle(k))
		return -ETIMEDOUT;
	return row_wait_frame(k, prior, restore);
}

static int row_plan(struct row_lm *lm, unsigned int width, unsigned int x, const u32 *colors)
{
	unsigned int i;

	if (lm->size != ((ROW_HEIGHT << 16) | width) ||
	    (lm->op & GENMASK(11, 8)) || !!(lm->op & LM_RIGHT) != !!x)
		return -EINVAL;

	if ((width != 2560 && width != 1280) || (x && (width != 1280 || x != 1280)))
		return -EINVAL;
	lm->count = ARRAY_SIZE(stages);

	for (i = 0; i < lm->count; i++) {
		u32 color = colors[i];
		u32 *p = lm->programmed[i];

		if (lm->saved[i][0] & FILL_ENABLE)
			return -EBUSY;
		/* Mixer components 0, 1 and 2 are green, blue and red respectively. */
		p[0] = FILL_MODE;
		p[1] = 0xff << 16;
		p[2] = (((color >> 8) & 0xff) << 4) | ((color & 0xff) << 20);
		p[3] = (((color >> 16) & 0xff) << 4) | (0xffU << 20);
		p[4] = (BAND_HEIGHT << 16) | width;
		p[5] = (i * BAND_HEIGHT) << 16;
	}
	return 0;
}

static int row_snapshot(struct row_kms *k, const u32 *colors)
{
	unsigned int i, j, n, x = 0;
	unsigned int width = k->mask == 3 ? 1280 : 2560;

	if (row_route_valid(k))
		return -EAGAIN;
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];

		if (!(k->mask & BIT(i)))
			continue;
		/* Reject active upper SSPP stages and extra rectangles. */
		if (!readl(k->ctl + 4 * i) || readl(k->ctl + 0x40 + 4 * i) ||
		    readl(k->ctl + 0x70 + 4 * i) || readl(k->ctl + 0xa0 + 4 * i))
			return -EBUSY;

		lm->op = readl(lm->base + LM_OP);
		lm->size = readl(lm->base + LM_SIZE);
		pr_info(TAG "MIXER index=%u width=%u height=%u\n",
			i, lm->size & 0xffff, lm->size >> 16);
		for (j = 0; j < ARRAY_SIZE(stages); j++)
			for (n = 0; n < 6; n++)
				lm->saved[j][n] = readl(lm->base + stages[j] + 4 * n);
		if (row_plan(lm, width, x, colors))
			return -EINVAL;
		x += width;
	}
	return x == 2560 ? 0 : -EINVAL;
}

static bool row_matches(struct row_kms *k, bool restore)
{
	unsigned int i, j, n;

	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];
		u32 op;

		if (!(k->mask & BIT(i)))
			continue;
		op = lm->op | (restore ? 0 : GENMASK(7 + lm->count, 8));
		if (readl(lm->base + LM_OP) != op || readl(lm->base + LM_SIZE) != lm->size)
			return false;
		for (j = 0; j < lm->count; j++) {
			u32 *p = restore ? lm->saved[j] : lm->programmed[j];

			for (n = 0; n < 6; n++)
				if (readl(lm->base + stages[j] + n * 4) != p[n])
					return false;
		}
	}
	return true;
}

static int row_program(struct row_kms *k, bool restore)
{
	struct j706f_tx prior = {};
	unsigned int i, j, n;

	if (row_route_valid(k))
		return -EAGAIN;
	if (!restore && !row_matches(k, true))
		return -EBUSY;
	if (!k->fixture && (j706f_kms_tx(k->pdev, &prior) || prior.busy))
		return -EBUSY;
	k->dirty = true;
	/* Match the command-mode atomic begin sequence before mixer writes. */
	writel(1, k->ctl + CTL_PREPARE);
	pr_info(TAG "PREPARE restore=%u\n", restore);
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];

		if (!(k->mask & BIT(i)))
			continue;
		for (j = 0; j < lm->count; j++) {
			void __iomem *stage = lm->base + stages[j];
			u32 *p = restore ? lm->saved[j] : lm->programmed[j];

			for (n = 1; n < 6; n++)
				writel(p[n], stage + 4 * n);
			writel(p[0], stage);
		}
		writel(lm->op | (restore ? 0 : GENMASK(7 + lm->count, 8)), lm->base + LM_OP);
	}
	if (row_latch(k, &prior, restore) || !row_matches(k, restore))
		return -EIO;
	k->dirty = !restore;
	return 0;
}

static void row_restore(struct row_kms *k)
{
	if (!k->dirty)
		return;
	if (row_program(k, true)) {
		k->status = 3;
		pr_err(TAG "RESTORE-FAIL\n");
		return;
	}
	if (k->status == 1)
		k->status = 2;
	pr_info(TAG "RESTORED\n");
}

static int row_modes(struct drm_connector *conn)
{
	return drm_connector_helper_get_modes_fixed(conn, &row_mode);
}

static const struct drm_connector_helper_funcs row_helper = {
	.get_modes = row_modes,
};

static const struct drm_connector_funcs row_connector = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static int row_check(struct drm_simple_display_pipe *pipe, struct drm_plane_state *plane,
		     struct drm_crtc_state *crtc)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);

	crtc->no_vblank = true;
	if (!drm_mode_equal(&crtc->mode, &row_mode) || !plane->fb ||
	    plane->fb->width != 2560 || plane->fb->height != ROW_HEIGHT ||
	    plane->fb->pitches[0] != 2560 * 4 || plane->fb->offsets[0] ||
	    plane->fb->format->format != DRM_FORMAT_XRGB8888 || k->status)
		return -EINVAL;
	return 0;
}

/* Only accept the exact low-brightness bars submitted by the built-in PID 1. */
static int row_colors(struct drm_plane_state *plane, u32 *colors)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(plane);
	const u32 *data;
	unsigned int x, y;

	if (shadow->data[0].is_iomem || iosys_map_is_null(&shadow->data[0]))
		return -EINVAL;
	data = shadow->data[0].vaddr;
	for (x = 0; x < 4; x++)
		colors[x] = data[x * BAND_HEIGHT * 2560];
	if (memcmp(colors, palette, sizeof(palette)))
		return -EINVAL;
	for (y = 0; y < ROW_HEIGHT; y++)
		for (x = 0; x < 2560; x++)
			if (data[y * 2560 + x] != colors[y / BAND_HEIGHT])
				return -EINVAL;
	return 0;
}

static void row_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc,
		       struct drm_plane_state *plane)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);
	u32 colors[4];
	int ret;

	k->status = 3;
	ret = row_colors(plane, colors);
	if (ret)
		goto fail;
	pr_info(TAG "PATTERN-OK\n");
	ret = j706f_kms_streams(k->pdev);
	if (ret)
		goto fail;
	pr_info(TAG "GBR-ROWS\n");
	ret = row_snapshot(k, colors);
	if (ret)
		goto fail;
	pr_info(TAG "SNAPSHOT-OK\n");
	ret = row_program(k, false);
	if (ret)
		goto fail;
	k->status = 1;
	pr_info(TAG "COMMIT-OK\n");
	return;
fail:
	pr_err(TAG "REJECT code=%d\n", ret);
	row_restore(k);
}

static void row_disable(struct drm_simple_display_pipe *pipe)
{
	row_restore(container_of(pipe, struct row_kms, pipe));
}

static const struct drm_simple_display_pipe_funcs row_pipe = {
	.check = row_check,
	.enable = row_enable,
	.disable = row_disable,
	DRM_GEM_SIMPLE_DISPLAY_PIPE_SHADOW_PLANE_FUNCS,
};

#define to_row(dev) container_of(dev, struct row_kms, drm)

static int row_status(struct drm_device *dev, void *data, struct drm_file *file)
{
	*(__u32 *)data = READ_ONCE(to_row(dev)->status);
	return 0;
}

static const struct drm_ioctl_desc row_ioctls[] = {
	DRM_IOCTL_DEF_DRV(J706F_STATUS, row_status, DRM_MASTER),
};

DEFINE_DRM_GEM_FOPS(row_fops);

static const struct drm_driver row_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "j706f-kms",
	.desc = "J706F fixed pattern",
	.major = 1,
	.fops = &row_fops,
	.ioctls = row_ioctls,
	.num_ioctls = ARRAY_SIZE(row_ioctls),
	DRM_GEM_SHMEM_DRIVER_OPS,
};

static const struct drm_mode_config_funcs row_config = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static void row_unregister(void *data)
{
	struct row_kms *k = data;

	drm_dev_unregister(&k->drm);
	drm_atomic_helper_shutdown(&k->drm);
	row_restore(k);
	pr_info(TAG "UNREGISTERED\n");
}

static int row_resources(struct row_kms *k)
{
	struct platform_device *pdev = k->pdev;
	struct device *dev = &pdev->dev;
	struct resource *res;
	unsigned int i;
	int ret;

	ret = j706f_kms_route(pdev, &k->index, &k->mask);
	if (ret || k->index >= 6 || !k->mask || k->mask > 3)
		return -ENODEV;

	if (k->fixture) {
		void *mem = devm_kzalloc(dev, SZ_4K, GFP_KERNEL);

		k->ctl = (__force void __iomem *)mem;
		if (!k->ctl)
			return -ENOMEM;
		writel(BIT(1) | BIT(2), k->ctl + CTL_INTF);
		writel(1, k->ctl);
	} else {
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "ctl");
		if (!res || res->start != 0xae02000 || resource_size(res) != SZ_4K)
			return -EINVAL;
		/* The v12 status view already holds this CTL resource. */
		k->ctl = devm_ioremap(dev, res->start + k->index * 0x200, 0x1e0);
		if (!k->ctl)
			return -ENOMEM;
	}

	for (i = 0; i < 2; i++) {
		if (!(k->mask & BIT(i)))
			continue;
		if (k->fixture) {
			void *mem = devm_kzalloc(dev, SZ_4K, GFP_KERNEL);

			k->lm[i].base = (__force void __iomem *)mem;
			if (!k->lm[i].base)
				return -ENOMEM;
			writel((ROW_HEIGHT << 16) | 2560, k->lm[i].base + LM_SIZE);
			continue;
		}
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, i ? "lm1" : "lm0");
		if (!res || res->start != 0xae45000 + i * 0x1000 || resource_size(res) != 0x320)
			return -EINVAL;
		k->lm[i].base = devm_ioremap_resource(dev, res);
		if (IS_ERR(k->lm[i].base))
			return PTR_ERR(k->lm[i].base);
	}
	pr_info(TAG "ROUTE ctl=%u mixers=%u\n", k->index, k->mask);
	return 0;
}

int j706f_kms_register(struct platform_device *pdev)
{
	static const u32 formats[] = { DRM_FORMAT_XRGB8888 };
	static const u64 mods[] = { DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID };
	struct row_kms *k;
	struct drm_device *drm;
	int ret;

	k = devm_drm_dev_alloc(&pdev->dev, &row_driver, struct row_kms, drm);
	if (IS_ERR(k))
		return PTR_ERR(k);
	k->pdev = pdev;
	k->fixture = of_machine_is_compatible("linux,dummy-virt");
	ret = row_resources(k);
	if (ret)
		return ret;

	drm = &k->drm;
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = drm->mode_config.max_width = 2560;
	drm->mode_config.min_height = drm->mode_config.max_height = ROW_HEIGHT;
	drm->mode_config.funcs = &row_config;
	drm_connector_helper_add(&k->connector, &row_helper);
	ret = drm_connector_init(drm, &k->connector, &row_connector, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	ret = drm_simple_display_pipe_init(drm, &k->pipe, &row_pipe, formats, ARRAY_SIZE(formats),
					   mods, &k->connector);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&pdev->dev, row_unregister, k);
	if (!ret)
		pr_info(TAG "REGISTERED\n");
	return ret;
}
