// SPDX-License-Identifier: GPL-2.0-only
/*
 * CXL Hotness Monitoring Unit: a client that reports hot units to DAMON.
 *
 * While the "damon_report" attribute of an instance is 1, the client holds
 * the instance, reads its hotlist and submits DAMON reports of type
 * DAMON_REPORT_TYPE_HW_HOT for the host physical address ranges of the hot
 * units, with their counts. Nothing here knows of a DAMON context, scheme
 * or page, and DAMON calls nothing here: what is done with the reports is
 * set up in DAMON.
 */
#include <linux/damon.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include <cxl/hmu.h>

/* Reads one run of the work makes before it lets other work run */
#define CXL_HMU_DAMON_READS		64
/* Ranges gathered before they are merged and reported */
#define CXL_HMU_DAMON_RANGES		256
/* The slice of a second max_ranges_per_sec is spread over */
#define CXL_HMU_DAMON_SLICE		(HZ / 10 ?: 1)
/* How long after a read that failed the next one is tried */
#define CXL_HMU_DAMON_RETRY		(HZ / 100 ?: 1)
/* The same, when cxl_mem is not bound to the memory device */
#define CXL_HMU_DAMON_RETRY_NODEV	(10 * HZ)

/* Not 0: an instance that is read at once again is read without a pause */
static int cxl_hmu_damon_set_poll_ms(const char *val,
				     const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, 1, UINT_MAX);
}

static const struct kernel_param_ops cxl_hmu_damon_poll_ms_ops = {
	.set = cxl_hmu_damon_set_poll_ms,
	.get = param_get_uint,
};

static unsigned int poll_ms = 100;
module_param_cb(poll_ms, &cxl_hmu_damon_poll_ms_ops, &poll_ms, 0644);
MODULE_PARM_DESC(poll_ms, "milliseconds after which an instance is read if it did not interrupt before (default 100, at least 1)");

static unsigned int max_ranges_per_sec;
module_param(max_ranges_per_sec, uint, 0644);
MODULE_PARM_DESC(max_ranges_per_sec, "host physical address ranges an instance is read for per second, 0 for no limit (default 0)");

/**
 * struct cxl_hmu_damon_range - a range of a hot unit, or a run of them
 * @ar: the range, in DAMON's form
 * @count: the hotness count of the unit, the highest of a run. Not 0
 */
struct cxl_hmu_damon_range {
	struct damon_addr_range ar;
	u32 count;
};

/**
 * struct cxl_hmu_damon - an instance as a producer of DAMON reports
 * @inst: the instance
 * @lock: serializes the writers of "damon_report" and the removal
 * @on: the instance is held and read. Read and written under @lock only:
 *	the work does not look at it
 * @work: reads the hotlist and submits the reports. The only reader, so
 *	the reads of the instance need no lock
 * @room: ranges that may still be read now, under max_ranges_per_sec;
 *	negative after a read that handed over more
 * @room_stamp: when @room was last added to
 * @per_entry: ranges the entries of the last read had on average, rounded
 *	up. All three are the work's, and set when it is disabled
 * @nr_ranges: how many of @ranges are gathered and not yet reported
 * @ranges: the ranges of the hot units read last. Only the work uses
 *	them
 * @nr_read: ranges read from the instance since it was last started
 * @nr_reports: reports DAMON took since then
 * @nr_held: times DAMON refused a report since then. The three
 *	are written by the work and reset with it disabled
 * @attr: the "damon_report" attribute of the instance device
 * @attr_read: its "damon_ranges_read" attribute
 * @attr_reports: its "damon_reports" attribute
 * @attr_held: its "damon_held" attribute
 * @attrs: all four, as sysfs takes them
 */
