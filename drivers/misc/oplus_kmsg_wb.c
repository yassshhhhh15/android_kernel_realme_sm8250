// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS continuous kernel kmsg writeback driver (Linux 6.18 port).
 *
 * Writes kmsg continuously (O_DSYNC) into an 8-slot PHOENIX2.0 ring buffer
 * starting at 4 MiB inside a dedicated crash partition.
 * Supports OPPO (oplusreserve5 / opporeserve5) and OnePlus (kernel_log) GPT
 * layouts via automatic runtime detection or the part_name module parameter.
 */

#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/cpuhotplug.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/notifier.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <linux/suspend.h>
#include <linux/slab.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/wait.h>

#define OPRKL_TAG		"[op_kernel_log] "
#define RETRY_GET_DEVICE	1200
#define WAIT_GET_DEVICE_MS	100
#define PER_LOOP_MSEC		500
#define REBOOT_FLUSH_TIMEOUT_MS	1000
#define SUSPEND_FLUSH_TIMEOUT_MS 500
#define SUSPEND_PAUSE_TIMEOUT_MS 2000

#define BUF_SIZE_OF_LINE	2048
#define WB_BLOCK_SIZE		4096
#define HEADER_BLOCK		1
#define KERNEL_HEAD_OFFSET	(4LL * 1024 * 1024)
#define PER_LOG_BLOCKS		512
#define MAX_LOG_NUM		8
#define MIN_PART_BYTES		(KERNEL_HEAD_OFFSET + \
				 ((loff_t)(HEADER_BLOCK + MAX_LOG_NUM * PER_LOG_BLOCKS) * \
				  WB_BLOCK_SIZE))

static bool continuous = true;
module_param(continuous, bool, 0644);
MODULE_PARM_DESC(continuous, "Keep flushing kmsg continuously (default: true)");

static char *part_name = "auto";
module_param(part_name, charp, 0444);
MODULE_PARM_DESC(part_name, "Target GPT partition label (default: auto = oplusreserve5/opporeserve5/kernel_log)");

static const char * const auto_part_labels[] = {
	"oplusreserve5",
	"opporeserve5",
	"kernel_log",
};

static const char LOG_THREAD_MAGIC[] = "PHOENIX2.0";

struct kernel_log_thread_header {
	u64 bootcount;
	char magic[12];
	char is_monitoring;
	char is_needfeedback;
	u64 last_bootcount;
	u64 nobootcount;
};

static struct task_struct *wb_tsk;
static DECLARE_WAIT_QUEUE_HEAD(wb_wq);
static DECLARE_WAIT_QUEUE_HEAD(flush_done_wq);
static atomic_t force_flush_seq = ATOMIC_INIT(0);
static atomic_t flush_done_seq = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(suspend_ack_wq);
static atomic_t wb_ready = ATOMIC_INIT(0);
static atomic_t suspend_paused = ATOMIC_INIT(0);
static atomic_t wb_in_io = ATOMIC_INIT(0);

#define DIAG_PERIOD_NS		NSEC_PER_SEC
#define DIAG_STALE_NS		(4ULL * DIAG_PERIOD_NS)

struct freeze_cpu {
	struct hrtimer timer;
	u64 tick;
	u64 report;
	char line[704];
};

static DEFINE_PER_CPU(struct freeze_cpu, freeze_cpus);
static u64 writer_tick;
static u64 session_id;
static u64 writer_boot;
static bool freeze_diag;
static bool diag_ready;
static int diag_state = -1;

static enum hrtimer_restart freeze_tick(struct hrtimer *timer)
{
	struct freeze_cpu *local = container_of(timer, struct freeze_cpu, timer);
	unsigned long trace[28];
	char comm[TASK_COMM_LEN];
	u64 now = ktime_get_mono_fast_ns();
	u64 writer = READ_ONCE(writer_tick);
	u64 stale = 0;
	unsigned int cpu, i, nr;
	unsigned int len;
	bool slow;

