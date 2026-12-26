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
#include <linux/delay.h>

#include "dbmdx-interface.h"

/* One recorder, with a shared exclusive open across the two minors. */
static DEFINE_MUTEX(record_lock);
static struct dbmdx_private *dbmdx_p;
static struct cdev *record_cdev;
static struct file *record_file;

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

/*
 * read out of the kfifo as much as was requested or if requested more
 * as much as is in the FIFO
 */
static ssize_t dbmdx_record_read(struct file *file, char __user *buf,
				 size_t count_want, loff_t *f_pos)
{
	struct dbmdx_private *p = (struct dbmdx_private *)file->private_data;
	size_t not_copied;
	ssize_t to_copy = count_want;
	int avail;
	unsigned int copied;
	int ret;

	dev_dbg(p->dbmdx_dev, "%s: count_want:%zu f_pos:%lld\n",
			__func__, count_want, *f_pos);

	avail = kfifo_len(&p->detection_samples_kfifo);

	if (avail == 0)
		return 0;

	if (count_want > avail)
		to_copy = avail;

	ret = kfifo_to_user(&p->detection_samples_kfifo,
		buf, to_copy, &copied);
	if (ret)
		return -EIO;

	not_copied = count_want - copied;
	*f_pos = *f_pos + (count_want - not_copied);

	return count_want - not_copied;
}

/*
 * read out of the kfifo as much as was requested and block until all
 * data is available or a timeout occurs
 */
static ssize_t dbmdx_record_read_blocking(struct file *file, char __user *buf,
		size_t count_want, loff_t *f_pos)
{
	struct dbmdx_private *p = (struct dbmdx_private *)file->private_data;

	size_t not_copied;
	ssize_t to_copy = count_want;
	int avail;
	unsigned int copied, total_copied = 0;
	int ret;
	unsigned long timeout = jiffies + msecs_to_jiffies(50);

	dev_dbg(p->dbmdx_dev, "%s: count_want:%zu f_pos:%lld\n",
			__func__, count_want, *f_pos);

	avail = kfifo_len(&p->detection_samples_kfifo);

	while ((total_copied < count_want) &&
			time_before(jiffies, timeout) && avail) {
		to_copy = avail;
		if (count_want - total_copied < avail)
			to_copy = count_want - total_copied;

		ret = kfifo_to_user(&p->detection_samples_kfifo,
			buf + total_copied, to_copy, &copied);
		if (ret)
			return -EIO;

		total_copied += copied;

		avail = kfifo_len(&p->detection_samples_kfifo);
		if (avail == 0) {
			if (p->va_flags.buffering)
				usleep_range(19000, 20000);
			else
				break;
		}
	}

	if (avail && (total_copied < count_want))
		dev_err(p->dev, "dbmdx: timeout during reading\n");

	not_copied = count_want - total_copied;
	*f_pos = *f_pos + (count_want - not_copied);

	return count_want - not_copied;
}

/* Drain any active FIFO access before the driver can free its buffers. */
static ssize_t dbmdx_cdev_read(struct file *file, char __user *buf,
			       size_t count, loff_t *pos)
{
	ssize_t ret;

	mutex_lock(&record_lock);
	if (record_file != file)
		ret = -ENODEV;
	else if (iminor(file_inode(file)))
		ret = dbmdx_record_read_blocking(file, buf, count, pos);
	else
		ret = dbmdx_record_read(file, buf, count, pos);
	mutex_unlock(&record_lock);
	return ret;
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
