// SPDX-License-Identifier: GPL-2.0-only
/*
 * One-shot DRM primary plane for the TB-J706F RAM diagnostic. The only
 * representable framebuffer is four solid bands. Use the inherited command
 * mode timing and four unused mixer fill stages, never a new fetch address.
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
#define CTL_PREPARE	0x0d0
#define CTL_WB		0x0ec
#define CTL_CWB		0x0f0
#define CTL_INTF	0x0f4
#define LM_OP		0x000
#define LM_SIZE		0x004
#define LM_RIGHT	BIT(31)
#define FILL_ENABLE	BIT(16)
#define FILL_MODE	(FILL_ENABLE | BIT(8))
#define ROW_TIMEOUT_NS	(200000ULL * NSEC_PER_USEC)
#define IDLE_SAMPLES	101
#define FRAME_SAMPLES	2000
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
	u32 op, size, layer;
	u32 saved[ARRAY_SIZE(stages)][6];
	u32 programmed[ARRAY_SIZE(stages)][6];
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
	bool fixture, dirty, restore_attempted;
	u32 status;
};

/* Only a kick of our own may leave START or FLUSH pending. */
static int row_route_valid(struct row_kms *k, unsigned int sample, u32 *pending)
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
	ret = -EBUSY;
	if (readl(k->ctl + CTL_INTF) != (BIT(1) | BIT(2)) ||
	    readl(k->ctl + CTL_WB) || readl(k->ctl + CTL_CWB))
		goto fail;
	start = readl(k->ctl + CTL_START);
	flush = readl(k->ctl + CTL_FLUSH);
	if (start == U32_MAX || flush == U32_MAX) {
		ret = -EIO;
		goto fail;
	}
	if (pending) {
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

static int row_plan(struct row_lm *lm, unsigned int width, unsigned int x)
{
	unsigned int i;

	if (lm->size != ((ROW_HEIGHT << 16) | width) ||
	    (lm->op & GENMASK(11, 8)) || !!(lm->op & LM_RIGHT) != !!x)
		return -EINVAL;

	if ((width != 2560 && width != 1280) || (x && (width != 1280 || x != 1280)))
		return -EINVAL;
	lm->count = ARRAY_SIZE(stages);

	for (i = 0; i < lm->count; i++) {
		u32 color = palette[i];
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

static int row_snapshot(struct row_kms *k)
{
	unsigned int i, j, n, x = 0;
	unsigned int width = k->mask == 3 ? 1280 : 2560;
	int ret;

	ret = row_route_valid(k, 0, NULL);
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
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++) {
				u32 val = readl(lm->base + stages[j] + 4 * n);

				if (val == U32_MAX)
					return -EIO;
				lm->saved[j][n] = val;
			}
		}
		ret = row_plan(lm, width, x);
		if (ret)
			return ret;
		x += width;
	}
	return x == 2560 ? 0 : -EINVAL;
}

/* Report the first changed word, never its contents or an absolute address. */
static int row_compare(const struct row_kms *k, unsigned int sample, bool programmed)
{
	unsigned int i, j, n, offset;

	for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
		const struct row_lm *lm = &k->lm[i];
		u32 op;

		if (!(k->mask & BIT(i)))
			continue;
		op = lm->op | (programmed ? GENMASK(11, 8) : 0);
		offset = LM_OP;
		if (readl(lm->base + offset) != op)
			goto changed;
		offset = LM_SIZE;
		if (readl(lm->base + offset) != lm->size)
			goto changed;
		for (j = 0; j < ARRAY_SIZE(stages); j++) {
			const u32 *p = programmed ? lm->programmed[j] : lm->saved[j];

			for (n = 0; n < ARRAY_SIZE(lm->saved[j]); n++) {
				offset = stages[j] + 4 * n;
				if (readl(lm->base + offset) != p[n])
					goto changed;
			}
		}
	}
	return 0;
changed:
	pr_err(TAG "MISMATCH sample=%u mixer=%u offset=%u\n", sample, i, offset);
	return -EBUSY;
}

struct row_wait {
	struct j706f_tx prior;
	u32 samples, first, seen, us;
};

static int row_timeout(bool restore, const char *phase, u32 samples, u32 busy, u32 pending)
{
	pr_err(TAG "TIMEOUT restore=%u phase=%s samples=%u busy=%u pending=%u\n",
	       restore, phase, samples, busy, pending);
	return -ETIMEDOUT;
}

/*
 * An idle sample triggers an immediate second guarded sample. If either
 * link becomes busy again, keep the original deadline. Before restoring,
 * compare against our exact pattern instead of the firmware snapshot.
 */
