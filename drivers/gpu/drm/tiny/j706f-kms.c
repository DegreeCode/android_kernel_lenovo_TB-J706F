// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copy GEM pixels to the validated firmware scanout buffer, preserving
 * both fetch addresses and the compositor. The only controller writes
 * are command-mode handover, flush and kickoff.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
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
#define ROW_FRAMES	32
#define DRM_IOCTL_J706F_ADVANCE DRM_IOW(DRM_COMMAND_BASE + 1, __u32)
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
#include "j706f-source.h"

struct row_controls {
	u32 te[2];
	u32 ar[2];
};

struct row_lm {
	const void __iomem *base;
	u32 op, size, layer;
	u32 saved[ARRAY_SIZE(stages)][6];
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
	struct row_source source;
	struct mutex lock;
	struct drm_framebuffer *fb;
	struct iosys_map maps[DRM_FORMAT_MAX_PLANES];
	const u32 *buffer;
	void __iomem *front;
	void *saved;
	u32 *shadow, *bounce;
	bool saved_valid;
	u32 frames;
	struct row_controls orig, state;
	bool pattern, frame_dirty, frame_fault, restore_attempted;
	void __iomem *master;
	u32 simulated[2];
	unsigned int dirty;
	bool fixture;
	u32 status;
};

#include "j706f-pixels.h"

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
		/* ROW's STAGE_3 must keep fetching VIG pixels, never a solid fill. */
		if (layer == (ROW_BORDER_OUT | (5U << (3 * i))) &&
		    (readl(lm->base + 0x68) & FILL_ENABLE))
			goto fail;
		lm->layer = layer;
	}
	if (k->source.valid)
		return row_source_check(k->pdev, &k->source);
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

		if (!(k->mask & BIT(i)))
			continue;
		if (!j706f_kms_mdp_ready(k->pdev))
			return -EAGAIN;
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

/* A shadow plane mapping expires at the end of the atomic commit.
 * Hold an independent mapping and framebuffer reference until disable.
 */
static void row_unpin(struct row_kms *k)
{
	if (k->fb) {
		k->buffer = NULL;
		drm_gem_fb_vunmap(k->fb, k->maps);
		drm_framebuffer_put(k->fb);
		k->fb = NULL;
	}
}

static int row_pin(struct row_kms *k, struct drm_framebuffer *fb)
{
	int ret;

	if (k->fb || !fb || fb->format->num_planes != 1 ||
	    fb->modifier != DRM_FORMAT_MOD_LINEAR || fb->offsets[0] ||
	    fb->pitches[0] != ROW_PITCH || fb->height != ROW_HEIGHT)
		return -EINVAL;
	ret = drm_gem_fb_vmap(fb, k->maps, NULL);
	if (ret)
		return ret;
	drm_framebuffer_get(fb);
	k->fb = fb;
	if (k->maps[0].is_iomem || iosys_map_is_null(&k->maps[0])) {
		row_unpin(k);
		return -EINVAL;
	}
	k->buffer = k->maps[0].vaddr;
	return 0;
}

/* Registered after the pixel mapping, so a last shutdown attempt can
 * still use it even if PID 1 failed before disabling the DRM plane.
 */
static void row_scanout_release(void *data)
{
	struct row_kms *k = data;

	mutex_lock(&k->lock);
	if (k->frame_dirty && !k->restore_attempted)
		row_finish(k);
	row_unpin(k);
	mutex_unlock(&k->lock);
}

static int row_present(struct row_kms *k, u32 index)
{
	int ret;

	if (k->status != 1 || !index || index >= ROW_FRAMES || index != k->frames ||
	    !k->buffer || k->restore_attempted || !k->frame_dirty || k->frame_fault)
		return -EINVAL;
	ret = row_program(k, &k->state, false);
	if (ret) {
		k->status = 3;
		pr_err(TAG "FRAME-FAIL index=%u code=%d\n", index, ret);
		if (k->frame_dirty && !k->restore_attempted)
			row_finish(k);
	}
	return ret;
}

static void row_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc,
		       struct drm_plane_state *plane)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);
	int ret;

	mutex_lock(&k->lock);
	k->status = 3;
	ret = row_pin(k, plane->fb);
	if (ret)
		goto fail;
	ret = j706f_kms_streams(k->pdev);
	if (ret)
		goto fail;
	pr_info(TAG "HANDOVER\n");
	ret = row_snapshot(k);
	if (ret)
		goto fail;
	pr_info(TAG "SNAPSHOT-OK\n");
	ret = row_source_snapshot(k->pdev, &k->source, k->lm[0].layer, k->lm[1].layer);
	if (ret)
		goto fail;
	ret = row_pixels_map(k);
	if (ret)
		goto fail;
	ret = devm_add_action_or_reset(&k->pdev->dev, row_pixels_release, k);
	if (ret)
		goto fail;
	ret = devm_add_action(&k->pdev->dev, row_scanout_release, k);
	if (ret)
		goto fail;
	pr_info(TAG "IDENTITY-OK\n");
	ret = row_handover(k);
	if (ret)
		goto fail;
	k->status = 1;
	pr_info(TAG "COMMIT-OK\n");
	mutex_unlock(&k->lock);
	return;
fail:
	row_unpin(k);
	pr_err(TAG "REJECT code=%d\n", ret);
	mutex_unlock(&k->lock);
}

static void row_disable(struct drm_simple_display_pipe *pipe)
{
	struct row_kms *k = container_of(pipe, struct row_kms, pipe);

	mutex_lock(&k->lock);
	if (k->status == 1) {
		k->status = 3;
		if (!row_finish(k) && k->frames == ROW_FRAMES) {
			k->status = 2;
			pr_info(TAG "DISABLED\n");
		}
	}
	row_unpin(k);
	mutex_unlock(&k->lock);
}

static const struct drm_simple_display_pipe_funcs row_pipe = {
	.check = row_check,
	.enable = row_enable,
	.disable = row_disable,
};

#define to_row(dev) container_of(dev, struct row_kms, drm)

static int row_status(struct drm_device *dev, void *data, struct drm_file *file)
{
	*(__u32 *)data = READ_ONCE(to_row(dev)->status);
	return 0;
}

static int row_advance(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct row_kms *k = to_row(dev);
	int ret;

	mutex_lock(&k->lock);
	ret = row_present(k, *(__u32 *)data);
	mutex_unlock(&k->lock);
	return ret;
}

static const struct drm_ioctl_desc row_ioctls[] = {
	DRM_IOCTL_DEF_DRV(J706F_ADVANCE, row_advance, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(J706F_STATUS, row_status, DRM_MASTER),
};

DEFINE_DRM_GEM_FOPS(row_fops);

static const struct drm_driver row_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "j706f-kms",
	.desc = "J706F guarded framebuffer scanout",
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

static int row_resources(struct row_kms *k)
{
	/* QEMU uses writable fixture RAM, never physical MMIO. */
	static u32 ctl[] = {
		[0] = ROW_BORDER_OUT | 5,
		[1] = ROW_BORDER_OUT | (5U << 3),
		[CTL_INTF / 4] = BIT(1) | BIT(2),
	};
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
			ret = row_map(pdev, i ? "lm1" : "lm0", 0xae45000 + i * 0x1000,
				      0x320, &k->lm[i].base);
			if (ret)
				return ret;
		}
	}
	ret = row_source_map(pdev, &k->source, k->fixture);
	if (ret)
		return ret;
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
	mutex_init(&k->lock);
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
