// SPDX-License-Identifier: GPL-2.0
/*
 * DMA-BUF system heap exporter
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#include <linux/highmem.h>
#include <linux/err.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>

#include "heap-helpers.h"

static void system_heap_free(struct heap_helper_buffer *buffer)
{
	unsigned int i;

	for (i = 0; i < buffer->pagecount; i++)
		__free_page(buffer->pages[i]);
}

static struct dma_buf *system_heap_allocate(struct dma_heap *heap,
					     unsigned long len,
					     u32 fd_flags, u64 heap_flags)
{
	struct heap_helper_buffer *buffer;
	unsigned int i;
	int ret = -ENOMEM;

	if (len >> PAGE_SHIFT > totalram_pages / 2)
		return ERR_PTR(-ENOMEM);

	buffer = heap_buffer_alloc(heap, len);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	buffer->release_pages = system_heap_free;
	for (i = 0; i < buffer->pagecount; i++) {
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto err;
		}
		buffer->pages[i] = alloc_page(GFP_HIGHUSER | __GFP_ZERO |
					      __GFP_ACCOUNT | __GFP_NOWARN);
		if (!buffer->pages[i])
			goto err;
		cond_resched();
	}

	return heap_buffer_export(buffer, fd_flags);

err:
	buffer->pagecount = i;
	heap_buffer_free(buffer);
	return ERR_PTR(ret);
}

static const struct dma_heap_ops system_heap_ops = {
	.allocate = system_heap_allocate,
};

static int __init system_heap_create(void)
{
	const struct dma_heap_export_info info = {
		.name = "system",
		.ops = &system_heap_ops,
	};

	return PTR_ERR_OR_ZERO(dma_heap_add(&info));
}
device_initcall(system_heap_create);