static int row_wait_idle(struct row_kms *k, bool restore, struct row_wait *wait)
{
	u64 start = ktime_get_ns();
	bool confirming = false;
	unsigned int i;
	int ret;

	for (i = 0; i < IDLE_SAMPLES; i++) {
		u64 elapsed;

		if (ktime_get_ns() - start >= ROW_TIMEOUT_NS)
			break;
		ret = row_route_valid(k, i, NULL);
		if (ret)
			return ret;
		ret = row_compare(k, i, restore);
		if (ret)
			return ret;
		if (confirming) {
			ret = j706f_kms_streams_valid(k->pdev);
			if (ret)
				return ret;
		}
		ret = j706f_kms_tx(k->pdev, &wait->prior, i);
		if (ret || wait->prior.under)
			return ret ? ret : -EIO;
		if (!i)
			wait->first = wait->prior.busy;
		wait->seen |= wait->prior.busy;
		wait->samples++;
		elapsed = ktime_get_ns() - start;
		if (elapsed >= ROW_TIMEOUT_NS)
			break;
		if (confirming && !wait->prior.busy) {
			wait->us = elapsed / NSEC_PER_USEC;
			return 0;
		}
		confirming = !wait->prior.busy;
		if (!confirming && i + 1 < IDLE_SAMPLES)
			usleep_range(2000, 2200);
	}
	return row_timeout(restore, "idle", wait->samples, wait->prior.busy, 0);
}

/* Watch both links even while CTL consumes the kick. Never clear IRQs. */
static int row_wait_frame(struct row_kms *k, bool restore, const struct j706f_tx *prior)
{
	u32 busy = 0, fresh = 0, under = 0, pending = 0;
	struct j706f_tx tx = {};
	u64 start = ktime_get_ns();
	unsigned int i = 0;
	bool idle = false;
	int ret;

	while (i < FRAME_SAMPLES && ktime_get_ns() - start < ROW_TIMEOUT_NS) {
		idle = false;
		ret = row_route_valid(k, i, &pending);
		if (ret)
			goto out;
		ret = j706f_kms_tx(k->pdev, &tx, i);
		under |= tx.under;
		if (ret || under) {
			ret = ret ? ret : -EIO;
			goto out;
		}
		i++;
		busy |= tx.busy;
		fresh |= tx.done & ~prior->done;
		idle = !pending && !tx.busy;
		if (ktime_get_ns() - start >= ROW_TIMEOUT_NS)
			break;
		/* A DONE bit already latched before START is not evidence. */
		if (idle && ((busy | fresh | (fresh >> 2)) & 3) == 3)
			goto out;
		if (i < FRAME_SAMPLES)
			usleep_range(80, 120);
	}
	ret = row_timeout(restore, "frame", i, tx.busy, pending);
out:
	pr_info(TAG "TX restore=%u busy=%u fresh=%u idle=%u under=%u\n",
		restore, busy, fresh, idle, under);
	return ret;
}

static int row_program(struct row_kms *k, bool restore)
{
	struct row_wait wait = {};
	u32 bits = BIT(17) | (k->mask << 6);
	unsigned int i, j, n;
	int ret, check;

	if (restore != k->dirty)
		return -EINVAL;
	ret = row_wait_idle(k, restore, &wait);
	if (ret)
		return ret;

	/* Keep the last idle check, PREPARE, staging and kickoff together. */
	k->dirty = true;
	writel(1, k->ctl + CTL_PREPARE);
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
	/* Commit all staged mixer words before the CTL latch and kickoff. */
	wmb();
	writel(bits, k->ctl + CTL_FLUSH);
	writel(1, k->ctl + CTL_START);
	if (k->fixture) {
		/* Emulate consumption only in the in-memory QEMU controller. */
		writel(0, k->ctl + CTL_START);
		writel(0, k->ctl + CTL_FLUSH);
	}

	pr_info(TAG "WAIT restore=%u samples=%u first=%u seen=%u last=%u us=%u\n",
		restore, wait.samples, wait.first, wait.seen, wait.prior.busy, wait.us);
	pr_info(TAG "PREPARE restore=%u\n", restore);
	ret = row_wait_frame(k, restore, &wait.prior);

	/* Verify register state independently of evidence of transmission. */
	check = row_route_valid(k, 0, NULL);
	if (check)
		return ret ? ret : check;
	check = row_compare(k, 0, !restore);
	if (ret)
		pr_info(TAG "READBACK restore=%u match=%u\n", restore, !check);
	if (restore && !check)
		k->dirty = false;
	return ret ? ret : check;
}

static void row_restore(struct row_kms *k)
{
	int ret;

	/* Disable, failed enable and DRM shutdown share one restore attempt. */
	if (!k->dirty || k->restore_attempted)
		return;
	k->restore_attempted = true;
	ret = row_program(k, true);
	if (ret) {
		k->status = 3;
		pr_err(TAG "RESTORE-FAIL code=%d\n", ret);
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
	pr_info(TAG "GBR-ROWS\n");
	ret = row_snapshot(k);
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

		if (k->index || k->mask != 1)
			return -EINVAL;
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