	WRITE_ONCE(local->tick, now);
	for_each_online_cpu(cpu) {
		u64 tick = READ_ONCE(per_cpu(freeze_cpus, cpu).tick);

		if (tick && now > tick + DIAG_STALE_NS && cpu < 64)
			stale |= BIT_ULL(cpu);
	}
	slow = stale || (writer && now > writer + DIAG_STALE_NS);
	if (!slow && now < local->report + 2 * DIAG_PERIOD_NS)
		goto out;

	local->report = now;
	nr = stack_trace_save(trace, ARRAY_SIZE(trace), 1);
	data_race(strscpy_pad(comm, current->comm, sizeof(comm)));
	len = scnprintf(local->line, sizeof(local->line),
			"OPFZ1 sid=%016llx boot=%llu ns=%llu cpu=%u pid=%d comm=%*phN stale=%llx wb_ns=%llu ready=%d stack=",
			session_id, READ_ONCE(writer_boot), now, raw_smp_processor_id(),
			current->pid,
			TASK_COMM_LEN, comm, stale, writer, atomic_read(&wb_ready));
	for (i = 0; i < nr && len < sizeof(local->line) - 1; i++)
		len += scnprintf(local->line + len, sizeof(local->line) - len,
				 i < 10 ? "%ps " : "%pS ", (void *)trace[i]);

	if (slow)
		printk_deferred(KERN_ERR "%s crc=%08x\n", local->line,
				~crc32_le(~0, (u8 *)local->line, len));
	else
		printk_deferred(KERN_INFO "%s crc=%08x\n", local->line,
				~crc32_le(~0, (u8 *)local->line, len));
out:
	hrtimer_forward_now(timer, ns_to_ktime(DIAG_PERIOD_NS));
	return HRTIMER_RESTART;
}

static int freeze_online(unsigned int cpu)
{
	struct freeze_cpu *local = &per_cpu(freeze_cpus, cpu);

	WRITE_ONCE(local->tick, ktime_get_mono_fast_ns());
	local->report = 0;
	hrtimer_setup(&local->timer, freeze_tick, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_HARD);
	hrtimer_start(&local->timer, ns_to_ktime(DIAG_PERIOD_NS),
		      HRTIMER_MODE_REL_PINNED_HARD);
	return 0;
}

static int freeze_offline(unsigned int cpu)
{
	struct freeze_cpu *local = &per_cpu(freeze_cpus, cpu);

	hrtimer_cancel(&local->timer);
	WRITE_ONCE(local->tick, 0);
	return 0;
}

static int freeze_switch(bool enable)
{
	if (enable && diag_state < 0) {
		diag_state = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN,
					       "oplus/kmsg:online",
					       freeze_online, freeze_offline);
		if (diag_state < 0)
			return diag_state;
	} else if (!enable && diag_state >= 0) {
		cpuhp_remove_state(diag_state);
		diag_state = -1;
	}
	freeze_diag = enable;
	return 0;
}

static int freeze_set(const char *val, const struct kernel_param *kp)
{
	bool enable;
	int ret;

	ret = kstrtobool(val, &enable);
	if (ret)
		return ret;
	if (diag_ready)
		return freeze_switch(enable);
	freeze_diag = enable;
	return 0;
}

static const struct kernel_param_ops freeze_ops = {
	.set = freeze_set,
	.get = param_get_bool,
};
module_param_cb(freeze_diag, &freeze_ops, &freeze_diag, 0600);
MODULE_PARM_DESC(freeze_diag, "Sample CPU stacks and writer progress (high overhead, default off)");

static int write_bdev_sync(struct block_device *bdev, struct file *filp,
			   loff_t pos, const char *buf, size_t len)
{
	loff_t p = pos;
	ssize_t ret;
	int err;

	if (!len)
		return 0;

	file_start_write(filp);
	ret = __kernel_write(filp, buf, len, &p);
	file_end_write(filp);
	if (ret <= 0)
		return ret ? (int)ret : -EIO;

	err = vfs_fsync_range(filp, pos, pos + ret - 1, 1);
	if (err)
		return err;

	err = blkdev_issue_flush(bdev);
	if (err && err != -EOPNOTSUPP)
		pr_warn_ratelimited(OPRKL_TAG "blkdev_issue_flush err=%d\n", err);

	return (int)ret;
}

