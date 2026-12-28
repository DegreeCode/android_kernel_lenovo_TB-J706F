// SPDX-License-Identifier: GPL-2.0
/*
 * Android FUSE passthrough V2, adapted from ACK android12-5.4.
 * The daemon chooses a backing file separately for each OPEN or CREATE.
 */
#include "fuse_i.h"
#include "../internal.h"

#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs_stack.h>
#include <linux/fsnotify.h>
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/workqueue.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/uio.h>

#define FUSE_PASSTHROUGH_IOCB_MASK \
	(IOCB_APPEND | IOCB_DSYNC | IOCB_SYNC | IOCB_HIPRI | IOCB_NOWAIT)

struct fuse_passthrough {
	struct file *file;
	const struct cred *cred;
};

struct fuse_aio_req {
	struct work_struct work;
	long result, result2;
	struct kiocb iocb;
	struct kiocb *iocb_fuse;
	bool write;
};

void fuse_passthrough_release(struct fuse_passthrough *pt)
{
	if (!pt)
		return;
	fput(pt->file);
	put_cred(pt->cred);
	kfree(pt);
}

/* The final connection reference owns all unclaimed registrations. */
void fuse_passthrough_destroy(struct fuse_conn *fc)
{
	struct fuse_passthrough *pt;
	int id;

	idr_for_each_entry(&fc->passthrough_files, pt, id)
		fuse_passthrough_release(pt);
	idr_destroy(&fc->passthrough_files);
}

int fuse_passthrough_open(struct fuse_conn *fc, u32 fd)
{
	struct fuse_passthrough *pt;
	struct super_block *sb;
	struct file *file;
	int id, limit;

	/* Pairs with fuse_set_initialized() after the INIT reply. */
	if (!smp_load_acquire(&fc->initialized) || !fc->passthrough)
		return -EPERM;

	file = fget(fd);
	if (!file)
		return -EBADF;

	/* Only accept regular storage files. Never stack on another FUSE
	 * connection or delegate to a device or a synthetic file.
	 */
	sb = file_inode(file)->i_sb;
	if (!S_ISREG(file_inode(file)->i_mode) || !sb->s_bdev ||
	    sb->s_magic == FUSE_SUPER_MAGIC ||
	    sb->s_stack_depth >= FILESYSTEM_MAX_STACK_DEPTH ||
	    !file->f_op->read_iter || !file->f_op->write_iter) {
		fput(file);
		return -EINVAL;
	}

	pt = kmalloc(sizeof(*pt), GFP_KERNEL_ACCOUNT);
	if (!pt) {
		fput(file);
		return -ENOMEM;
	}
	pt->file = file;
	pt->cred = get_current_cred();

	/* Bound outstanding file references even if the daemon drops replies. */
	limit = min_t(unsigned long, rlimit(RLIMIT_NOFILE), INT_MAX - 1);
	idr_preload(GFP_KERNEL);
	spin_lock(&fc->lock);
	if (fc->connected)
		id = idr_alloc_cyclic(&fc->passthrough_files, pt, 1, limit + 1,
				      GFP_NOWAIT);
	else
		id = -ENOTCONN;
	spin_unlock(&fc->lock);
	idr_preload_end();
	if (id < 0)
		fuse_passthrough_release(pt);
	return id;
}

void fuse_passthrough_setup(struct fuse_file *ff, u32 id, int flags)
{
	struct fuse_conn *fc = ff->fc;
	struct fuse_passthrough *pt;
	fmode_t access = OPEN_FMODE(flags) & (FMODE_READ | FMODE_WRITE);

	if (!fc->passthrough || !id || id > INT_MAX)
		return;

	spin_lock(&fc->lock);
	pt = idr_remove(&fc->passthrough_files, id);
	spin_unlock(&fc->lock);
	if (!pt)
		return;

	/* Direct and stream replies require the daemon's own I/O semantics. */
	if ((ff->open_flags & (FOPEN_DIRECT_IO | FOPEN_STREAM)) ||
	    (pt->file->f_mode & access) != access) {
		fuse_passthrough_release(pt);
		return;
	}
	ff->passthrough = pt;
}

static void fuse_passthrough_written(struct inode *inode, struct inode *lower,
				     loff_t end, ssize_t count)
{
	struct fuse_conn *fc = get_fuse_conn(inode);

	invalidate_mapping_pages(inode->i_mapping, (end - count) >> PAGE_SHIFT,
				 (end - 1) >> PAGE_SHIFT);
	spin_lock(&fc->lock);
	get_fuse_inode(inode)->attr_version = ++fc->attr_version;
	fsstack_copy_attr_times(inode, lower);
	i_size_write(inode, i_size_read(lower));
	fuse_invalidate_attr(inode);
	spin_unlock(&fc->lock);
}

