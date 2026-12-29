// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024-2026 Oplus. All rights reserved.
 */
#include "io_metrics_entry.h"
#include "procfs.h"
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_proto.h>
#include <ufs/ufshcd.h>
#include <trace/hooks/ufshcd.h>
#include "ufs_metrics.h"

#define UFS_METRICS_LAT(op) \
	static atomic64_t ufs_metrics_lat_##op[LAT_500M_TO_MAX + 1] __cacheline_aligned

UFS_METRICS_LAT(write);
UFS_METRICS_LAT(read);

static bool ufs_probe_registered;

#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
#define LATENCY_DIST_SIZE	5 /* 0-2ms, 2-20ms, 20-100ms, 100-500ms, >500ms */

#define LAT_THRESHOLD_2MS	(2ULL * NSEC_PER_MSEC)
#define LAT_THRESHOLD_20MS	(20ULL * NSEC_PER_MSEC)
#define LAT_THRESHOLD_100MS	(100ULL * NSEC_PER_MSEC)
#define LAT_THRESHOLD_500MS	(500ULL * NSEC_PER_MSEC)

#define NS_PER_100MS		(100ULL * NSEC_PER_MSEC)
#define TEN_SECOND_100MS_SIZE	100 /* 10 seconds = 100 * 100ms slots */

struct io_latency_slot {
	atomic64_t read_dist[LATENCY_DIST_SIZE];
	atomic64_t write_dist[LATENCY_DIST_SIZE];
	atomic64_t read_sz[LATENCY_DIST_SIZE];
	atomic64_t write_sz[LATENCY_DIST_SIZE];
	atomic64_t epoch;
};

static struct io_latency_slot per_100ms_ufs_metrics[TEN_SECOND_100MS_SIZE] __cacheline_aligned;

static inline int get_latency_index(ktime_t elapsed_ns)
{
	if (elapsed_ns <= LAT_THRESHOLD_2MS)
		return 0;
	if (elapsed_ns <= LAT_THRESHOLD_20MS)
		return 1;
	if (elapsed_ns <= LAT_THRESHOLD_100MS)
		return 2;
	if (elapsed_ns <= LAT_THRESHOLD_500MS)
		return 3;
	return 4;
}

static inline void clear_latency_slot(struct io_latency_slot *slot)
{
	int i;

	for (i = 0; i < LATENCY_DIST_SIZE; i++) {
		atomic64_set(&slot->read_dist[i], 0);
		atomic64_set(&slot->write_dist[i], 0);
		atomic64_set(&slot->read_sz[i], 0);
		atomic64_set(&slot->write_sz[i], 0);
	}
}

static inline void fill_latency_slot_circular(struct io_latency_slot *slot,
					      u64 current_epoch,
					      ktime_t elapsed_ns, u64 size, bool is_read)
{
	int lat_idx = get_latency_index(elapsed_ns);
	u64 slot_epoch = atomic64_read(&slot->epoch);

	if (slot_epoch != current_epoch) {
		clear_latency_slot(slot);
		atomic64_set(&slot->epoch, current_epoch);
	}

	if (is_read) {
		atomic64_inc(&slot->read_dist[lat_idx]);
		atomic64_add(size, &slot->read_sz[lat_idx]);
	} else {
		atomic64_inc(&slot->write_dist[lat_idx]);
		atomic64_add(size, &slot->write_sz[lat_idx]);
	}
}

static void update_iolatency_stats(u64 current_time_ns, ktime_t elapsed_ns,
				   u64 size, bool is_read)
{
	u64 time_unit_100ms = current_time_ns / NS_PER_100MS;
	int slot_idx_100ms = time_unit_100ms % TEN_SECOND_100MS_SIZE;
	u64 epoch_100ms = time_unit_100ms / TEN_SECOND_100MS_SIZE;

	fill_latency_slot_circular(&per_100ms_ufs_metrics[slot_idx_100ms],
				   epoch_100ms, elapsed_ns, size, is_read);
}
#endif /* CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS */

static bool ufs_compl_command_enabled;
module_param(ufs_compl_command_enabled, bool, 0644);
MODULE_PARM_DESC(ufs_compl_command_enabled, "Debug android_vh_ufs_compl_command");

static struct {
	atomic64_t read_size;
	atomic64_t read_cnt;
	atomic64_t read_elapse;
	atomic64_t write_size;
	atomic64_t write_cnt;
	atomic64_t write_elapse;
} ufs_metrics __cacheline_aligned;

static inline u64 get_ufs_total_read_size_mb(void)
{
	return atomic64_read(&ufs_metrics.read_size) >> 20;
}