static int read_header(struct file *filp, void *head, size_t len, loff_t pos)
{
	loff_t p = pos;
	ssize_t read_size;

	read_size = kernel_read(filp, head, len, &p);
	if (read_size != (ssize_t)len) {
		pr_err(OPRKL_TAG "read header failed: %zd\n", read_size);
		return -EIO;
	}
	return 0;
}

static int write_header(struct block_device *bdev, struct file *filp,
			const void *head, size_t len, loff_t pos)
{
	int ret;

	ret = write_bdev_sync(bdev, filp, pos, head, len);
	if (ret != (int)len) {
		if (ret >= 0)
			ret = -EIO;
		pr_err(OPRKL_TAG "write header failed: %d\n", ret);
		return ret;
	}
	return 0;
}

static int match_dev_by_label(struct device *dev, const void *data)
{
	struct block_device *bdev = dev_to_bdev(dev);
	const char *label = data;

	if (!bdev->bd_meta_info || strcmp(label, bdev->bd_meta_info->volname))
		return 0;
	return 1;
}

static dev_t lookup_partlabel(const char *label)
{
	struct device *dev;
	dev_t devt;

	dev = class_find_device(&block_class, NULL, label, match_dev_by_label);
	if (!dev)
		return 0;
	devt = dev->devt;
	put_device(dev);
	return devt;
}

static dev_t resolve_target_part(const char **matched_label)
{
	dev_t dev;
	int i;

	if (part_name && strcmp(part_name, "auto") != 0 && part_name[0] != '\0') {
		dev = lookup_partlabel(part_name);
		if (dev && matched_label)
			*matched_label = part_name;
		return dev;
	}

	for (i = 0; i < ARRAY_SIZE(auto_part_labels); i++) {
		dev = lookup_partlabel(auto_part_labels[i]);
		if (dev) {
			if (matched_label)
				*matched_label = auto_part_labels[i];
			return dev;
		}
	}

	return 0;
}

#define KERNEL_LOG_FRAMED_BYTES		33161216LL
#define FRAME_BATCH_LINES	256
#define FRAME_MAGIC		"OPK515R1"

static struct file *get_reserve_partition_file(bool *framed)
{
	struct file *bdev_file;
	const char *label = NULL;
	int retry = RETRY_GET_DEVICE;
	int attempt = 0;
	dev_t dev;

	while (retry-- && !kthread_should_stop()) {
		dev = resolve_target_part(&label);
		if (dev) {
			blk_mode_t mode = BLK_OPEN_READ | BLK_OPEN_WRITE;
			struct block_device *bdev;
			loff_t bdev_size;

			bdev_file = bdev_file_open_by_dev(dev, mode, NULL, NULL);
			if (!IS_ERR(bdev_file)) {
				bdev = file_bdev(bdev_file);
				bdev_size = bdev_nr_bytes(bdev);
				if (bdev_size < MIN_PART_BYTES) {
					pr_err(OPRKL_TAG "partition %s too small (%lld < %lld bytes)\n",
					       label, bdev_size, MIN_PART_BYTES);
					bdev_fput(bdev_file);
					return NULL;
				}
				*framed = !strcmp(label, "kernel_log") &&
					  bdev_size == KERNEL_LOG_FRAMED_BYTES;
				pr_info(OPRKL_TAG "opened %s dev=%u:%u size=%lld framed=%d\n",
					label, MAJOR(dev), MINOR(dev), bdev_size, *framed);
				return bdev_file;
			}
			pr_warn(OPRKL_TAG "bdev_file_open_by_dev(%s) err=%ld\n",
				label, PTR_ERR(bdev_file));
		}
		if (!(++attempt % 100))
			pr_info(OPRKL_TAG "still waiting for crash log partition (part_name=%s attempts=%d)\n",
				part_name ? part_name : "null", attempt);
		msleep_interruptible(WAIT_GET_DEVICE_MS);
	}
	pr_err(OPRKL_TAG "failed to open crash log partition (part_name=%s)\n",
	       part_name ? part_name : "null");
	return NULL;
}

static int init_header(struct block_device *bdev, struct file *filp,
		       struct kernel_log_thread_header *head)
{
	int ret;

