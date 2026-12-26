/*
 * DSPG DBMDX codec driver character device interface
 *
 * Copyright (C) 2014 DSP Group
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/delay.h>

#include "dbmdx-interface.h"

/* One recorder, with a shared exclusive open across the two minors. */
static DEFINE_MUTEX(record_lock);
static struct dbmdx_private *dbmdx_p;
static struct cdev *record_cdev;
static struct file *record_file;

/*
 * One producer and one reader may run in parallel. A reset or resize
 * changes both indices and must exclude the reader as well. Writers hold
 * p_lock, so they cannot take record_lock (release waits for sv_work).
 */
static DEFINE_MUTEX(fifo_lock);
static unsigned long fifo_generation;

void dbmdx_reset_detection_fifo(struct dbmdx_private *p, unsigned int size)
{
	mutex_lock(&fifo_lock);
	if (size) {
		p->detection_samples_kfifo_buf_size = size;
		kfifo_init(&p->detection_samples_kfifo,
			   p->detection_samples_kfifo_buf, size);
	} else {
		kfifo_reset(&p->detection_samples_kfifo);
	}
	fifo_generation++;
	mutex_unlock(&fifo_lock);
}

static int dbmdx_record_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	mutex_lock(&record_lock);
	if (!dbmdx_p || inode->i_cdev != record_cdev)
		ret = -ENODEV;
	else if (record_file)
		ret = -EBUSY;
	else {
		record_file = file;
		file->private_data = dbmdx_p;
	}
	mutex_unlock(&record_lock);

	return ret;
}

static int dbmdx_record_release(struct inode *inode, struct file *file)
{
	struct dbmdx_private *p;

	mutex_lock(&record_lock);
	if (record_file == file) {
		p = dbmdx_p;
		p->lock(p);
		p->va_flags.buffering = 0;
		p->unlock(p);

		flush_work(&p->sv_work);
		record_file = NULL;
		file->private_data = NULL;
	}
	mutex_unlock(&record_lock);

	return 0;
}

/* Minor 0 takes a snapshot. Minor 1 can wait for more buffered samples. */
static ssize_t dbmdx_cdev_read(struct file *file, char __user *buf,
			       size_t count, loff_t *pos)
{
	bool blocking = iminor(file_inode(file)) &&
			!(file->f_flags & O_NONBLOCK);
	ktime_t deadline = blocking ? ktime_add_ms(ktime_get(), 50) : 0;
	unsigned long generation = 0;
	ssize_t total = 0;
	int ret = 0;

	mutex_lock(&record_lock);
	for (;;) {
		struct dbmdx_private *p;
		struct kfifo *fifo;
		unsigned int copied;
		bool buffering, empty;
		s64 remaining;

		if (record_file != file) {
			ret = -ENODEV;
			break;
		}
		if (!count)
			break;

		p = file->private_data;
		fifo = &p->detection_samples_kfifo;
		mutex_lock(&fifo_lock);
		/* Keep separate detections in separate reads. */
		if (total && generation != fifo_generation) {
			mutex_unlock(&fifo_lock);
			break;
		}
		generation = fifo_generation;
		if (!kfifo_is_empty(fifo)) {
			ret = kfifo_to_user(fifo, buf + total,
					    count - total, &copied);
			total += copied;
		}
		buffering = READ_ONCE(p->va_flags.buffering);
		empty = kfifo_is_empty(fifo);
		mutex_unlock(&fifo_lock);
		if (ret) {
			ret = -EIO;
			break;
		}
		if (!blocking || total == count || (!buffering && empty))
			break;

		remaining = ktime_us_delta(deadline, ktime_get());
		if (remaining <= 0)
			break;
		if (!empty)
			continue;

		/*
		 * Removal can invalidate the file while we wait. Recheck
		 * record_file before touching the device or FIFO again.
		 */
		mutex_unlock(&record_lock);
		usleep_range(min_t(s64, remaining, 19000),
			     min_t(s64, remaining, 20000));
		mutex_lock(&record_lock);
	}
	mutex_unlock(&record_lock);

	if (total)
		*pos += total;
	return total ?: ret;
}

static const struct file_operations dbmdx_cdev_fops = {
	.owner   = THIS_MODULE,
	.open    = dbmdx_record_open,
	.release = dbmdx_record_release,
	.read    = dbmdx_cdev_read,
};

int dbmdx_register_cdev(struct dbmdx_private *p)
{
	struct cdev *cdev;
	int ret;

	mutex_lock(&record_lock);
	if (dbmdx_p) {
		ret = -EBUSY;
		goto out;
	}

	ret = alloc_chrdev_region(&p->record_chrdev, 0, 2, "dbmdx");
	if (ret)
		goto out;

	/* An inode may retain this cdev after the platform has gone away. */
	cdev = cdev_alloc();
	if (!cdev) {
		ret = -ENOMEM;
		goto free_region;
	}
	cdev->owner = THIS_MODULE;
	cdev->ops = &dbmdx_cdev_fops;
	ret = cdev_add(cdev, p->record_chrdev, 2);
	if (ret) {
		kobject_put(&cdev->kobj);
		goto free_region;
	}

	p->record_dev = device_create(p->ns_class, &platform_bus,
				      p->record_chrdev, p, "dbmdx-0");
	if (IS_ERR(p->record_dev)) {
		ret = PTR_ERR(p->record_dev);
		goto del_cdev;
	}

	p->record_dev_block = device_create(p->ns_class, &platform_bus,
					    p->record_chrdev + 1, p, "dbmdx-1");
	if (IS_ERR(p->record_dev_block)) {
		ret = PTR_ERR(p->record_dev_block);
		device_unregister(p->record_dev);
		goto del_cdev;
	}

	record_cdev = cdev;
	dbmdx_p = p;
	goto out;

del_cdev:
	p->record_dev = NULL;
	p->record_dev_block = NULL;
	cdev_del(cdev);
free_region:
	unregister_chrdev_region(p->record_chrdev, 2);
out:
	mutex_unlock(&record_lock);
	return ret;
}
EXPORT_SYMBOL(dbmdx_register_cdev);

void dbmdx_deregister_cdev(struct dbmdx_private *p)
{
	mutex_lock(&record_lock);
	if (dbmdx_p != p)
		goto out;

	/* Invalidate old descriptors even if a later probe reuses p. */
	dbmdx_p = NULL;
	if (record_file) {
		record_file->private_data = NULL;
		record_file = NULL;
	}
	device_unregister(p->record_dev_block);
	device_unregister(p->record_dev);
	p->record_dev_block = NULL;
	p->record_dev = NULL;
	cdev_del(record_cdev);
	record_cdev = NULL;
	unregister_chrdev_region(p->record_chrdev, 2);
out:
	mutex_unlock(&record_lock);
}
EXPORT_SYMBOL(dbmdx_deregister_cdev);
