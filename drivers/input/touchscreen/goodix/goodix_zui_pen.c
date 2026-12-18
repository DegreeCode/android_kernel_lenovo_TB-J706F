// SPDX-License-Identifier: GPL-2.0-only
/* TB-J706F ZUI stylus snapshots. The device is local to the PRC profile. */
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "goodix_ts_core.h"

#define ZUI_PEN_SAMPLES 16

struct zui_pen_sample {
	u8 sequence;
	u8 reserved[7];
	u8 status;
	u8 tool;
	s8 tilt_x;
	s8 tilt_y;
	u8 padding[4];
	__aligned_u64 x;
	__aligned_u64 y;
	__aligned_u64 pressure;
};

struct zui_pen_frame {
	u8 count;
	u8 padding[7];
	struct zui_pen_sample samples[ZUI_PEN_SAMPLES];
};

#define ZUI_PEN_GET_FRAME _IOR('P', 0, struct zui_pen_frame)

static DEFINE_SPINLOCK(pen_lock);
static struct zui_pen_frame history;
static unsigned int readers;
static u8 next_sample;
static u8 sequence;

static int penraw_open(struct inode *inode, struct file *file)
{
	unsigned long flags;
	int ret;

	if (!(file->f_mode & FMODE_READ))
		return -EACCES;
	ret = nonseekable_open(inode, file);
	if (ret)
		return ret;
	spin_lock_irqsave(&pen_lock, flags);
	WRITE_ONCE(readers, readers + 1);
	spin_unlock_irqrestore(&pen_lock, flags);
	return 0;
}

static int penraw_release(struct inode *inode, struct file *file)
{
	unsigned long flags;

	spin_lock_irqsave(&pen_lock, flags);
	WRITE_ONCE(readers, readers - 1);
	if (!readers) {
		memset(&history, 0, sizeof(history));
		next_sample = 0;
		sequence = 0;
	}
	spin_unlock_irqrestore(&pen_lock, flags);
	return 0;
}

void goodix_zui_pen_report(const struct goodix_pen_coords *coords)
{
	struct zui_pen_sample *sample;
	unsigned long flags;

	/* Last close can still race this hint. Recheck under pen_lock. */
	if (IS_ENABLED(CONFIG_TB_J706F_OPTIMIZED) && !READ_ONCE(readers))
		return;

	spin_lock_irqsave(&pen_lock, flags);
	if (!readers)
		goto out;

	sample = &history.samples[next_sample];
	sample->sequence = sequence++;
	sample->status = coords->status;
	sample->tool = coords->tool_type;
	sample->tilt_x = coords->tilt_x;
	sample->tilt_y = coords->tilt_y;
	sample->x = coords->x;
	sample->y = coords->y;
	sample->pressure = coords->p;
	next_sample = (next_sample + 1) % ZUI_PEN_SAMPLES;
	if (history.count < ZUI_PEN_SAMPLES)
		history.count++;
out:
	spin_unlock_irqrestore(&pen_lock, flags);
}

static long penraw_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct zui_pen_frame frame = { 0 };
	unsigned long flags;
	unsigned int first;

	if (cmd != ZUI_PEN_GET_FRAME)
		return -ENOTTY;

	spin_lock_irqsave(&pen_lock, flags);
	if (history.count < ZUI_PEN_SAMPLES || !next_sample) {
		frame = history;
	} else {
		/* After wrap the oldest sample is at the next write index. */
		first = ZUI_PEN_SAMPLES - next_sample;
		frame.count = history.count;
		memcpy(frame.samples, &history.samples[next_sample],
		       first * sizeof(frame.samples[0]));
		memcpy(&frame.samples[first], history.samples,
		       next_sample * sizeof(frame.samples[0]));
	}
	spin_unlock_irqrestore(&pen_lock, flags);

	if (copy_to_user((void __user *)arg, &frame, sizeof(frame)))
		return -EFAULT;
	return 0;
}

#ifdef CONFIG_COMPAT
static long penraw_compat_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	return penraw_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations penraw_fops = {
	.owner = THIS_MODULE,
	.open = penraw_open,
	.release = penraw_release,
	.unlocked_ioctl = penraw_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = penraw_compat_ioctl,
#endif
	.llseek = no_llseek,
};

static struct miscdevice penraw = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "goodix_penraw",
	.fops = &penraw_fops,
	.mode = 0400,
};

static void penraw_remove(void *data)
{
	misc_deregister(data);
}

int goodix_zui_pen_register(struct device *dev)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct zui_pen_sample) != 40);
	BUILD_BUG_ON(sizeof(struct zui_pen_frame) != 648);
	ret = misc_register(&penraw);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, penraw_remove, &penraw);
}
