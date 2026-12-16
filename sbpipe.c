// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - a pipe-like character device developed from simplebuf.
 *
 * Two devices /dev/sbpipe0 and /dev/sbpipe1. Each one owns a ring buffer of
 * `capacity` bytes, a mutex and two wait queues. Devices share no state.
 *
 * Build variants (for the "the test suite must find real bugs" requirement):
 *   -DSBPIPE_NOLOCK      : the mutex is never taken (data races on head/count)
 *   -DSBPIPE_SLEEP_LOCKED: read()/write() sleep while still holding the mutex
 *                          that the waking side needs (deadlock)
 * The correct driver is built when neither macro is defined.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/sched/signal.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>

#define SBPIPE_NAME	"sbpipe"
#define SBPIPE_NDEV	2
#define SBPIPE_ATOMIC	64	/* writes of at most this many bytes are atomic */

#if defined(SBPIPE_NOLOCK)
#define SBPIPE_VARIANT "nolock (deliberately broken: no locking)"
#elif defined(SBPIPE_SLEEP_LOCKED)
#define SBPIPE_VARIANT "sleeplock (deliberately broken: sleeps holding the lock)"
#else
#define SBPIPE_VARIANT "correct"
#endif

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer size in bytes of each device (>= 64, default 4096)");

struct sbpipe_dev {
	struct mutex lock;		/* protects every field below */
	wait_queue_head_t readq;	/* readers wait here for data / EOF */
	wait_queue_head_t writeq;	/* writers wait here for free space */
	char *buf;			/* capacity bytes */
	size_t head;			/* index of the oldest byte, 0..capacity-1 */
	size_t count;			/* bytes stored, 0..capacity */
	unsigned int nwriters;		/* open files with FMODE_WRITE */
	struct cdev cdev;
	struct device *device;
};

static dev_t sbpipe_devt;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NDEV];

/*
 * Locking helpers. In the NOLOCK variant they do nothing, which turns every
 * read-modify-write of head/count into a data race (on purpose).
 */
#ifdef SBPIPE_NOLOCK
static inline int sb_lock_intr(struct sbpipe_dev *d) { return 0; }
static inline void sb_lock(struct sbpipe_dev *d) { }
static inline void sb_unlock(struct sbpipe_dev *d) { }
#else
static inline int sb_lock_intr(struct sbpipe_dev *d)
{
	return mutex_lock_interruptible(&d->lock);
}
static inline void sb_lock(struct sbpipe_dev *d) { mutex_lock(&d->lock); }
static inline void sb_unlock(struct sbpipe_dev *d) { mutex_unlock(&d->lock); }
#endif

/* Lock-free reads used only inside wait_event conditions. */
static inline size_t sb_count(struct sbpipe_dev *d) { return READ_ONCE(d->count); }
static inline unsigned int sb_writers(struct sbpipe_dev *d) { return READ_ONCE(d->nwriters); }

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *d = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	filp->private_data = d;
	if (filp->f_mode & FMODE_WRITE) {
		sb_lock(d);
		d->nwriters++;
		sb_unlock(d);
	}
	/* Sequential stream: no file position, lseek() fails with ESPIPE. */
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *d = filp->private_data;

	if (filp->f_mode & FMODE_WRITE) {
		bool last;

		sb_lock(d);
		last = --d->nwriters == 0;
		sb_unlock(d);
		if (last)	/* sleeping readers must now see EOF */
			wake_up_interruptible(&d->readq);
	}
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf, size_t len,
			   loff_t *ppos)
{
	struct sbpipe_dev *d = filp->private_data;
	size_t c, h, n, first;

	if (len == 0)
		return 0;

	if (sb_lock_intr(d))
		return -ERESTARTSYS;

	while (sb_count(d) == 0) {
		if (d->nwriters == 0) {		/* empty and no writer: EOF */
			sb_unlock(d);
			return 0;
		}
		if (filp->f_flags & O_NONBLOCK) {
			sb_unlock(d);
			return -EAGAIN;
		}
#ifdef SBPIPE_SLEEP_LOCKED
		/* BUG: sleeps holding d->lock, the writer can never take it. */
		if (wait_event_interruptible(d->readq,
				sb_count(d) > 0 || sb_writers(d) == 0)) {
			sb_unlock(d);
			return -ERESTARTSYS;
		}
#else
		sb_unlock(d);			/* never sleep holding the lock */
		if (wait_event_interruptible(d->readq,
				sb_count(d) > 0 || sb_writers(d) == 0))
			return -ERESTARTSYS;	/* woken by a signal */
		if (sb_lock_intr(d))
			return -ERESTARTSYS;
		/* loop: re-check the condition now that we hold the lock */
#endif
	}

	/*
	 * Work on local snapshots, so that even the NOLOCK variant never
	 * indexes outside buf (it only corrupts the data, not kernel memory).
	 */
	c = min_t(size_t, sb_count(d), capacity);
	h = READ_ONCE(d->head) % capacity;
	n = min(len, c);
	first = min(n, capacity - h);

	if (copy_to_user(ubuf, d->buf + h, first) ||
	    copy_to_user(ubuf + first, d->buf, n - first)) {
		sb_unlock(d);		/* head/count untouched: buffer unchanged */
		return -EFAULT;
	}
	WRITE_ONCE(d->head, (h + n) % capacity);
	WRITE_ONCE(d->count, c - n);
	sb_unlock(d);

	wake_up_interruptible(&d->writeq);
	return n;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = filp->private_data;
	/* a write of <= 64 bytes needs room for all of it, a larger one for 1 byte */
	size_t need = len <= SBPIPE_ATOMIC ? len : 1;
	size_t c, h, tail, n, first;

	if (len == 0)
		return 0;

	if (sb_lock_intr(d))
		return -ERESTARTSYS;

	while (capacity - sb_count(d) < need) {
		if (filp->f_flags & O_NONBLOCK) {
			sb_unlock(d);
			return -EAGAIN;
		}
#ifdef SBPIPE_SLEEP_LOCKED
		/* BUG: sleeps holding d->lock, the reader can never take it. */
		if (wait_event_interruptible(d->writeq,
				capacity - sb_count(d) >= need)) {
			sb_unlock(d);
			return -ERESTARTSYS;
		}
#else
		sb_unlock(d);
		if (wait_event_interruptible(d->writeq,
				capacity - sb_count(d) >= need))
			return -ERESTARTSYS;
		if (sb_lock_intr(d))
			return -ERESTARTSYS;
#endif
	}

	c = min_t(size_t, sb_count(d), capacity);
	h = READ_ONCE(d->head) % capacity;
	tail = (h + c) % capacity;
	n = min(len, capacity - c);
	first = min(n, capacity - tail);

	/*
	 * Copy into the free part of the ring. If the user pointer is bad we
	 * simply do not publish the bytes (count unchanged): the stored data
	 * stays exactly as before.
	 */
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    copy_from_user(d->buf, ubuf + first, n - first)) {
		sb_unlock(d);
		return -EFAULT;
	}
	WRITE_ONCE(d->count, c + n);
	sb_unlock(d);

	wake_up_interruptible(&d->readq);
	return n;
}