static inline u64 get_ufs_total_read_time_ms(void)
{
	return atomic64_read(&ufs_metrics.read_elapse) / NSEC_PER_MSEC;
}

static void get_ufs_read_lat_dist(struct seq_file *seq)
{
	int i;

	for (i = 0; i <= LAT_500M_TO_MAX; i++)
		seq_printf(seq, "%lld,", atomic64_read(&ufs_metrics_lat_read[i]));
	seq_putc(seq, '\n');
}

static inline u64 get_ufs_total_write_size_mb(void)
{
	return atomic64_read(&ufs_metrics.write_size) >> 20;
}

static inline u64 get_ufs_total_write_time_ms(void)
{
	return atomic64_read(&ufs_metrics.write_elapse) / NSEC_PER_MSEC;
}

static void get_ufs_write_lat_dist(struct seq_file *seq)
{
	int i;

	for (i = 0; i <= LAT_500M_TO_MAX; i++)
		seq_printf(seq, "%lld,", atomic64_read(&ufs_metrics_lat_write[i]));
	seq_putc(seq, '\n');
}

typedef u64 (*metric_value_func)(void);
typedef void (*metric_seq_func)(struct seq_file *seq);

static const struct {
	const char *name;
	size_t name_len;
	enum { VALUE_FUNC, SEQ_FUNC } type;
	union {
		metric_value_func value_func;
		metric_seq_func seq_func;
	} func;
} ufs_metric_maps[] = {
	{ "ufs_total_read_size_mb",  sizeof("ufs_total_read_size_mb") - 1,  VALUE_FUNC,
	  { .value_func = get_ufs_total_read_size_mb } },
	{ "ufs_total_read_time_ms",  sizeof("ufs_total_read_time_ms") - 1,  VALUE_FUNC,
	  { .value_func = get_ufs_total_read_time_ms } },
	{ "ufs_read_lat_dist",       sizeof("ufs_read_lat_dist") - 1,       SEQ_FUNC,
	  { .seq_func = get_ufs_read_lat_dist } },
	{ "ufs_total_write_size_mb", sizeof("ufs_total_write_size_mb") - 1, VALUE_FUNC,
	  { .value_func = get_ufs_total_write_size_mb } },
	{ "ufs_total_write_time_ms", sizeof("ufs_total_write_time_ms") - 1, VALUE_FUNC,
	  { .value_func = get_ufs_total_write_time_ms } },
	{ "ufs_write_lat_dist",      sizeof("ufs_write_lat_dist") - 1,      SEQ_FUNC,
	  { .seq_func = get_ufs_write_lat_dist } },
	{ NULL, 0, VALUE_FUNC, { .value_func = NULL } }
};

static int get_metric_value(struct seq_file *seq, const char *metric_name)
{
	size_t metric_name_len = strlen(metric_name);
	int i;

	for (i = 0; ufs_metric_maps[i].name; i++) {
		if (metric_name_len != ufs_metric_maps[i].name_len)
			continue;

		if (strncmp(metric_name, ufs_metric_maps[i].name, metric_name_len) == 0) {
			if (ufs_metric_maps[i].type == VALUE_FUNC)
				seq_printf(seq, "%llu\n", ufs_metric_maps[i].func.value_func());
			else
				ufs_metric_maps[i].func.seq_func(seq);
			return 0;
		}
	}

	io_metrics_print("unknown metric: %s\n", metric_name);
	return -EINVAL;
}

static void update_ufs_metrics(bool is_read, u32 transfer_len, ktime_t elapsed_in_ufs)
{
	int ufs_lat_range = 0;

	if (is_read) {
		atomic64_inc(&ufs_metrics.read_cnt);
		atomic64_add(transfer_len, &ufs_metrics.read_size);
		atomic64_add(elapsed_in_ufs, &ufs_metrics.read_elapse);
	} else {
		atomic64_inc(&ufs_metrics.write_cnt);
		atomic64_add(transfer_len, &ufs_metrics.write_size);
		atomic64_add(elapsed_in_ufs, &ufs_metrics.write_elapse);
	}

	lat_range_check(elapsed_in_ufs, ufs_lat_range);
	if (is_read)
		atomic64_inc(&ufs_metrics_lat_read[ufs_lat_range]);
	else
		atomic64_inc(&ufs_metrics_lat_write[ufs_lat_range]);
}

static void cb_android_vh_ufs_compl_command(void *ignore, struct ufs_hba *hba,
					    struct ufshcd_lrb *lrbp)
{
	ktime_t compl_ts, issue_ts, elapsed_in_ufs;
	u64 slot_ts_ns;
	u32 transfer_len;
	bool is_read;

	if (unlikely(!READ_ONCE(io_metrics_enabled)))
		return;
	if (!lrbp || !lrbp->cmd || !lrbp->ucd_req_ptr)
		return;

