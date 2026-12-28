// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * EROFS Zstandard format 0, based on Linux v6.13 fs/erofs/decompressor_zstd.c.
 * Use the 4.14 streaming API and one bounded workspace per mounted image.
 */
#include <linux/zstd.h>
#include "compress.h"

struct z_erofs_zstd {
	struct mutex lock;
	ZSTD_DStream *stream;
	unsigned int window_size;
	u8 discard[PAGE_SIZE];
	u8 workspace[] __aligned(8);
};

int z_erofs_load_zstd_config(struct super_block *sb,
			     const struct z_erofs_zstd_cfgs *cfg, int size)
{
	struct z_erofs_zstd *ctx;
	unsigned int window;
	size_t bytes;

	if (size < (int)sizeof(*cfg) || cfg->format ||
	    cfg->windowlog > ilog2(Z_EROFS_PCLUSTER_MAX_SIZE) - ZSTD_WINDOWLOG_MIN) {
		erofs_err(sb, "invalid or unsupported Zstd configuration");
		return -EINVAL;
	}
	window = 1U << (cfg->windowlog + ZSTD_WINDOWLOG_MIN);
	bytes = ZSTD_DStreamWorkspaceBound(window);
	ctx = kvmalloc(sizeof(*ctx) + bytes, GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->stream = ZSTD_initDStream(window, ctx->workspace, bytes);
	if (!ctx->stream) {
		kvfree(ctx);
		return -ENOMEM;
	}
	mutex_init(&ctx->lock);
	ctx->window_size = window;
	EROFS_SB(sb)->zstd = ctx;
	return 0;
}

static int z_erofs_zstd_decode(const struct z_erofs_decompress_req *rq,
			       struct z_erofs_zstd *ctx, const u8 *src)
{
	unsigned int remaining = rq->outputsize, offset = rq->pageofs_out;
	ZSTD_frameParams params;
	ZSTD_inBuffer in;
	unsigned int i = 0;
	size_t ret;

	/* The format pads the first block with zeroes before the frame. */
	{
		const u8 *start = src + rq->pageofs_in;
		unsigned int scan = min_t(unsigned int,
					 PAGE_SIZE - rq->pageofs_in,
					 rq->inputsize);

		in.src = memchr_inv(start, 0, scan);
		if (!in.src)
			return -EFSCORRUPTED;
		in.size = rq->inputsize - ((const u8 *)in.src - start);
	}
	in.pos = 0;
	if (ZSTD_getFrameParams(&params, in.src, in.size) ||
	    !params.windowSize || params.windowSize > ctx->window_size ||
	    params.dictID || params.frameContentSize > Z_EROFS_PCLUSTER_MAX_DSIZE ||
	    ZSTD_findFrameCompressedSize(in.src, in.size) != in.size)
		return -EFSCORRUPTED;
	if (params.frameContentSize &&
	    (params.frameContentSize < remaining ||
	     (!rq->partial_decoding && params.frameContentSize != remaining)))
		return -EFSCORRUPTED;

	/* DStream maintains the history, even across sparse output pages. */
	ZSTD_resetDStream(ctx->stream);
	do {
		struct page *page = rq->out[i++];
		u8 *dst = page ? kmap_atomic(page) : ctx->discard;
		ZSTD_outBuffer out = {
			.dst = dst + offset,
			.size = min_t(unsigned int, remaining, PAGE_SIZE - offset),
		};

		ret = ZSTD_decompressStream(ctx->stream, &out, &in);
		if (page)
			kunmap_atomic(dst);
		if (ZSTD_isError(ret) || out.pos != out.size)
			return -EFSCORRUPTED;
		remaining -= out.pos;
		if (!ret)
			return remaining || in.pos != in.size ? -EFSCORRUPTED : 0;
		offset = 0;
		cond_resched();
	} while (remaining);

	/* A page read can stop in the middle of a longer extent. */
	return rq->partial_decoding ? 0 : -EFSCORRUPTED;
}

int z_erofs_zstd_decompress(const struct z_erofs_decompress_req *rq)
{
	struct z_erofs_zstd *ctx = EROFS_SB(rq->sb)->zstd;
	unsigned int pages = PAGE_ALIGN(rq->pageofs_in + rq->inputsize) >>
				PAGE_SHIFT;
	const u8 *src;
	int ret;

	if (!ctx || rq->inplace_io || !rq->inputsize || rq->pageofs_in >= PAGE_SIZE ||
	    rq->inputsize > Z_EROFS_PCLUSTER_MAX_SIZE || !rq->outputsize ||
	    rq->outputsize > Z_EROFS_PCLUSTER_MAX_DSIZE ||
	    rq->pageofs_out >= PAGE_SIZE ||
	    rq->pageofs_in + rq->inputsize > (pages << PAGE_SHIFT))
		return -EFSCORRUPTED;

	src = pages == 1 ? kmap(*rq->in) : erofs_vm_map_ram(rq->in, pages);
	if (!src)
		return -ENOMEM;
	mutex_lock(&ctx->lock);
	ret = z_erofs_zstd_decode(rq, ctx, src);
	mutex_unlock(&ctx->lock);
	if (pages == 1)
		kunmap(*rq->in);
	else
		vm_unmap_ram(src, pages);
	return ret;
}
