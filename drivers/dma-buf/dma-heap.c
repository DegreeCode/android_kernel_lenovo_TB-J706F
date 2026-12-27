// SPDX-License-Identifier: GPL-2.0
/*
 * Framework for userspace DMA-BUF allocations
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/idr.h>
#include <linux/err.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/dma-heap.h>

#define DEVNAME "dma_heap"
#define NUM_HEAP_MINORS 128

struct dma_heap {
	const char *name;
	const struct dma_heap_ops *ops;
	void *priv;
};

static DEFINE_IDR(dma_heap_minors);
static DEFINE_MUTEX(heap_list_lock);
static struct cdev dma_heap_cdev;
static dev_t dma_heap_devt;
static struct class *dma_heap_class;

static int dma_heap_open(struct inode *inode, struct file *file)
{
	struct dma_heap *heap;

	/* This tree supports built-in heaps only. Never remove a live heap. */
	mutex_lock(&heap_list_lock);
	heap = idr_find(&dma_heap_minors, iminor(inode));
	mutex_unlock(&heap_list_lock);
	if (!heap)
		return -ENODEV;

	file->private_data = heap;
	return nonseekable_open(inode, file);
}

static long dma_heap_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	struct dma_heap *heap = file->private_data;
	struct dma_heap_allocation_data data = { };
	void __user *user = (void __user *)arg;
	size_t size = min_t(size_t, _IOC_SIZE(cmd), sizeof(data));
	struct dma_buf *dmabuf;
	size_t len;
	int fd;

	if (_IOC_TYPE(cmd) != DMA_HEAP_IOC_MAGIC ||
	    _IOC_NR(cmd) != _IOC_NR(DMA_HEAP_IOCTL_ALLOC) ||
	    _IOC_DIR(cmd) != _IOC_DIR(DMA_HEAP_IOCTL_ALLOC))
		return -ENOTTY;

	/* Accept the old prefix and ignore extensions after heap_flags. */
	if (size < offsetof(struct dma_heap_allocation_data, heap_flags))
		return -EINVAL;
	if (copy_from_user(&data, user, size))
		return -EFAULT;
	if (data.fd || (data.heap_flags & ~DMA_HEAP_VALID_HEAP_FLAGS) ||
	    (data.fd_flags & ~DMA_HEAP_VALID_FD_FLAGS) ||
	    (data.fd_flags & O_ACCMODE) == O_ACCMODE)
		return -EINVAL;

	/* The 4.14 vmap cache maintenance API takes a signed byte count. */
	if (!data.len || data.len > (INT_MAX & PAGE_MASK))
		return -EINVAL;
	len = PAGE_ALIGN((size_t)data.len);

	/* Do not publish an fd until the result has reached the caller. */
	fd = get_unused_fd_flags(data.fd_flags);
	if (fd < 0)
		return fd;
	dmabuf = heap->ops->allocate(heap, len, data.fd_flags, data.heap_flags);
	if (IS_ERR(dmabuf)) {
		put_unused_fd(fd);
		return PTR_ERR(dmabuf);
	}

	data.fd = fd;
	if (copy_to_user(user, &data, size)) {
		dma_buf_put(dmabuf);
		put_unused_fd(fd);
		return -EFAULT;
	}
	fd_install(fd, dmabuf->file);
	return 0;
}

static const struct file_operations dma_heap_fops = {
	.owner		= THIS_MODULE,
	.open		= dma_heap_open,
	.unlocked_ioctl	= dma_heap_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= dma_heap_ioctl,
#endif
	.llseek		= no_llseek,
};

void *dma_heap_get_drvdata(struct dma_heap *heap)
{
	return heap->priv;
}

const char *dma_heap_get_name(struct dma_heap *heap)
{
	return heap->name;
}

struct dma_heap *dma_heap_add(const struct dma_heap_export_info *info)
{
	struct dma_heap *heap, *other;
	struct device *dev;
	int minor, ret;

	if (!dma_heap_class)
		return ERR_PTR(-ENODEV);
	if (!info || !info->name || !*info->name ||
	    strnlen(info->name, NAME_MAX + 1) > NAME_MAX ||
	    strnchr(info->name, NAME_MAX, '/') ||
	    !info->ops || !info->ops->allocate)
		return ERR_PTR(-EINVAL);

	heap = kzalloc(sizeof(*heap), GFP_KERNEL);
	if (!heap)
		return ERR_PTR(-ENOMEM);
	heap->name = info->name;
	heap->ops = info->ops;
	heap->priv = info->priv;

	/* Protect both construction and lookup through the shared cdev. */
	mutex_lock(&heap_list_lock);
	idr_for_each_entry(&dma_heap_minors, other, minor) {
		if (!strcmp(other->name, heap->name)) {
			ret = -EEXIST;
			goto err_unlock;
		}
	}

	minor = idr_alloc(&dma_heap_minors, heap, 0, NUM_HEAP_MINORS,
			  GFP_KERNEL);
	if (minor < 0) {
		ret = minor;
		goto err_unlock;
	}

	dev = device_create(dma_heap_class, NULL, dma_heap_devt + minor,
			    NULL, "%s", heap->name);
	if (IS_ERR(dev)) {
		idr_remove(&dma_heap_minors, minor);
		ret = PTR_ERR(dev);
		goto err_unlock;
	}

	mutex_unlock(&heap_list_lock);
	return heap;

err_unlock:
	mutex_unlock(&heap_list_lock);
	kfree(heap);
	return ERR_PTR(ret);
}

static char *dma_heap_devnode(struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "dma_heap/%s", dev_name(dev));
}

static int __init dma_heap_init(void)
{
	struct class *class;
	int ret;

	ret = alloc_chrdev_region(&dma_heap_devt, 0, NUM_HEAP_MINORS, DEVNAME);
	if (ret)
		return ret;

	class = class_create(THIS_MODULE, DEVNAME);
	if (IS_ERR(class)) {
		ret = PTR_ERR(class);
		goto err_region;
	}
	class->devnode = dma_heap_devnode;

	cdev_init(&dma_heap_cdev, &dma_heap_fops);
	ret = cdev_add(&dma_heap_cdev, dma_heap_devt, NUM_HEAP_MINORS);
	if (ret) {
		class_destroy(class);
		goto err_region;
	}
	dma_heap_class = class;
	return 0;

err_region:
	unregister_chrdev_region(dma_heap_devt, NUM_HEAP_MINORS);
	return ret;
}
subsys_initcall(dma_heap_init);