	memset(head, 0, sizeof(*head));
	ret = read_header(filp, head, sizeof(*head), KERNEL_HEAD_OFFSET);
	if (ret)
		return ret;

	pr_info(OPRKL_TAG "header magic=%02x %02x %02x bootcount=%llu\n",
		(u8)head->magic[0], (u8)head->magic[1], (u8)head->magic[2],
		head->bootcount);

	if (memcmp(head->magic, LOG_THREAD_MAGIC, strlen(LOG_THREAD_MAGIC)) == 0) {
		head->bootcount++;
	} else {
		pr_info(OPRKL_TAG "initializing PHOENIX2.0 header\n");
		memset(head, 0, sizeof(*head));
		memcpy(head->magic, LOG_THREAD_MAGIC, strlen(LOG_THREAD_MAGIC));
		head->bootcount = 1;
	}

	return write_header(bdev, filp, head, sizeof(*head), KERNEL_HEAD_OFFSET);
}

struct log_footer {
	u8 magic[8];
	__le64 boot;
	__le64 session;
	__le64 sequence;
	__le64 first;
	__le64 last;
	__le32 length;
	__le32 crc;
} __packed;

#define FRAME_PAYLOAD	(WB_BLOCK_SIZE - sizeof(struct log_footer))

struct log_ring {
	u64 boot;
	u64 session;
	u64 sequence;
	u64 first;
	u64 last;
};

static unsigned int frame_capacity(const struct log_ring *ring)
{
	return PER_LOG_BLOCKS - (ring->boot % MAX_LOG_NUM == MAX_LOG_NUM - 1);
}

static int commit_frame(struct block_device *bdev, struct file *filp,
			loff_t base, struct log_ring *ring, char *buf, int *used)
{
	struct log_footer *footer = (void *)(buf + FRAME_PAYLOAD);
	unsigned int pages = frame_capacity(ring);
	loff_t pos;
	int ret;

	BUILD_BUG_ON(BUF_SIZE_OF_LINE >= FRAME_PAYLOAD);
	pos = base + (ring->sequence % pages) * WB_BLOCK_SIZE;
	memcpy(footer->magic, FRAME_MAGIC, sizeof(footer->magic));
	footer->boot = cpu_to_le64(ring->boot);
	footer->session = cpu_to_le64(ring->session);
	footer->sequence = cpu_to_le64(ring->sequence);
	footer->first = cpu_to_le64(ring->first);
	footer->last = cpu_to_le64(ring->last);
	footer->length = cpu_to_le32(*used);
	footer->crc = 0;
	footer->crc = cpu_to_le32(~crc32_le(~0, (u8 *)buf, WB_BLOCK_SIZE));

	ret = write_bdev_sync(bdev, filp, pos, buf, WB_BLOCK_SIZE);
	if (ret != WB_BLOCK_SIZE)
		return ret < 0 ? ret : -EIO;

	ring->sequence++;
	memset(buf, 0, WB_BLOCK_SIZE);
	*used = 0;
	return 0;
}

static void wb_wait_if_suspended(void)
{
	while (atomic_read(&suspend_paused) && !kthread_should_stop())
		wait_event_interruptible(wb_wq,
			!atomic_read(&suspend_paused) || kthread_should_stop());
}

static int wb_begin_io(void)
{
	atomic_set(&wb_in_io, 1);
	smp_mb__after_atomic();
	if (atomic_read(&suspend_paused)) {
		atomic_set(&wb_in_io, 0);
		smp_mb__after_atomic();
		wake_up_all(&suspend_ack_wq);
		return -EBUSY;
	}
	return 0;
}

static void wb_end_io(void)
{
	atomic_set(&wb_in_io, 0);
	smp_mb__after_atomic();
	if (atomic_read(&suspend_paused))
		wake_up_all(&suspend_ack_wq);
}

static int flush_chunk(struct block_device *bdev, struct file *filp,
		       loff_t slot_base, loff_t *cur_pos, int *block_cnt,
		       char *buf, int *temp_size, bool advance,
		       struct log_ring *ring)
{
	int ret;

	if (*temp_size <= 0)
		return 0;