static __poll_t sbpipe_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct sbpipe_dev *d = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &d->readq, wait);
	poll_wait(filp, &d->writeq, wait);

	sb_lock(d);
	if (d->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (d->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if ((filp->f_mode & FMODE_READ) && d->count == 0 && d->nwriters == 0)
		mask |= EPOLLHUP;	/* like a pipe: no writer left */
	sb_unlock(d);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner	 = THIS_MODULE,	/* holds a module reference while a file is open */
	.open	 = sbpipe_open,
	.release = sbpipe_release,
	.read	 = sbpipe_read,
	.write	 = sbpipe_write,
	.poll	 = sbpipe_poll,
	/* no .llseek: stream_open() makes lseek() return -ESPIPE */
};

static void sbpipe_cleanup(int ndone)
{
	int i;

	for (i = 0; i < ndone; i++) {
		device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devt), i));
		cdev_del(&sbpipe_devs[i].cdev);
		kfree(sbpipe_devs[i].buf);
		sbpipe_devs[i].buf = NULL;
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NDEV);
}

static int __init sbpipe_init(void)
{
	int i, ret;

	if (capacity < SBPIPE_ATOMIC || capacity > (1U << 24)) {
		pr_err(SBPIPE_NAME ": capacity must be in [%d, %u]\n",
		       SBPIPE_ATOMIC, 1U << 24);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devt, 0, SBPIPE_NDEV, SBPIPE_NAME);
	if (ret)
		return ret;

	sbpipe_class = class_create(SBPIPE_NAME);
	if (IS_ERR(sbpipe_class)) {
		unregister_chrdev_region(sbpipe_devt, SBPIPE_NDEV);
		return PTR_ERR(sbpipe_class);
	}

	for (i = 0; i < SBPIPE_NDEV; i++) {
		struct sbpipe_dev *d = &sbpipe_devs[i];
		dev_t devt = MKDEV(MAJOR(sbpipe_devt), i);

		mutex_init(&d->lock);
		init_waitqueue_head(&d->readq);
		init_waitqueue_head(&d->writeq);
		d->head = 0;
		d->count = 0;
		d->nwriters = 0;
		d->buf = kmalloc(capacity, GFP_KERNEL);
		if (!d->buf) {
			ret = -ENOMEM;
			goto fail;
		}
		cdev_init(&d->cdev, &sbpipe_fops);
		d->cdev.owner = THIS_MODULE;
		ret = cdev_add(&d->cdev, devt, 1);
		if (ret) {
			kfree(d->buf);
			d->buf = NULL;
			goto fail;
		}
		d->device = device_create(sbpipe_class, NULL, devt, NULL,
					  SBPIPE_NAME "%d", i);
		if (IS_ERR(d->device)) {
			ret = PTR_ERR(d->device);
			cdev_del(&d->cdev);
			kfree(d->buf);
			d->buf = NULL;
			goto fail;
		}
	}

	pr_info(SBPIPE_NAME ": loaded, major %d, %d devices, capacity %u, variant %s\n",
		MAJOR(sbpipe_devt), SBPIPE_NDEV, capacity, SBPIPE_VARIANT);
	return 0;

fail:
	sbpipe_cleanup(i);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	sbpipe_cleanup(SBPIPE_NDEV);
	pr_info(SBPIPE_NAME ": unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("trong");
MODULE_DESCRIPTION("sbpipe: pipe-like character device with ring buffer");
