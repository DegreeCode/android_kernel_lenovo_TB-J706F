// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only TB-J706F RAM diagnostic. Validate the submitted DRM framebuffer
 * in memory and observe the inherited route at the former pre-write check.
 * No framebuffer address, mixer state or command reaches the display.
 */
#include <linux/delay.h>
#include <linux/io.h>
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
#define CTL_WB		0x0ec
#define CTL_CWB		0x0f0
#define CTL_INTF	0x0f4
#define LM_OP		0x000
#define LM_SIZE		0x004
#define LM_RIGHT	BIT(31)
#define FILL_ENABLE	BIT(16)
#define ROW_SAMPLES	10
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
	const void __iomem *base;
	u32 op, size;
	u32 saved[ARRAY_SIZE(stages)][6];
};

struct row_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct platform_device *pdev;
	const void __iomem *ctl;
	unsigned int index, mask;
	struct row_lm lm[2];
	bool fixture;
	u32 status;
};

/* Revalidate all upstream guards after each sleep and before CTL/LM access. */
static int row_route_valid(struct row_kms *k, unsigned int sample)
{
	unsigned int ctl, mask, i;
	int ret;

	ret = j706f_kms_route(k->pdev, &ctl, &mask);
	if (ret)
		goto fail;
	ret = -ENODEV;
	if (ctl != k->index || mask != k->mask)
		goto fail;
	ret = -EBUSY;
	if (readl(k->ctl + CTL_INTF) != (BIT(1) | BIT(2)) ||
	    readl(k->ctl + CTL_WB) || readl(k->ctl + CTL_CWB))
		goto fail;
	/* Require idle immediately. Do not poll across an unguarded sleep. */
	if (readl(k->ctl + CTL_START) || readl(k->ctl + CTL_FLUSH)) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		if (!(mask & BIT(i)))
			continue;
		/* Reject active upper SSPP stages and extra rectangles. */
		if (!readl(k->ctl + 4 * i) || readl(k->ctl + 0x40 + 4 * i) ||
		    readl(k->ctl + 0x70 + 4 * i) || readl(k->ctl + 0xa0 + 4 * i))
			goto fail;
	}
	return 0;
fail:
	pr_err(TAG "ROUTE-FAIL sample=%u\n", sample);
	return ret;
}

static int row_snapshot(struct row_kms *k)
{
	unsigned int i, j, n, x = 0;
	unsigned int width = k->mask == 3 ? 1280 : 2560;
	int ret;

	ret = row_route_valid(k, 0);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];

		if (!(k->mask & BIT(i)))
			continue;
		lm->op = readl(lm->base + LM_OP);
		lm->size = readl(lm->base + LM_SIZE);
		pr_info(TAG "MIXER index=%u width=%u height=%u\n",
			i, lm->size & 0xffff, lm->size >> 16);
		if (lm->size != ((ROW_HEIGHT << 16) | width) ||
		    (lm->op & GENMASK(11, 8)) || !!(lm->op & LM_RIGHT) != !!x)
			return -EINVAL;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++)
				lm->saved[j][n] = readl(lm->base + stages[j] + 4 * n);
			if (lm->saved[j][0] & FILL_ENABLE)
				return -EINVAL;
		}
		x += width;
	}
	return x == 2560 ? 0 : -EINVAL;
}

/* Report the first changed word, never its contents or an absolute address. */
static int row_compare(const struct row_kms *k, unsigned int sample)
{
	unsigned int i, j, n, offset;

	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		const struct row_lm *lm = &k->lm[i];

		if (!(k->mask & BIT(i)))
			continue;
		offset = LM_OP;
		if (readl(lm->base + offset) != lm->op)
			goto changed;
		offset = LM_SIZE;
		if (readl(lm->base + offset) != lm->size)
			goto changed;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++) {
				offset = stages[j] + 4 * n;
				if (readl(lm->base + offset) != lm->saved[j][n])
					goto changed;
			}
		}
	}
	return 0;
changed:
	pr_err(TAG "MISMATCH sample=%u mixer=%u offset=%u\n", sample, i, offset);
	return -EBUSY;
}