struct cxl_hmu_damon {
	struct cxl_hmu_inst *inst;
	struct mutex lock;
	bool on;
	struct delayed_work work;
	long room;
	unsigned long room_stamp;
	unsigned int per_entry;
	unsigned int nr_ranges;
	struct cxl_hmu_damon_range ranges[CXL_HMU_DAMON_RANGES];
	atomic_long_t nr_read;
	atomic_long_t nr_reports;
	atomic_long_t nr_held;
	struct device_attribute attr;
	struct device_attribute attr_read;
	struct device_attribute attr_reports;
	struct device_attribute attr_held;
	const struct attribute *attrs[5];
};

static struct cxl_hmu_client cxl_hmu_damon_client;

/*
 * DAMON is told that the memory is in a hot unit and what the unit's
 * count is. Two submitters exclude each other with a trylock, so one that
 * finds the queue busy waits a moment and tries once more. A report that
 * still finds it busy is lost, as is one DAMON overwrites before any
 * context looked: the unit is reported again while it stays hot.
 */
static int cxl_hmu_damon_report(const struct cxl_hmu_damon_range *range)
{
	struct damon_report report = {
		.type = DAMON_REPORT_TYPE_HW_HOT,
		.addr_range = range->ar,
		.count = range->count,
	};
	int rc;

	rc = damon_submit_report(&report);
	if (rc != -EBUSY)
		return rc;
	usleep_range(10, 50);
	return damon_submit_report(&report);
}

static int cxl_hmu_damon_count_cmp(const void *a, const void *b)
{
	const struct cxl_hmu_damon_range *ra = a, *rb = b;

	return ra->count > rb->count ? -1 : ra->count < rb->count;
}

/* By address; of those that begin together, the hottest first */
static int cxl_hmu_damon_range_cmp(const void *a, const void *b)
{
	const struct cxl_hmu_damon_range *ra = a, *rb = b;

	if (ra->ar.start != rb->ar.start)
		return ra->ar.start < rb->ar.start ? -1 : 1;
	return cxl_hmu_damon_count_cmp(a, b);
}

/*
 * Report what was gathered, ranges that touch or overlap as one if their
 * counts are within the same power of two, with the highest of them. A
 * report so says less than twice what the device counted for any unit in
 * it, a hot unit is not lost in a run of cooler ones, and DAMON, which
 * goes by the power of two, sees a unit as it would on its own. A read
 * hands the units over by count, and the units of an interleaved region
 * come in pieces, so the ranges are sorted first. Nothing is merged
 * across a gap: memory no unit covers is never reported. Units smaller
 * than a page give the same page more than once: of what one read gathered
 * it is reported once, for the hottest of them, as DAMON adds up the counts
 * of reports that overlap. The reports of different reads do add up.
 * The reports are submitted hottest first, so that the ranges DAMON
 * refuses are the coolest.
 */
static int cxl_hmu_damon_flush(struct cxl_hmu_damon *d)
{
	struct cxl_hmu_damon_range *r = d->ranges;
	unsigned int i, n = 0;

	if (!d->nr_ranges)
		return 0;
	sort(r, d->nr_ranges, sizeof(*r), cxl_hmu_damon_range_cmp, NULL);
	for (i = 1; i < d->nr_ranges; i++) {
		if (r[i].ar.start <= r[n].ar.end &&
		    ilog2(r[i].count) == ilog2(r[n].count)) {
			r[n].ar.end = max(r[n].ar.end, r[i].ar.end);
			r[n].count = max(r[n].count, r[i].count);
			continue;
		}
		r[i].ar.start = max(r[i].ar.start, r[n].ar.end);
		if (r[i].ar.start < r[i].ar.end)
			r[++n] = r[i];
	}
	d->nr_ranges = n + 1;
	sort(r, d->nr_ranges, sizeof(*r), cxl_hmu_damon_count_cmp, NULL);
	/*
	 * -ENOSPC: a scheme has yet to see the reports DAMON's queue is
	 * full of, or keeps as much reported memory as its quota takes
	 * in time. The rest is kept, and nothing is read until it is gone.
	 */
	for (i = 0; i < d->nr_ranges; i++) {
		int rc = cxl_hmu_damon_report(&r[i]);

		if (rc == -ENOSPC) {
			atomic_long_inc(&d->nr_held);
			break;
		}
		if (!rc)
			atomic_long_inc(&d->nr_reports);
	}
	d->nr_ranges -= i;
	memmove(r, r + i, d->nr_ranges * sizeof(*r));
	return d->nr_ranges ? -ENOSPC : 0;
}