	compl_ts = lrbp->compl_time_stamp;
	issue_ts = lrbp->issue_time_stamp;
	if (compl_ts > 0 && issue_ts > 0 && compl_ts >= issue_ts)
		elapsed_in_ufs = compl_ts - issue_ts;
	else
		elapsed_in_ufs = 0;

	slot_ts_ns = compl_ts > 0 ? (u64)compl_ts : ktime_get_ns();

	switch (lrbp->cmd->cmnd[0]) {
	case READ_6:
	case READ_10:
	case READ_16:
		is_read = true;
		break;
	case WRITE_6:
	case WRITE_10:
	case WRITE_16:
		is_read = false;
		break;
	case UNMAP:
		if (unlikely(ufs_compl_command_enabled || READ_ONCE(io_metrics_debug_enabled))) {
			transfer_len = be32_to_cpu(lrbp->ucd_req_ptr->sc.exp_data_transfer_len);
			io_metrics_print("unmap %u bytes cost %lld ns\n",
					 transfer_len, (long long)elapsed_in_ufs);
		}
		return;
	default:
		return;
	}

	transfer_len = be32_to_cpu(lrbp->ucd_req_ptr->sc.exp_data_transfer_len);
#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
	update_iolatency_stats(slot_ts_ns, elapsed_in_ufs, transfer_len, is_read);
#endif
	update_ufs_metrics(is_read, transfer_len, elapsed_in_ufs);
	if (unlikely(ufs_compl_command_enabled || READ_ONCE(io_metrics_debug_enabled)))
		io_metrics_print("%s %u bytes cost %lld ns\n",
				 is_read ? "read" : "write",
				 transfer_len, (long long)elapsed_in_ufs);
}

void ufs_register_tracepoint_probes(void)
{
	int ret;

	ret = register_trace_android_vh_ufs_compl_command(cb_android_vh_ufs_compl_command, NULL);
	if (ret)
		io_metrics_print("register android_vh_ufs_compl_command failed (%d)\n", ret);
	else
		ufs_probe_registered = true;
}

void ufs_unregister_tracepoint_probes(void)
{
	if (ufs_probe_registered) {
		unregister_trace_android_vh_ufs_compl_command(cb_android_vh_ufs_compl_command,
								NULL);
		ufs_probe_registered = false;
	}
}

static int ufs_metrics_proc_show(struct seq_file *seq_filp, void *data)
{
	struct file *file = seq_filp->private;
	const char *file_name;

	if (unlikely(!READ_ONCE(io_metrics_enabled))) {
		seq_printf(seq_filp, "io_metrics_enabled not set to 1:%d\n",
			   READ_ONCE(io_metrics_enabled));
		return 0;
	}

	if (!file)
		return -EINVAL;

	if (!file->f_path.dentry || !file->f_path.dentry->d_parent)
		return -ENOENT;

	file_name = file->f_path.dentry->d_iname;
	if (proc_show_enabled || unlikely(READ_ONCE(io_metrics_debug_enabled))) {
		io_metrics_print("%s(%d) read %s/%s\n",
				 current->comm, current->pid,
				 file->f_path.dentry->d_parent->d_iname,
				 file_name);
	}
	return get_metric_value(seq_filp, file_name);
}

int ufs_metrics_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, ufs_metrics_proc_show, file);
}

#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
static unsigned long long get_100ms_dist(u64 current_time_ns, int lat_idx,
					 bool rw, int window_count)
{
	u64 current_unit = current_time_ns / NS_PER_100MS;
	u64 current_epoch = current_unit / TEN_SECOND_100MS_SIZE;
	int current_slot_idx = current_unit % TEN_SECOND_100MS_SIZE;
	unsigned long long sum = 0;
	int i;

	if (lat_idx < 0 || lat_idx >= LATENCY_DIST_SIZE)
		return 0;

	if (window_count > TEN_SECOND_100MS_SIZE)
		window_count = TEN_SECOND_100MS_SIZE;

	for (i = 0; i < window_count; i++) {
		int slot_idx = current_slot_idx - i;
		u64 expected_epoch = current_epoch;

		if (slot_idx < 0) {
			slot_idx += TEN_SECOND_100MS_SIZE;
			if (!expected_epoch)
				continue;
			expected_epoch--;
		}

		if (atomic64_read(&per_100ms_ufs_metrics[slot_idx].epoch) != expected_epoch)
			continue;

		if (rw)
			sum += atomic64_read(&per_100ms_ufs_metrics[slot_idx].read_dist[lat_idx]);
		else
			sum += atomic64_read(&per_100ms_ufs_metrics[slot_idx].write_dist[lat_idx]);
	}
	return sum;
}