static inline void fuse_passthrough_kiocb_init(struct kiocb *io,
					       struct kiocb *iocb,
					       struct file *lower)
{
	init_sync_kiocb(io, lower);
	io->ki_pos = iocb->ki_pos;
	io->ki_flags |= iocb->ki_flags & FUSE_PASSTHROUGH_IOCB_MASK;
	io->ki_hint = iocb->ki_hint;
}

static void fuse_aio_cleanup_handler(struct fuse_aio_req *aio_req, ssize_t res)
{
	struct kiocb *io = &aio_req->iocb;
	struct kiocb *iocb_fuse = aio_req->iocb_fuse;
	struct file *lower = io->ki_filp;
	struct inode *inode = file_inode(lower);

	if (aio_req->write) {
		__sb_writers_acquired(file_inode(lower)->i_sb, SB_FREEZE_WRITE);
		file_end_write(lower);
	}

	iocb_fuse->ki_pos = io->ki_pos;
	if (aio_req->write) {
		if (res > 0) {
			fsnotify_modify(lower);
			fuse_passthrough_written(file_inode(iocb_fuse->ki_filp),
						 inode, io->ki_pos, res);
		}
	} else if (res >= 0) {
		fsnotify_access(lower);
		fuse_invalidate_atime(file_inode(iocb_fuse->ki_filp));
	}
}

static void fuse_aio_finish(struct work_struct *work)
{
	struct fuse_aio_req *req = container_of(work, struct fuse_aio_req, work);
	struct kiocb *upper = req->iocb_fuse;

	fuse_aio_cleanup_handler(req, req->result);
	upper->ki_complete(upper, req->result, req->result2);
	kfree(req);
}

static void fuse_aio_rw_complete(struct kiocb *io, long res, long res2)
{
	struct fuse_aio_req *req = container_of(io, struct fuse_aio_req, iocb);

	/* Lower DIO may complete in IRQ context. Invalidation can sleep. */
	req->result = res;
	req->result2 = res2;
	queue_work(system_unbound_wq, &req->work);
}

static bool fuse_passthrough_start_write(struct file *file, bool nowait)
{
	if (nowait)
		return file_start_write_trylock(file);
	file_start_write(file);
	return true;
}

/*
 * FUSE files with a passthrough backing file may accept RWF_NOWAIT when the
 * lower file advertises support.  Lower filesystems enforce the non-blocking
 * semantics using IOCB_NOWAIT.
 */
void fuse_passthrough_file_setup(struct fuse_file *ff, struct file *file)
{
	if (ff->passthrough && (ff->passthrough->file->f_mode & FMODE_NOWAIT))
		file->f_mode |= FMODE_NOWAIT;
}

