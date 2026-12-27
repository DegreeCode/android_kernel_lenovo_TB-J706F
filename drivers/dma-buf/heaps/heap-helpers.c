// SPDX-License-Identifier: GPL-2.0
/*
 * DMA-BUF heap helpers for cached page-backed allocations.
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019, 2020 Linaro Ltd.
 * Portions based on Andrew F. Davis' SRAM heap.
 * Copyright (C) 2019 Texas Instruments Incorporated
 */

#include <linux/dma-buf.h>
#include <linux/highmem.h>
#include <linux/ion.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "heap-helpers.h"

/* 4.14 does not cache attachment mappings. Each map gets its own table. */
struct heap_mapping {
	struct dma_buf_attachment *attachment;
	struct sg_table table;
	enum dma_data_direction direction;
	unsigned long attrs;
	struct list_head list;
};

static struct sg_table *heap_map(struct dma_buf_attachment *attachment,
				 enum dma_data_direction direction)
{
	struct dma_buf *dmabuf = attachment->dmabuf;
	struct heap_helper_buffer *buffer = dmabuf->priv;
	struct heap_mapping *mapping;
	struct sg_table *table;
	int ret;

	if (!valid_dma_direction(direction))
		return ERR_PTR(-EINVAL);

	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return ERR_PTR(-ENOMEM);
	table = &mapping->table;
	ret = sg_alloc_table_from_pages(table, buffer->pages, buffer->pagecount,
					0, dmabuf->size, GFP_KERNEL);
	if (ret)
		goto err_free;

	mapping->attachment = attachment;
	mapping->direction = direction;
	/* These cached pages have no entry in Qualcomm's ION mapping cache. */
	mapping->attrs = attachment->dma_map_attrs &
			 ~(DMA_ATTR_DELAYED_UNMAP | DMA_ATTR_SKIP_CPU_SYNC);

	mutex_lock(&buffer->lock);
	table->nents = dma_map_sg_attrs(attachment->dev, table->sgl,
					table->orig_nents, direction,
					mapping->attrs);
	if (!table->nents) {
		mutex_unlock(&buffer->lock);
		sg_free_table(table);
		ret = -ENOMEM;
		goto err_free;
	}
	list_add(&mapping->list, &buffer->mappings);
	mutex_unlock(&buffer->lock);
	return table;

err_free:
	kfree(mapping);
	return ERR_PTR(ret);
}

static void heap_unmap_locked(struct heap_mapping *mapping)
{
	struct sg_table *table = &mapping->table;

	list_del(&mapping->list);
	dma_unmap_sg_attrs(mapping->attachment->dev, table->sgl,
			   table->orig_nents, mapping->direction,
			   mapping->attrs);
	sg_free_table(table);
	kfree(mapping);
}

static void heap_unmap(struct dma_buf_attachment *attachment,
		       struct sg_table *table,
		       enum dma_data_direction direction)
{
	struct heap_helper_buffer *buffer = attachment->dmabuf->priv;
	struct heap_mapping *mapping = container_of(table, struct heap_mapping,
						    table);

	mutex_lock(&buffer->lock);
	heap_unmap_locked(mapping);
	mutex_unlock(&buffer->lock);
}

static void heap_detach(struct dma_buf *dmabuf,
			struct dma_buf_attachment *attachment)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;
	struct heap_mapping *mapping, *tmp;

	mutex_lock(&buffer->lock);
	list_for_each_entry_safe(mapping, tmp, &buffer->mappings, list)
		if (mapping->attachment == attachment)
			heap_unmap_locked(mapping);
	mutex_unlock(&buffer->lock);
}

static int heap_begin_cpu_access(struct dma_buf *dmabuf,
				 enum dma_data_direction direction)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;
	struct heap_mapping *mapping;

	mutex_lock(&buffer->lock);
	if (buffer->vaddr)
		invalidate_kernel_vmap_range(buffer->vaddr, dmabuf->size);

	list_for_each_entry(mapping, &buffer->mappings, list)
		dma_sync_sg_for_cpu(mapping->attachment->dev,
				    mapping->table.sgl,
				    mapping->table.orig_nents,
				    mapping->direction);
	mutex_unlock(&buffer->lock);
	return 0;
}

static int heap_end_cpu_access(struct dma_buf *dmabuf,
			       enum dma_data_direction direction)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;
	struct heap_mapping *mapping;

	mutex_lock(&buffer->lock);
	if (buffer->vaddr)
		flush_kernel_vmap_range(buffer->vaddr, dmabuf->size);

	list_for_each_entry(mapping, &buffer->mappings, list)
		dma_sync_sg_for_device(mapping->attachment->dev,
				       mapping->table.sgl,
				       mapping->table.orig_nents,
				       mapping->direction);
	mutex_unlock(&buffer->lock);
	return 0;
}

/* Qualcomm video clients can request a range. Sync the whole SG list. */
static int heap_begin_partial(struct dma_buf *dmabuf,
			      enum dma_data_direction direction,
			      unsigned int offset, unsigned int len)
{
	if (offset > dmabuf->size || len > dmabuf->size - offset)
		return -EINVAL;
	return heap_begin_cpu_access(dmabuf, direction);
}

static int heap_end_partial(struct dma_buf *dmabuf,
			    enum dma_data_direction direction,
			    unsigned int offset, unsigned int len)
{
	if (offset > dmabuf->size || len > dmabuf->size - offset)
		return -EINVAL;
	return heap_end_cpu_access(dmabuf, direction);
}