/* -ENOSPC ends the read, and what it had left to hand over is dropped */
static int cxl_hmu_damon_gather(void *arg, u64 hpa, u64 len, u32 count)
{
	struct cxl_hmu_damon *d = arg;

	if (d->nr_ranges == CXL_HMU_DAMON_RANGES && cxl_hmu_damon_flush(d) &&
	    d->nr_ranges == CXL_HMU_DAMON_RANGES)
		return -ENOSPC;
	d->ranges[d->nr_ranges].ar.start = hpa;
	d->ranges[d->nr_ranges].ar.end = hpa + len;
	d->ranges[d->nr_ranges].count = max(count, 1U);
	d->nr_ranges++;
	d->room--;
	atomic_long_inc(&d->nr_read);
	return 0;
}

/*
 * How many entries the next read may take: all a read can, or with
 * max_ranges_per_sec what is left of the ranges of a tenth of a second,
 * which are added as time passes and do not pile up over an idle time.
 * 0 when nothing is left. A unit of an interleaved region is many ranges
 * and is not split, so a read may take more than was left, and the next
 * ones wait for that as well.
 */
static unsigned int cxl_hmu_damon_room(struct cxl_hmu_damon *d)
{
	unsigned int rate = READ_ONCE(max_ranges_per_sec);
	long slice = max(rate / (HZ / CXL_HMU_DAMON_SLICE), 1U);
	unsigned long now = jiffies, add;

	if (!rate) {
		d->room = 0;
		d->room_stamp = now;
		return CXL_HMU_READ_MAX;
	}
	add = div_u64((u64)(now - d->room_stamp) * rate, HZ);
	d->room += add;
	/* Rounded up, so that no time is counted for ranges twice */
	d->room_stamp += div_u64((u64)add * HZ + rate - 1, rate);
	if (d->room >= slice) {
		d->room = slice;
		d->room_stamp = now;
	}
	if (d->room <= 0)
		return 0;
	return clamp_t(long, d->room / d->per_entry, 1, CXL_HMU_READ_MAX);
}

/* Entries whose ranges fit beside what is gathered, one at least */
static unsigned int cxl_hmu_damon_space(struct cxl_hmu_damon *d)
{
	return max((CXL_HMU_DAMON_RANGES - d->nr_ranges) / d->per_entry, 1U);
}

/*
 * Empty the hotlist, CXL_HMU_READ_MAX entries a read. A read acknowledges
 * the interrupt, so what a run leaves behind, or could not read, is not
 * notified again: the work then queues itself. The interrupt comes at half
 * the hotlist, which few or large units fill late or never, so the
 * instance is also read poll_ms after the last read. With
 * max_ranges_per_sec the run ends when the ranges of this slice are used
 * up, and what was not read waits in the hotlist, where the device
 * overwrites nothing: it loses the units that find the hotlist full, and
 * says so. Ranges that DAMON refused are tried again after poll_ms, and
 * no sooner than after a failed read: a scheme takes them at the pace of
 * its quota, which is slow. A refusal in the middle of a read ends the
 * read with an error, and is waited for in the same way.
 */