ssize_t fuse_passthrough_rw(struct kiocb *iocb, struct iov_iter *iter)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct fuse_passthrough *pt = fuse_file_passthrough(file);
	struct file *lower = pt->file;
	struct inode *lower_inode = file_inode(lower);
	const struct cred *old;
	bool write = iov_iter_rw(iter) == WRITE;
	bool sync = is_sync_kiocb(iocb);
	bool nowait = iocb->ki_flags & IOCB_NOWAIT;
	ssize_t ret;

	if (!READ_ONCE(get_fuse_conn(inode)->connected))
		return -ENOTCONN;
	if (!iov_iter_count(iter))
		return 0;

	/*
	 * Keep the FUSE file (and thus fuse_file, its passthrough state and the
	 * lower file) alive until submission finishes even if the lower file
	 * completes an async request inline on another CPU.
	 */
	get_file(file);

	if (write) {
		if (nowait) {
			if (!inode_trylock(inode)) {
				fput(file);
				return -EAGAIN;
			}
		} else {
			inode_lock(inode);
		}
		ret = file_remove_privs(file);
		if (ret)
			goto out_unlock;
	}

	old = override_creds(pt->cred);
	if (sync) {
		struct kiocb io;

		/*
		 * MediaProvider strips O_APPEND from the lower fd. Linux 4.14 has
		 * no RWF_APPEND, so pass IOCB_APPEND to the backing filesystem for
		 * atomic append under its own inode lock.
		 */
		fuse_passthrough_kiocb_init(&io, iocb, lower);
		ret = rw_verify_area(iov_iter_rw(iter), lower, &io.ki_pos,
				     iov_iter_count(iter));
		if (ret)
			goto out_creds;

		if (write) {
			if (!fuse_passthrough_start_write(lower, nowait)) {
				ret = -EAGAIN;
				goto out_creds;
			}
			ret = call_write_iter(lower, &io, iter);
			file_end_write(lower);
			if (ret > 0)
				fsnotify_modify(lower);
		} else {
			ret = call_read_iter(lower, &io, iter);
			if (ret >= 0)
				fsnotify_access(lower);
		}
		if (ret >= 0) {
			iocb->ki_pos = io.ki_pos;
			if (write && ret)
				fuse_passthrough_written(inode, lower_inode,
							 io.ki_pos, ret);
			else if (!write)
				fuse_invalidate_atime(inode);
		}
	} else {
		struct fuse_aio_req *aio_req;

		aio_req = kmalloc(sizeof(*aio_req), nowait ? GFP_NOWAIT : GFP_KERNEL);
		if (!aio_req) {
			ret = nowait ? -EAGAIN : -ENOMEM;
			goto out_creds;
		}
		INIT_WORK(&aio_req->work, fuse_aio_finish);
		aio_req->iocb_fuse = iocb;
		aio_req->write = write;
		fuse_passthrough_kiocb_init(&aio_req->iocb, iocb, lower);
		aio_req->iocb.ki_complete = fuse_aio_rw_complete;

		ret = rw_verify_area(iov_iter_rw(iter), lower,
				     &aio_req->iocb.ki_pos, iov_iter_count(iter));
		if (ret) {
			kfree(aio_req);
			goto out_creds;
		}

		if (write) {
			if (!fuse_passthrough_start_write(lower, nowait)) {
				kfree(aio_req);
				ret = -EAGAIN;
				goto out_creds;
			}
			/*
			 * Completion may happen asynchronously; release the lockdep
			 * annotation here and reacquire it before file_end_write() in
			 * fuse_aio_cleanup_handler().
			 */
			__sb_writers_release(lower_inode->i_sb, SB_FREEZE_WRITE);
			ret = call_write_iter(lower, &aio_req->iocb, iter);
		} else {
			ret = call_read_iter(lower, &aio_req->iocb, iter);
		}

		/*
		 * -EIOCBQUEUED transfers ownership of aio_req to the lower
		 * completion callback, which may already have run inline.  Any
		 * other result completed synchronously and must be cleaned up here;
		 * the AIO caller completes the original iocb with the return value.
		 */
		if (ret != -EIOCBQUEUED) {
			fuse_aio_cleanup_handler(aio_req, ret);
			kfree(aio_req);
		}
	}
out_creds:
	revert_creds(old);
out_unlock:
	if (write)
		inode_unlock(inode);
	fput(file);
	return ret;
}

int fuse_passthrough_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct fuse_passthrough *pt = fuse_file_passthrough(file);
	struct file *lower = pt->file;
	struct inode *inode = file_inode(lower);
	const struct cred *old;
	unsigned long prot = 0;
	unsigned long flags;
	int err;

	if (!READ_ONCE(get_fuse_conn(file_inode(file))->connected))
		return -ENOTCONN;
	if (vma->vm_file != file || !(lower->f_mode & FMODE_READ))
		return -EACCES;
	if (!lower->f_op->mmap)
		return -ENODEV;
	if (path_noexec(&lower->f_path)) {
		if (vma->vm_flags & VM_EXEC)
			return -EPERM;
		vma->vm_flags &= ~VM_MAYEXEC;
	}
	if (vma->vm_flags & VM_MAYSHARE) {
		if ((vma->vm_flags & VM_MAYWRITE) &&
		    (!(lower->f_mode & FMODE_WRITE) || IS_APPEND(inode)))
			return -EACCES;
		if ((vma->vm_flags & VM_WRITE) && IS_SWAPFILE(inode))
			return -ETXTBSY;
		if (locks_verify_locked(lower))
			return -EAGAIN;
	}

	if (vma->vm_flags & VM_READ)
		prot |= PROT_READ;
	if (vma->vm_flags & VM_WRITE)
		prot |= PROT_WRITE;
	if (vma->vm_flags & VM_EXEC)
		prot |= PROT_EXEC;
	flags = vma->vm_flags & VM_MAYSHARE ? MAP_SHARED : MAP_PRIVATE;

	old = override_creds(pt->cred);
	err = security_mmap_file(lower, prot, flags);
	if (!err) {
		vma->vm_file = get_file(lower);
		err = call_mmap(lower, vma);
		if (err) {
			vma->vm_file = file;
			fput(lower);
		}
	}
	revert_creds(old);
	if (!err) {
		fuse_invalidate_atime(file_inode(file));
		fput(file);
	}
	return err;
}