	if (ring)
		return commit_frame(bdev, filp, slot_base, ring, buf, temp_size);

	ret = write_bdev_sync(bdev, filp, *cur_pos, buf, *temp_size);
	if (ret < 0)
		return ret;

	if (advance) {
		*cur_pos += *temp_size;
		(*block_cnt)++;
		memset(buf, 0, WB_BLOCK_SIZE);
		*temp_size = 0;
		if (*block_cnt >= PER_LOG_BLOCKS) {
			*cur_pos = slot_base;
			*block_cnt = 0;
			pr_info(OPRKL_TAG "slot wrapped at %lld bytes, continuing\n",
				slot_base);
		}
	}
	return 0;
}

static int wb_kernel_log(struct block_device *bdev, struct file *filp,
			 loff_t slot_base, char *buf, char *line_buf,
			 struct log_ring *ring)
{
	struct kmsg_dump_iter dumper;
	loff_t cur_pos = slot_base;
	int temp_size = 0;
	int block_cnt = 0;
	u64 line_count = 0;
	int limit = ring ? FRAME_PAYLOAD : WB_BLOCK_SIZE;
	size_t len = 0;
	int ret;

	memset(&dumper, 0, sizeof(dumper));
	kmsg_dump_rewind(&dumper);
	memset(buf, 0, WB_BLOCK_SIZE);

	pr_info(OPRKL_TAG "start writeback at offset=%llu\n",
		(unsigned long long)slot_base);
	atomic_set(&wb_ready, 1);

	while (!kthread_should_stop()) {
		unsigned int drained = 0;
		bool wrote_any = false;
		bool forced;
		int req_seq;

		wb_wait_if_suspended();
		if (kthread_should_stop())
			break;

		req_seq = atomic_read(&force_flush_seq);

		forced = (req_seq - atomic_read(&flush_done_seq)) > 0;
		WRITE_ONCE(writer_tick, ktime_get_mono_fast_ns());

		while (!atomic_read(&suspend_paused) &&
		       (!ring || drained < FRAME_BATCH_LINES) &&
		       kmsg_dump_get_line(&dumper, true, line_buf,
					  BUF_SIZE_OF_LINE, &len)) {
			drained++;
			if (len == 0)
				continue;
			if (WARN_ON_ONCE(len > BUF_SIZE_OF_LINE))
				continue;

			if (temp_size + (int)len >= limit ||
			    (ring && temp_size && dumper.cur_seq - 1 != ring->last + 1)) {
				while (wb_begin_io()) {
					wb_wait_if_suspended();
					if (kthread_should_stop())
						goto out_stop;
				}
				ret = flush_chunk(bdev, filp, slot_base,
						  &cur_pos, &block_cnt, buf,
						  &temp_size, true, ring);
				wb_end_io();
				if (ret < 0) {
					pr_err(OPRKL_TAG "write failed: %d\n", ret);
					if (forced) {
						atomic_set(&flush_done_seq, req_seq);
						wake_up_all(&flush_done_wq);
					}
					atomic_set(&wb_ready, 0);
					wake_up_all(&flush_done_wq);
					wake_up_all(&suspend_ack_wq);
					return ret;
				}
			}

			if (ring) {
				if (!continuous && ring->sequence >= frame_capacity(ring))
					break;
				if (!temp_size)
					ring->first = dumper.cur_seq - 1;
				ring->last = dumper.cur_seq - 1;
			}
			memcpy(buf + temp_size, line_buf, len);
			temp_size += (int)len;
			line_count++;
			wrote_any = true;
			len = 0;
		}

		if (temp_size > 0 && (wrote_any || forced)) {
			if (!wb_begin_io()) {
				ret = flush_chunk(bdev, filp, slot_base,
						  &cur_pos, &block_cnt, buf,
						  &temp_size, false, ring);
				wb_end_io();
				if (ret < 0) {
					pr_err(OPRKL_TAG "periodic flush failed: %d\n", ret);
					if (forced) {
						atomic_set(&flush_done_seq, req_seq);
						wake_up_all(&flush_done_wq);
					}
					atomic_set(&wb_ready, 0);
					wake_up_all(&flush_done_wq);
					wake_up_all(&suspend_ack_wq);
					return ret;
				}
			}
		} else if (forced) {
			if (!wb_begin_io()) {
				blkdev_issue_flush(bdev);
				wb_end_io();
			}
		}

		if (forced) {
			atomic_set(&flush_done_seq, req_seq);
			wake_up_all(&flush_done_wq);
		}

		if (!continuous && (ring ? ring->sequence >= frame_capacity(ring) :
				    block_cnt >= PER_LOG_BLOCKS))
			break;

		wait_event_interruptible_timeout(wb_wq,
			kthread_should_stop() ||
			(atomic_read(&force_flush_seq) - atomic_read(&flush_done_seq)) > 0 ||
			atomic_read(&suspend_paused),
			msecs_to_jiffies(ring && drained == FRAME_BATCH_LINES ?
					 1 : PER_LOOP_MSEC));
	}

out_stop:
	if (temp_size > 0 && !atomic_read(&suspend_paused))
		flush_chunk(bdev, filp, slot_base, &cur_pos,
			    &block_cnt, buf, &temp_size, true, ring);