static void cxl_hmu_damon_work(struct work_struct *work)
{
	struct cxl_hmu_damon *d = container_of(to_delayed_work(work),
					       struct cxl_hmu_damon, work);
	unsigned int flags = 0, n, nr = 0;
	bool full = false;
	long room;
	int rc = 0;

	for (n = 0; n < CXL_HMU_DAMON_READS; n++) {
		/* Not while DAMON does not take what was read */
		full = cxl_hmu_damon_flush(d);
		if (full)
			break;
		nr = cxl_hmu_damon_room(d);
		if (!nr)
			break;
		nr = min(nr, cxl_hmu_damon_space(d));
		room = d->room;
		rc = cxl_hmu_read_ranges(d->inst, nr, cxl_hmu_damon_gather, d,
					 &flags);
		if (rc > 0)
			d->per_entry = max(DIV_ROUND_UP(room - d->room, rc),
					   1L);
		if (rc < 0 || !(flags & CXL_HMU_READ_MORE))
			break;
	}
	if (!full)
		full = cxl_hmu_damon_flush(d);

	if (rc == -ENODEV)
		schedule_delayed_work(&d->work, CXL_HMU_DAMON_RETRY_NODEV);
	else if (full)
		schedule_delayed_work(&d->work,
				      max(msecs_to_jiffies(poll_ms),
					  CXL_HMU_DAMON_RETRY));
	else if (rc < 0)
		schedule_delayed_work(&d->work, CXL_HMU_DAMON_RETRY);
	else if (!nr)
		schedule_delayed_work(&d->work, CXL_HMU_DAMON_SLICE);
	else if (flags & CXL_HMU_READ_MORE)
		schedule_delayed_work(&d->work, 0);
	else
		schedule_delayed_work(&d->work, msecs_to_jiffies(poll_ms));
}

/* Hard interrupt context: the hotlist crossed its fill level or overflowed */
static void cxl_hmu_damon_notify(void *arg)
{
	struct cxl_hmu_damon *d = arg;

	mod_delayed_work(system_percpu_wq, &d->work, 0);
}

/* Stop the reader, wait for it, and only then give the instance up */
static void cxl_hmu_damon_stop(struct cxl_hmu_damon *d)
{
	lockdep_assert_held(&d->lock);

	if (!d->on)
		return;
	disable_delayed_work_sync(&d->work);
	cxl_hmu_release(d->inst);
	d->on = false;
}

/*
 * Take the instance, with the configuration staged in its attributes, to
 * be notified when its hotlist fills, if it can notify. The notify may
 * queue the work as soon as the instance is claimed, so the work is
 * enabled first.
 */
static int cxl_hmu_damon_start(struct cxl_hmu_damon *d)
{
	int rc;

	lockdep_assert_held(&d->lock);

	/* One slice to begin with; one entry until the ranges of one are known */
	d->room = 0;
	d->room_stamp = jiffies - CXL_HMU_DAMON_SLICE;
	d->per_entry = INT_MAX;
	d->nr_ranges = 0;
	atomic_long_set(&d->nr_read, 0);
	atomic_long_set(&d->nr_reports, 0);
	atomic_long_set(&d->nr_held, 0);
	enable_delayed_work(&d->work);
	rc = cxl_hmu_claim_notify(d->inst, &cxl_hmu_damon_client,
				  cxl_hmu_damon_notify, d);
	if (rc == -EOPNOTSUPP)
		rc = cxl_hmu_claim(d->inst, &cxl_hmu_damon_client);
	if (rc) {
		disable_delayed_work_sync(&d->work);
		return rc;
	}
	d->on = true;
	schedule_delayed_work(&d->work, msecs_to_jiffies(poll_ms));
	return 0;
}

static ssize_t damon_report_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct cxl_hmu_damon *d = container_of(attr, struct cxl_hmu_damon, attr);

	guard(mutex)(&d->lock);
	return sysfs_emit(buf, "%d\n", d->on);
}

/* A write of 1 while on starts anew, with what is staged now */
static ssize_t damon_report_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct cxl_hmu_damon *d = container_of(attr, struct cxl_hmu_damon, attr);
	bool on;
	int rc;

	rc = kstrtobool(buf, &on);
	if (rc)
		return rc;

	guard(mutex)(&d->lock);
	cxl_hmu_damon_stop(d);
	if (!on)
		return count;
	rc = cxl_hmu_damon_start(d);
	return rc ?: count;
}

