/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DMA-BUF heap helpers
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#ifndef _HEAP_HELPERS_H
#define _HEAP_HELPERS_H

#include <linux/dma-heap.h>
#include <linux/list.h>
#include <linux/mutex.h>

struct heap_helper_buffer {
	struct dma_heap *heap;
	struct page **pages;
	unsigned int pagecount;
	void (*release_pages)(struct heap_helper_buffer *buffer);
	struct mutex lock; /* protects mappings and vaddr */
	struct list_head mappings;
	void *vaddr;
};

struct heap_helper_buffer *heap_buffer_alloc(struct dma_heap *heap,
					    size_t len);
void heap_buffer_free(struct heap_helper_buffer *buffer);
struct dma_buf *heap_buffer_export(struct heap_helper_buffer *buffer,
				   u32 fd_flags);

#endif
