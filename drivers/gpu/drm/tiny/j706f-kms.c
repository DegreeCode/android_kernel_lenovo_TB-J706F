// SPDX-License-Identifier: GPL-2.0-only
/*
 * Isolated TB-J706F command-mode frame test. Pause automatic refresh
 * before the first mixer change. Keep the original scanout addresses.
 * Restore the firmware mixer image before rearming the primary interface.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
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
#define ROW_HEIGHT	1600
#define DRM_IOCTL_J706F_STATUS DRM_IOR(DRM_COMMAND_BASE, __u32)

static const u32 stages[] = { 0xc8, 0xe0, 0xf8, 0x110 };
static const struct drm_display_mode row_mode = {
	.clock = 266734, .hdisplay = 2560, .hsync_start = 2624,
	.hsync_end = 2648, .htotal = 2724, .vdisplay = ROW_HEIGHT,
	.vsync_start = 1620, .vsync_end = 1624, .vtotal = 1632,
	.width_mm = 248, .height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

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
	if (!devm_request_mem_region(dev, addr, size, dev_name(dev)))
		return -EBUSY;
	*base = __ioremap_prot(addr, size, prot);
	if (!*base)
		return -ENOMEM;
	return devm_add_action_or_reset(dev, row_unmap, (__force void *)*base);
}

#include "j706f-dpu.h"

struct row_controls {
	u32 te[2];
	u32 ar[2];
};

struct row_lm {
	void __iomem *base;
	u32 op, size, layer;
	u32 saved[ARRAY_SIZE(stages)][6];
	u32 programmed[ARRAY_SIZE(stages)][6];
};

struct row_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct platform_device *pdev;
	void __iomem *ctl;
	unsigned int index, mask;
	struct row_lm lm[2];
	struct row_dpu dpu;
	struct row_controls orig, state;
	bool pattern, frame_dirty, frame_fault, restore_attempted;
	void __iomem *master;
	u32 simulated[2];
	unsigned int dirty;
	bool fixture;
	u32 status;
};

/* Revalidate all upstream guards after each sleep and before CTL/LM access. */
static int row_route_check(struct row_kms *k, unsigned int sample, u32 *pending)
{
	unsigned int ctl, mask, i;
	u32 start, flush;
	int ret;

	ret = j706f_kms_route(k->pdev, &ctl, &mask);
	if (ret)
		goto fail;
	ret = -ENODEV;
	if (ctl != k->index || mask != k->mask)
		goto fail;
	ret = -EAGAIN;
	if (!j706f_kms_mdp_ready(k->pdev))
		goto fail;
	ret = -EBUSY;
	if (readl(k->ctl + CTL_INTF) != (BIT(1) | BIT(2)) ||
	    readl(k->ctl + CTL_WB) || readl(k->ctl + CTL_CWB))
		goto fail;
	/* Only the bounded poll for our own request may see pending bits. */
	start = readl(k->ctl + CTL_START);
	flush = readl(k->ctl + CTL_FLUSH);
	if (start == U32_MAX || flush == U32_MAX) {
		ret = -EIO;
		goto fail;
	}
	if (pending) {
		if ((start & ~1U) || (flush & ~(BIT(17) | (k->mask << 6)))) {
			ret = -EIO;
			goto fail;
		}
		*pending = (start ? BIT(0) : 0) | (flush ? BIT(1) : 0);
	} else if (start || flush) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];
		u32 layer;

		if (!(mask & BIT(i)))
			continue;
		/* Preserve the exact SSPP routing, with no upper stages or extra rectangles. */
		layer = readl(k->ctl + 4 * i);
		if (!layer || layer == U32_MAX || (lm->layer && lm->layer != layer) ||
		    readl(k->ctl + 0x40 + 4 * i) || readl(k->ctl + 0x70 + 4 * i) ||
		    readl(k->ctl + 0xa0 + 4 * i))
			goto fail;
		lm->layer = layer;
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

	ret = row_route_check(k, 0, NULL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		struct row_lm *lm = &k->lm[i];

		if (!(k->mask & BIT(i)))
			continue;
		if (!j706f_kms_mdp_ready(k->pdev))
			return -EAGAIN;
		lm->op = readl(lm->base + LM_OP);
		lm->size = readl(lm->base + LM_SIZE);
		if (lm->size != ((ROW_HEIGHT << 16) | width) ||
		    (lm->op & GENMASK(11, 8)) || !!(lm->op & LM_RIGHT) != !!x)
			return -EINVAL;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++) {
				u32 val = readl(lm->base + stages[j] + 4 * n);

				if (val == U32_MAX)
					return -EIO;
				lm->saved[j][n] = val;
			}
			if (lm->saved[j][0] & FILL_ENABLE)
				return -EINVAL;
		}
		pr_info(TAG "MIXER index=%u width=%u height=%u\n",
			i, lm->size & 0xffff, lm->size >> 16);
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
		const u32 (*words)[6] = k->pattern ? lm->programmed : lm->saved;
		u32 op = lm->op | (k->pattern ? GENMASK(11, 8) : 0);

		if (!(k->mask & BIT(i)))
			continue;
		if (!j706f_kms_mdp_ready(k->pdev))
			return -EAGAIN;
		offset = LM_OP;
		if (readl(lm->base + offset) != op)
			goto changed;
		offset = LM_SIZE;
		if (readl(lm->base + offset) != lm->size)
			goto changed;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++) {
				offset = stages[j] + 4 * n;
				if (readl(lm->base + offset) != words[j][n])
					goto changed;
			}
		}
	}
	return 0;