static int heap_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;
	unsigned long addr = vma->vm_start;
	unsigned long left = vma_pages(vma);
	pgoff_t first = vma->vm_pgoff;
	int ret;

	if (!(vma->vm_flags & VM_MAYSHARE) || first >= buffer->pagecount ||
	    left > buffer->pagecount - first)
		return -EINVAL;

	/*
	 * 4.14 stores PageKmemcg in _mapcount for __GFP_ACCOUNT pages.
	 * Mapping them through file rmap would overwrite that sentinel.
	 * As in ION, the VMA's dma-buf file pins the complete allocation.
	 * Map only the requested range, coalescing contiguous PFNs.
	 */
	while (left) {
		unsigned long pfn = page_to_pfn(buffer->pages[first]);
		unsigned long nr = 1;

		while (nr < left &&
		       page_to_pfn(buffer->pages[first + nr]) == pfn + nr)
			nr++;

		ret = remap_pfn_range(vma, addr, pfn, nr << PAGE_SHIFT,
				      vma->vm_page_prot);
		if (ret)
			return ret;

		addr += nr << PAGE_SHIFT;
		first += nr;
		left -= nr;
	}
	return 0;
}

/* The 4.14 dma-buf core serializes vmap and counts nested users. */
static void *heap_vmap(struct dma_buf *dmabuf)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;
	void *vaddr;

	mutex_lock(&buffer->lock);
	vaddr = vmap(buffer->pages, buffer->pagecount, VM_MAP, PAGE_KERNEL);
	buffer->vaddr = vaddr;
	mutex_unlock(&buffer->lock);
	return vaddr;
}

static void heap_vunmap(struct dma_buf *dmabuf, void *vaddr)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	buffer->vaddr = NULL;
	vunmap(vaddr);
	mutex_unlock(&buffer->lock);
}

/* Legacy camera and display clients access a full buffer via kmap(0). */
static void *heap_kmap(struct dma_buf *dmabuf, unsigned long page)
{
	void *vaddr;

	if (page >= dmabuf->size >> PAGE_SHIFT)
		return NULL;
	vaddr = dma_buf_vmap(dmabuf);
	return vaddr ? vaddr + (page << PAGE_SHIFT) : NULL;
}

static void heap_kunmap(struct dma_buf *dmabuf, unsigned long page, void *vaddr)
{
	if (vaddr && page < dmabuf->size >> PAGE_SHIFT)
		dma_buf_vunmap(dmabuf, vaddr - (page << PAGE_SHIFT));
}

static void *heap_kmap_atomic(struct dma_buf *dmabuf, unsigned long page)
{
	struct heap_helper_buffer *buffer = dmabuf->priv;

	if (page >= buffer->pagecount)
		return NULL;
	return kmap_atomic(buffer->pages[page]);
}

static void heap_kunmap_atomic(struct dma_buf *dmabuf, unsigned long page,
			       void *vaddr)
{
	if (vaddr)
		kunmap_atomic(vaddr);
}

static int heap_get_flags(struct dma_buf *dmabuf, unsigned long *flags)
{
	/* MSM DRM uses this bit to decide whether to map at import time. */
	*flags = ION_FLAG_CACHED;
	return 0;
}

static void heap_release(struct dma_buf *dmabuf)
{
	heap_buffer_free(dmabuf->priv);
}

static const struct dma_buf_ops heap_buf_ops = {
	.map_dma_buf = heap_map,
	.unmap_dma_buf = heap_unmap,
	.detach = heap_detach,
	.begin_cpu_access = heap_begin_cpu_access,
	.end_cpu_access = heap_end_cpu_access,
	.begin_cpu_access_umapped = heap_begin_cpu_access,
	.end_cpu_access_umapped = heap_end_cpu_access,
	.begin_cpu_access_partial = heap_begin_partial,
	.end_cpu_access_partial = heap_end_partial,
	.mmap = heap_mmap,
	.map = heap_kmap,
	.unmap = heap_kunmap,
	.map_atomic = heap_kmap_atomic,
	.unmap_atomic = heap_kunmap_atomic,
	.vmap = heap_vmap,
	.vunmap = heap_vunmap,
	.get_flags = heap_get_flags,
	.release = heap_release,
};

struct heap_helper_buffer *heap_buffer_alloc(struct dma_heap *heap, size_t len)
{
	struct heap_helper_buffer *buffer;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return NULL;

	buffer->heap = heap;
	buffer->pagecount = len >> PAGE_SHIFT;
	buffer->pages = kvmalloc_array(buffer->pagecount,
				       sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages) {
		kfree(buffer);
		return NULL;
	}

	mutex_init(&buffer->lock);
	INIT_LIST_HEAD(&buffer->mappings);
	return buffer;
}

void heap_buffer_free(struct heap_helper_buffer *buffer)
{
	if (buffer->release_pages)
		buffer->release_pages(buffer);
	kvfree(buffer->pages);
	kfree(buffer);
}

struct dma_buf *heap_buffer_export(struct heap_helper_buffer *buffer,
				   u32 fd_flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct dma_buf *dmabuf;

	info.exp_name = dma_heap_get_name(buffer->heap);
	info.ops = &heap_buf_ops;
	info.size = (size_t)buffer->pagecount << PAGE_SHIFT;
	info.flags = fd_flags;
	info.priv = buffer;
	dmabuf = dma_buf_export(&info);
	if (IS_ERR(dmabuf))
		heap_buffer_free(buffer);
	return dmabuf;
}