/*
 * Since the instance was last started: the ranges read from it, the
 * reports DAMON took, which are fewer where ranges touch, and the times
 * DAMON refused one.
 */
static ssize_t damon_ranges_read_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct cxl_hmu_damon *d = container_of(attr, struct cxl_hmu_damon,
					       attr_read);

	return sysfs_emit(buf, "%ld\n", atomic_long_read(&d->nr_read));
}

static ssize_t damon_reports_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct cxl_hmu_damon *d = container_of(attr, struct cxl_hmu_damon,
					       attr_reports);

	return sysfs_emit(buf, "%ld\n", atomic_long_read(&d->nr_reports));
}

static ssize_t damon_held_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct cxl_hmu_damon *d = container_of(attr, struct cxl_hmu_damon,
					       attr_held);

	return sysfs_emit(buf, "%ld\n", atomic_long_read(&d->nr_held));
}

static void cxl_hmu_damon_attr_init(struct device_attribute *attr,
				    const char *name, umode_t mode,
				    ssize_t (*show)(struct device *,
						    struct device_attribute *,
						    char *))
{
	sysfs_attr_init(&attr->attr);
	attr->attr.name = name;
	attr->attr.mode = mode;
	attr->show = show;
}

static int cxl_hmu_damon_inst_add(struct cxl_hmu_inst *inst, void **data)
{
	struct device *dev = cxl_hmu_dev(inst);
	struct cxl_hmu_damon *d;
	int rc;

	d = kzalloc_obj(*d);
	if (!d)
		return -ENOMEM;
	d->inst = inst;
	mutex_init(&d->lock);
	INIT_DELAYED_WORK(&d->work, cxl_hmu_damon_work);
	disable_delayed_work(&d->work);

	cxl_hmu_damon_attr_init(&d->attr, "damon_report", 0644,
				damon_report_show);
	d->attr.store = damon_report_store;
	cxl_hmu_damon_attr_init(&d->attr_read, "damon_ranges_read", 0444,
				damon_ranges_read_show);
	cxl_hmu_damon_attr_init(&d->attr_reports, "damon_reports", 0444,
				damon_reports_show);
	cxl_hmu_damon_attr_init(&d->attr_held, "damon_held", 0444,
				damon_held_show);
	d->attrs[0] = &d->attr.attr;
	d->attrs[1] = &d->attr_read.attr;
	d->attrs[2] = &d->attr_reports.attr;
	d->attrs[3] = &d->attr_held.attr;
	rc = sysfs_create_files(&dev->kobj, d->attrs);
	if (rc) {
		kfree(d);
		return rc;
	}
	*data = d;
	return 0;
}

/*
 * Removing the attributes waits for a writer in one, and no other can come:
 * on return nothing here uses the instance and it is not held.
 */
static void cxl_hmu_damon_inst_remove(struct cxl_hmu_inst *inst, void *data)
{
	struct cxl_hmu_damon *d = data;

	sysfs_remove_files(&cxl_hmu_dev(inst)->kobj, d->attrs);
	scoped_guard(mutex, &d->lock)
		cxl_hmu_damon_stop(d);
	kfree(d);
}

static struct cxl_hmu_client cxl_hmu_damon_client = {
	.name = "damon",
	.add = cxl_hmu_damon_inst_add,
	.remove = cxl_hmu_damon_inst_remove,
};

static int __init cxl_hmu_damon_init(void)
{
	return cxl_hmu_register_client(&cxl_hmu_damon_client);
}

static void __exit cxl_hmu_damon_exit(void)
{
	cxl_hmu_unregister_client(&cxl_hmu_damon_client);
}

module_init(cxl_hmu_damon_init);
module_exit(cxl_hmu_damon_exit);
MODULE_AUTHOR("Davidlohr Bueso <dave@stgolabs.net>");
MODULE_DESCRIPTION("CXL Hotness Monitoring Unit DAMON report producer");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("CXL_HMU");