static unsigned long long get_100ms_size(u64 current_time_ns, int lat_idx,
					 bool rw, int window_count)
{
	u64 current_unit = current_time_ns / NS_PER_100MS;
	u64 current_epoch = current_unit / TEN_SECOND_100MS_SIZE;
	int current_slot_idx = current_unit % TEN_SECOND_100MS_SIZE;
	unsigned long long sum = 0;
	int i;

	if (lat_idx < 0 || lat_idx >= LATENCY_DIST_SIZE)
		return 0;

	if (window_count > TEN_SECOND_100MS_SIZE)
		window_count = TEN_SECOND_100MS_SIZE;

	for (i = 0; i < window_count; i++) {
		int slot_idx = current_slot_idx - i;
		u64 expected_epoch = current_epoch;

		if (slot_idx < 0) {
			slot_idx += TEN_SECOND_100MS_SIZE;
			if (!expected_epoch)
				continue;
			expected_epoch--;
		}

		if (atomic64_read(&per_100ms_ufs_metrics[slot_idx].epoch) != expected_epoch)
			continue;

		if (rw)
			sum += atomic64_read(&per_100ms_ufs_metrics[slot_idx].read_sz[lat_idx]);
		else
			sum += atomic64_read(&per_100ms_ufs_metrics[slot_idx].write_sz[lat_idx]);
	}
	return sum >> 20;
}

static void io_dist_stats_show(struct seq_file *seq_filp, int window_count)
{
	u64 now_ns = ktime_get_ns();
	unsigned long long total_size = 0;
	int i;

	for (i = 0; i < LATENCY_DIST_SIZE; i++) {
		seq_printf(seq_filp, "%llu,", get_100ms_dist(now_ns, i, true, window_count));
		total_size += get_100ms_size(now_ns, i, true, window_count);
	}
	seq_printf(seq_filp, "%llu\n", total_size);
}

static int io_dist_stats_500ms_show(struct seq_file *seq_filp, void *data)
{
	io_dist_stats_show(seq_filp, 5);
	return 0;
}

int io_dist_stats_500ms_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_dist_stats_500ms_show, file);
}

static int io_dist_stats_2s_show(struct seq_file *seq_filp, void *data)
{
	io_dist_stats_show(seq_filp, 20);
	return 0;
}

int io_dist_stats_2s_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_dist_stats_2s_show, file);
}

static int io_dist_stats_5s_show(struct seq_file *seq_filp, void *data)
{
	io_dist_stats_show(seq_filp, 50);
	return 0;
}

int io_dist_stats_5s_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_dist_stats_5s_show, file);
}

static int io_latency_stat_show(struct seq_file *seq_filp, void *data)
{
	u64 now_ns = ktime_get_ns();
	int i;

	for (i = 0; i < LATENCY_DIST_SIZE; i++) {
		seq_printf(seq_filp, "%llu, %llu\n",
			   get_100ms_dist(now_ns, i, true, TEN_SECOND_100MS_SIZE),
			   get_100ms_size(now_ns, i, true, TEN_SECOND_100MS_SIZE));
	}

	for (i = 0; i < LATENCY_DIST_SIZE; i++) {
		seq_printf(seq_filp, "%llu, %llu\n",
			   get_100ms_dist(now_ns, i, false, TEN_SECOND_100MS_SIZE),
			   get_100ms_size(now_ns, i, false, TEN_SECOND_100MS_SIZE));
	}

	return 0;
}

int io_latency_stat_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, io_latency_stat_show, file);
}
#endif /* CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS */

void ufs_metrics_reset(void)
{
	int i;

	atomic64_set(&ufs_metrics.read_size, 0);
	atomic64_set(&ufs_metrics.read_cnt, 0);
	atomic64_set(&ufs_metrics.read_elapse, 0);
	atomic64_set(&ufs_metrics.write_size, 0);
	atomic64_set(&ufs_metrics.write_cnt, 0);
	atomic64_set(&ufs_metrics.write_elapse, 0);

	for (i = 0; i <= LAT_500M_TO_MAX; i++) {
		atomic64_set(&ufs_metrics_lat_write[i], 0);
		atomic64_set(&ufs_metrics_lat_read[i], 0);
	}

#ifdef CONFIG_OPLUS_FEATURE_STORAGE_IOLATENCY_STATS
	for (i = 0; i < TEN_SECOND_100MS_SIZE; i++) {
		clear_latency_slot(&per_100ms_ufs_metrics[i]);
		atomic64_set(&per_100ms_ufs_metrics[i].epoch, 0);
	}
#endif
}

void ufs_metrics_init(void)
{
	ufs_metrics_reset();
}