	atomic_set(&wb_ready, 0);
	wake_up_all(&flush_done_wq);
	wake_up_all(&suspend_ack_wq);
	pr_info(OPRKL_TAG "stopped after lines=%llu blocks=%d\n",
		line_count, block_cnt);
	return 0;
}

static int oplus_reboot_notifier_cb(struct notifier_block *nb,
				    unsigned long event, void *data)
{
	const char *cmd = (data && ((const char *)data)[0]) ?
			  (const char *)data : "(none)";
	int seq;
	long rem;

	pr_info(OPRKL_TAG "reboot notifier event=%lu cmd=%s, flushing\n",
		event, cmd);

	if (!atomic_read(&wb_ready))
		return NOTIFY_DONE;

	atomic_set(&suspend_paused, 0);
	smp_mb__after_atomic();
	seq = atomic_inc_return(&force_flush_seq);
	wake_up_interruptible(&wb_wq);

	rem = wait_event_timeout(flush_done_wq,
				 (atomic_read(&flush_done_seq) - seq) >= 0 ||
				 !atomic_read(&wb_ready),
				 msecs_to_jiffies(REBOOT_FLUSH_TIMEOUT_MS));
	pr_info(OPRKL_TAG "reboot_flush done rem=%ums\n",
		jiffies_to_msecs(rem));
	return NOTIFY_DONE;
}

static struct notifier_block oplus_reboot_nb = {
	.notifier_call = oplus_reboot_notifier_cb,
	.priority = -100,
};