changed:
	pr_err(TAG "MISMATCH sample=%u mixer=%u offset=%u\n", sample, i, offset);
	return -EBUSY;
}

static int row_guard(struct row_kms *k, unsigned int sample)
{
	int ret;

	ret = row_route_check(k, sample, NULL);
	if (ret)
		return ret;
	return row_compare(k, sample);
}

#include "j706f-refresh.h"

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
	pr_info(TAG "HANDOVER\n");
	ret = row_snapshot(k);
	if (ret)
		goto fail;
	pr_info(TAG "SNAPSHOT-OK\n");
	ret = row_handover(k);
	if (ret)
		goto fail;
	k->status = 1;
	pr_info(TAG "COMMIT-OK\n");
	return;
fail:
	pr_err(TAG "REJECT code=%d\n", ret);
}

static void row_disable(struct drm_simple_display_pipe *pipe)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);

	if (k->status == 1) {
		k->status = 3;
		if (row_finish(k))
			return;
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
	.desc = "J706F guarded command frame",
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
	if (k->frame_dirty && !k->restore_attempted)
		row_finish(k);
	pr_info(TAG "UNREGISTERED\n");
}

static int row_resources(struct row_kms *k)
{
	/* QEMU uses writable fixture RAM, never physical MMIO. */
	static u32 ctl[] = { [0] = 1, [1] = 2, [CTL_INTF / 4] = BIT(1) | BIT(2) };
	static u32 lm[2][0x320 / 4] = {
		{ [LM_SIZE / 4] = (ROW_HEIGHT << 16) | 1280 },
		{ [LM_OP / 4] = LM_RIGHT, [LM_SIZE / 4] = (ROW_HEIGHT << 16) | 1280 },
	};
	struct platform_device *pdev = k->pdev;
	struct device *dev = &pdev->dev;
	struct resource *res;
	unsigned int i;
	int ret;

	ret = j706f_kms_route(pdev, &k->index, &k->mask);
	if (ret || k->index || k->mask != 3)
		return -ENODEV;
	if (k->fixture) {
		k->ctl = (__force void __iomem *)ctl;
		for (i = 0; i < ARRAY_SIZE(k->lm); i++)
			k->lm[i].base = (__force void __iomem *)lm[i];
	} else {
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "ctl");
		if (!res || res->start != 0xae02000 || resource_size(res) != SZ_4K)
			return -EINVAL;
		/* The read-only splash view already holds the CTL resource. */
		k->ctl = devm_ioremap(dev, res->start, 0x1e0);
		if (!k->ctl)
			return -ENOMEM;
		for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
			res = platform_get_resource_byname(pdev, IORESOURCE_MEM, i ? "lm1" : "lm0");
			if (!res || res->start != 0xae45000 + i * 0x1000 ||
			    resource_size(res) != 0x320)
				return -EINVAL;
			k->lm[i].base = devm_ioremap_resource(dev, res);
			if (IS_ERR(k->lm[i].base))
				return PTR_ERR(k->lm[i].base);
		}
	}
	ret = row_dpu_map(pdev, &k->dpu, k->mask, k->fixture);
	if (ret)
		return ret;
	ret = row_refresh_map(k);
	if (ret)
		return ret;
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
