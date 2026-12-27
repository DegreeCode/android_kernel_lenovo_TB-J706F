// SPDX-License-Identifier: GPL-2.0
/*
 * DMA-BUF CMA heap exporter
 *
 * Copyright (C) 2012, 2019, 2020 Linaro Ltd.
 * Author: Benjamin Gaignard for ST-Ericsson.
 * Portions based on Andrew F. Davis' SRAM heap.
 * Copyright (C) 2019 Texas Instruments Incorporated
 */

#include <linux/cma.h>
#include <linux/dma-contiguous.h>
#include <linux/highmem.h>
#include <linux/err.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>

#include "heap-helpers.h"

static void cma_heap_free(struct heap_helper_buffer *buffer)
{
	struct cma *cma = dma_heap_get_drvdata(buffer->heap);

	cma_release(cma, buffer->pages[0], buffer->pagecount);
}

static struct dma_buf *cma_heap_allocate(struct dma_heap *heap,
					  unsigned long len,
					  u32 fd_flags, u64 heap_flags)
{
	struct cma *cma = dma_heap_get_drvdata(heap);
	struct heap_helper_buffer *buffer;
	unsigned int i, align;
	struct page *first;

	if (len > cma_get_size(cma))
		return ERR_PTR(-ENOMEM);

	buffer = heap_buffer_alloc(heap, len);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	align = min_t(unsigned int, get_order(len), CONFIG_CMA_ALIGNMENT);
	first = cma_alloc(cma, buffer->pagecount, align,
			  GFP_KERNEL | __GFP_NOWARN);
	if (!first) {
		heap_buffer_free(buffer);
		return ERR_PTR(-ENOMEM);
	}

	buffer->pages[0] = first;
	buffer->release_pages = cma_heap_free;
	for (i = 0; i < buffer->pagecount; i++) {
		if (fatal_signal_pending(current)) {
			heap_buffer_free(buffer);
			return ERR_PTR(-EINTR);
		}
		buffer->pages[i] = nth_page(first, i);
		clear_highpage(buffer->pages[i]);
		cond_resched();
	}

	return heap_buffer_export(buffer, fd_flags);
}

static const struct dma_heap_ops cma_heap_ops = {
	.allocate = cma_heap_allocate,
};

static int __init cma_heap_create(void)
{
	struct cma *cma = dev_get_cma_area(NULL);
	struct dma_heap_export_info info = {
		.ops = &cma_heap_ops,
		.priv = cma,
	};

	/* Dedicated ION, display and firmware pools must stay private. */
	if (!cma || !cma_get_size(cma))
		return 0;

	info.name = cma_get_name(cma);
	if (strnchr(info.name, NAME_MAX, '\n'))
		info.name = "default_cma_region";
	return PTR_ERR_OR_ZERO(dma_heap_add(&info));
}
device_initcall(cma_heap_create);