static int oplus_pm_notifier_cb(struct notifier_block *nb,
				unsigned long event, void *data)
{
	long rem;

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		if (atomic_read(&wb_ready) && !atomic_read(&suspend_paused)) {
			int seq = atomic_inc_return(&force_flush_seq);

			wake_up_interruptible(&wb_wq);
			rem = wait_event_timeout(flush_done_wq,
				(atomic_read(&flush_done_seq) - seq) >= 0 ||
				!atomic_read(&wb_ready),
				msecs_to_jiffies(SUSPEND_FLUSH_TIMEOUT_MS));
			if (!rem && atomic_read(&wb_ready))
				pr_warn_ratelimited(OPRKL_TAG "pre-suspend flush timed out\n");
		}
		atomic_set(&suspend_paused, 1);
		smp_mb__after_atomic();
		wake_up_interruptible(&wb_wq);
		rem = wait_event_timeout(suspend_ack_wq,
					 !atomic_read(&wb_in_io) ||
					 !atomic_read(&wb_ready),
					 msecs_to_jiffies(SUSPEND_PAUSE_TIMEOUT_MS));
		if (!rem && atomic_read(&wb_in_io) && atomic_read(&wb_ready)) {
			pr_warn(OPRKL_TAG "pause before suspend timed out\n");
			atomic_set(&suspend_paused, 0);
			smp_mb__after_atomic();
			wake_up_interruptible(&wb_wq);
			return notifier_from_errno(-EBUSY);
		}
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		atomic_set(&suspend_paused, 0);
		smp_mb__after_atomic();
		wake_up_interruptible(&wb_wq);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block oplus_pm_nb = {
	.notifier_call = oplus_pm_notifier_cb,
};

static int reserve_log_main(void *arg)
{
	struct kernel_log_thread_header head;
	struct file *bdev_file;
	struct block_device *wb_bdev;
	struct log_ring ring = {};
	bool framed = false;
	char *data_buf;
	char *line_buf;
	loff_t slot_offset;
	u64 slot_idx;

	bdev_file = get_reserve_partition_file(&framed);
	if (!bdev_file)
		return -ENODEV;
	wb_bdev = file_bdev(bdev_file);

	data_buf = kzalloc(WB_BLOCK_SIZE, GFP_KERNEL);
	line_buf = kzalloc(BUF_SIZE_OF_LINE, GFP_KERNEL);
	if (!data_buf || !line_buf)
		goto out_free;

	if (init_header(wb_bdev, bdev_file, &head))
		goto out_free;

	WRITE_ONCE(writer_boot, head.bootcount);
	slot_idx = head.bootcount % MAX_LOG_NUM;
	slot_offset = KERNEL_HEAD_OFFSET +
		      ((loff_t)(HEADER_BLOCK + slot_idx * PER_LOG_BLOCKS) *
		       WB_BLOCK_SIZE);

	pr_info(OPRKL_TAG "bootcount=%llu slot=[%llu/%d] offset=%lld sid=%016llx\n",
		head.bootcount, slot_idx, MAX_LOG_NUM, slot_offset, session_id);

	if (framed) {
		ring.boot = head.bootcount;
		ring.session = session_id;
		pr_info(OPRKL_TAG "using checksummed " FRAME_MAGIC " pages\n");
	}
	wb_kernel_log(wb_bdev, bdev_file, slot_offset, data_buf, line_buf,
		      framed ? &ring : NULL);

out_free:
	kfree(line_buf);
	kfree(data_buf);
	bdev_fput(bdev_file);
	return 0;
}

static int __init oplus_kmsg_wb_init(void)
{
	int err;

	pr_info(OPRKL_TAG "init enter part_name=%s continuous=%d\n",
		part_name ? part_name : "null", continuous);

	session_id = get_random_u64();
	err = register_reboot_notifier(&oplus_reboot_nb);
	if (err)
		pr_warn(OPRKL_TAG "reboot_notifier register err=%d\n", err);

	err = register_pm_notifier(&oplus_pm_nb);
	if (err)
		pr_warn(OPRKL_TAG "pm_notifier register err=%d\n", err);

	wb_tsk = kthread_create(reserve_log_main, NULL, "op_kernel_log");
	if (IS_ERR(wb_tsk)) {
		err = PTR_ERR(wb_tsk);
		wb_tsk = NULL;
		unregister_pm_notifier(&oplus_pm_nb);
		unregister_reboot_notifier(&oplus_reboot_nb);
		return err;
	}

	get_task_struct(wb_tsk);
	wake_up_process(wb_tsk);

	kernel_param_lock(THIS_MODULE);
	diag_ready = true;
	err = freeze_switch(freeze_diag);
	if (err) {
		freeze_diag = false;
		pr_warn(OPRKL_TAG "freeze sampling unavailable: %d\n", err);
	}
	kernel_param_unlock(THIS_MODULE);
	return 0;
}

static void __exit oplus_kmsg_wb_exit(void)
{
	kernel_param_lock(THIS_MODULE);
	diag_ready = false;
	freeze_switch(false);
	kernel_param_unlock(THIS_MODULE);
	unregister_pm_notifier(&oplus_pm_nb);
	unregister_reboot_notifier(&oplus_reboot_nb);
	atomic_set(&suspend_paused, 0);
	smp_mb__after_atomic();
	wake_up_interruptible(&wb_wq);
	if (wb_tsk) {
		kthread_stop(wb_tsk);
		put_task_struct(wb_tsk);
		wb_tsk = NULL;
	}
}

module_init(oplus_kmsg_wb_init);
module_exit(oplus_kmsg_wb_exit);
MODULE_DESCRIPTION("OPLUS continuous kmsg writeback");
MODULE_LICENSE("GPL");
