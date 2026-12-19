/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_PIXELS_H
#define J706F_PIXELS_H

/*
 * Reuse exactly the frame the display is already fetching. No address
 * move or page-table change. Only the RAM diagnostic owns this mapping.
 */
static void row_pixels_release(void *data)
{
	struct row_kms *k = data;

	if (k->fixture && k->front)
		kvfree_sensitive((__force void *)k->front, ROW_FRAME_BYTES);
	k->front = NULL;
	if (k->saved)
		kvfree_sensitive(k->saved, ROW_FRAME_BYTES);
	if (k->shadow)
		kvfree_sensitive(k->shadow, ROW_FRAME_BYTES);
	if (k->bounce)
		kvfree_sensitive(k->bounce, SZ_64K);
	k->saved = NULL;
	k->shadow = NULL;
	k->bounce = NULL;
	k->saved_valid = false;
}

static int row_pixels_ready(struct row_kms *k)
{
	int ret;

	if (!k->source.valid || k->source.pitch != ROW_PITCH ||
	    (k->source.offset & (PAGE_SIZE - 1)) ||
	    k->source.offset > ROW_SPLASH_SIZE - ROW_FRAME_BYTES)
		return -ERANGE;
	ret = row_source_check(k->pdev, &k->source);
	if (ret)
		return ret;
	return j706f_mdp_identity(k->pdev);
}

static int row_pixels_map(struct row_kms *k)
{
	struct device *dev = &k->pdev->dev;
	phys_addr_t addr;
	int ret;

	if (k->front || k->saved)
		return -EBUSY;
	ret = row_pixels_ready(k);
	if (ret)
		return ret;
	addr = ROW_SPLASH_BASE + k->source.offset;
	if (k->fixture) {
		void *ram = kvzalloc(ROW_FRAME_BYTES, GFP_KERNEL);

		k->front = (__force void __iomem *)ram;
	} else {
		if (!devm_request_mem_region(dev, addr, ROW_FRAME_BYTES, dev_name(dev)))
			return -EBUSY;
		k->front = devm_ioremap_wc(dev, addr, ROW_FRAME_BYTES);
	}
	if (!k->front)
		return -ENOMEM;
	k->saved = kvmalloc(ROW_FRAME_BYTES, GFP_KERNEL);
	k->shadow = kvmalloc(ROW_FRAME_BYTES, GFP_KERNEL);
	k->bounce = kvmalloc(SZ_64K, GFP_KERNEL);
	if (!k->saved || !k->shadow || !k->bounce) {
		row_pixels_release(k);
		return -ENOMEM;
	}
	return 0;
}

/* The reserved frame and its backup never leave the diagnostic. */
static int row_pixels_save(struct row_kms *k)
{
	unsigned int off;
	int ret;

	if (!k->front || !k->saved || !k->bounce || !k->shadow || k->saved_valid)
		return -EINVAL;
	ret = row_pixels_ready(k);
	if (ret)
		return ret;
	memcpy_fromio(k->saved, k->front, ROW_FRAME_BYTES);
	/* Order the snapshot before rereading the same pages. */
	mb();
	for (off = 0; off < ROW_FRAME_BYTES; off += PAGE_SIZE) {
		memcpy_fromio(k->bounce, k->front + off, PAGE_SIZE);
		if (memcmp(k->bounce, k->saved + off, PAGE_SIZE))
			return -ESTALE;
	}
	ret = row_pixels_ready(k);
	if (ret)
		return ret;
	memcpy(k->shadow, k->saved, ROW_FRAME_BYTES);
	k->saved_valid = true;
	pr_info(TAG "SAVED bytes=%u\n", ROW_FRAME_BYTES);
	return 0;
}

static u32 row_native_pixel(u32 pixel, bool swap)
{
	if (swap)
		pixel = ((pixel & 0xff) << 16) | (pixel & 0xff00) | ((pixel >> 16) & 0xff);
	return pixel | 0xff000000U;
}

/*
 * Compare changed pages with the last confirmed image before touching
 * them, then read back all changed bytes. Check the whole frame on the
 * first and last pass. Never derive an address from userspace.
 */
static int row_pixels_copy(struct row_kms *k, bool restore)
{
	unsigned int off, i;
	u32 *page = k->bounce;
	u32 *verify;
	bool changed = false;
	int ret;

	if (!k->saved_valid || !k->front || !page || !k->shadow || !k->saved ||
	    (!restore && (!k->buffer || k->frames >= ROW_FRAMES)))
		return -EINVAL;
	verify = page + PAGE_SIZE / sizeof(*page);
	ret = row_pixels_ready(k);
	if (ret)
		return ret;
	for (off = 0; off < ROW_FRAME_BYTES; off += PAGE_SIZE) {
		u32 *last = k->shadow + off / sizeof(*last);
		bool same;

		/* Bound the interval between source and translation checks even
		 * during a full-frame replacement or restoration.
		 */
		if (off && !(off % 0x200000U)) {
			ret = row_pixels_ready(k);
			if (ret)
				return ret;
		}
		if (restore) {
			memcpy(page, k->saved + off, PAGE_SIZE);
		} else {
			const u32 *src = k->buffer + off / sizeof(*src);

			for (i = 0; i < PAGE_SIZE / sizeof(*page); i++)
				page[i] = row_native_pixel(src[i], k->source.swap_rb);
		}
		same = !memcmp(page, last, PAGE_SIZE);
		if (same && !restore && k->frames)
			continue;
		memcpy_fromio(verify, k->front + off, PAGE_SIZE);
		if (memcmp(verify, last, PAGE_SIZE))
			return -ESTALE;
		if (same)
			continue;
		k->frame_dirty = true;
		k->pattern = true;
		memcpy_toio(k->front + off, page, PAGE_SIZE);
		/* Complete WC stores before checking the visible contents. */
		mb();
		memcpy_fromio(verify, k->front + off, PAGE_SIZE);
		if (memcmp(verify, page, PAGE_SIZE))
			return -EIO;
		memcpy(last, page, PAGE_SIZE);
		changed = true;
	}
	if (!restore && !changed)
		return -ENODATA;
	/* Finish all pixel accesses before rechecking the display route. */
	mb();
	return row_pixels_ready(k);
}

#endif /* J706F_PIXELS_H */