static int row_observe(struct row_kms *k)
{
	u32 first = 0, seen = 0, last = 0, cleared = 0, persistent = 3;
	unsigned int i, link;
	struct j706f_tx tx;
	int ret;

	for (i = 0; i < ROW_SAMPLES; i++) {
		/* Sample zero follows the same checks as the v13 rejection. */
		if (i)
			usleep_range(5000, 5500);
		ret = row_route_valid(k, i);
		if (ret)
			return ret;
		ret = row_compare(k, i);
		if (ret)
			return ret;
		ret = j706f_kms_tx(k->pdev, &tx, i);
		if (ret)
			return ret;

		if (!i)
			first = tx.busy;
		seen |= tx.busy;
		cleared |= last & ~tx.busy;
		persistent &= tx.busy;
		last = tx.busy;
		if (i && i != ROW_SAMPLES - 1)
			continue;
		for (link = 0; link < 2; link++) {
			u32 done = ((tx.done >> link) & 1) |
				   (((tx.done >> (link + 2)) & 1) << 1);

			pr_info(TAG "LINK sample=%u link=%u busy=%u under=%u done=%u\n",
				i, link, !!(tx.busy & BIT(link)), !!(tx.under & BIT(link)), done);
		}
	}
	/* A continuously busy link is a valid observation. No kick follows. */
	pr_info(TAG "OBSERVE samples=%u first=%u seen=%u last=%u cleared=%u persistent=%u\n",
		ROW_SAMPLES, first, seen, last, cleared, persistent);
	return 0;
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
static int row_colors(struct drm_plane_state *plane)
{
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(plane);
	const u32 *data;
	unsigned int x, y;

	if (shadow->data[0].is_iomem || iosys_map_is_null(&shadow->data[0]))
		return -EINVAL;
	data = shadow->data[0].vaddr;
	for (y = 0; y < ROW_HEIGHT; y++)
		for (x = 0; x < 2560; x++)
			if (data[y * 2560 + x] != palette[y / BAND_HEIGHT])
				return -EINVAL;
	return 0;
}

static void row_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc,
		       struct drm_plane_state *plane)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);
	int ret;

	k->status = 3;
	ret = row_colors(plane);
	if (ret)
		goto fail;
	pr_info(TAG "PATTERN-OK\n");
	ret = j706f_kms_streams(k->pdev);
	if (ret)
		goto fail;
	pr_info(TAG "READONLY\n");
	ret = row_snapshot(k);
	if (ret)
		goto fail;
	pr_info(TAG "SNAPSHOT-OK\n");
	ret = row_observe(k);
	if (ret)
		goto fail;
	k->status = 1;
	return;
fail:
	pr_err(TAG "REJECT code=%d\n", ret);
}

static void row_disable(struct drm_simple_display_pipe *pipe)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);

	if (k->status == 1) {
		k->status = 2;
		pr_info(TAG "DISABLED\n");
	}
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
	.desc = "J706F read-only display diagnostic",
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
	pr_info(TAG "UNREGISTERED\n");
}

static void row_unmap(void *addr)
{
	iounmap((void __iomem *)addr);
}

static int row_map(struct platform_device *pdev, const char *name, phys_addr_t addr,
		   unsigned int size, const void __iomem **base)
{
	pgprot_t prot = pgprot_device(PAGE_KERNEL_RO);
	const struct resource *res;
	struct device *dev = &pdev->dev;

	if (!(pgprot_val(prot) & PTE_RDONLY) || (pgprot_val(prot) & (PTE_WRITE | PTE_USER)))
		return -EINVAL;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || res->start != addr || resource_size(res) != size)
		return -EINVAL;
	/* The inherited splash status view already owns the CTL resource. */
	if (addr != 0xae02000 && !devm_request_mem_region(dev, addr, size, dev_name(dev)))
		return -EBUSY;
	*base = __ioremap_prot(addr, size, prot);
	if (!*base)
		return -ENOMEM;
	return devm_add_action_or_reset(dev, row_unmap, (__force void *)*base);
}

static int row_resources(struct row_kms *k)
{
	/* QEMU models one static, full-width mixer and a quiet controller. */
	static const u32 ctl[] = { [0] = 1, [CTL_INTF / 4] = BIT(1) | BIT(2) };
	static const u32 lm[0x320 / 4] = { [LM_SIZE / 4] = (ROW_HEIGHT << 16) | 2560 };
	struct platform_device *pdev = k->pdev;
	unsigned int i;
	int ret;

	ret = j706f_kms_route(pdev, &k->index, &k->mask);
	if (ret || k->index >= 6 || !k->mask || k->mask > 3)
		return -ENODEV;
	if (k->fixture) {
		if (k->index || k->mask != 1)
			return -EINVAL;
		k->ctl = (__force const void __iomem *)ctl;
		k->lm[0].base = (__force const void __iomem *)lm;
	} else {
		ret = row_map(pdev, "ctl", 0xae02000, SZ_4K, &k->ctl);
		if (ret)
			return ret;
		k->ctl += k->index * 0x200;
		for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
			if (!(k->mask & BIT(i)))
				continue;
			ret = row_map(pdev, i ? "lm1" : "lm0", 0xae45000 + i * 0x1000,
				      0x320, &k->lm[i].base);
			if (ret)
				return ret;
		}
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
