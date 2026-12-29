// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#define pr_fmt(fmt) "mm_kevent_fb: " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <soc/oplus/system/oplus_mm_kevent_fb.h>

#include "oplus_mm_kevent.h"

#define MM_FB_VERSION			"1.0.2"
#define MM_KEVENT_LIST_MAX		200
#define CAUSENAME_SIZE			128
#define FB_LEVEL_VALUE_MAX_LEN		8
#define RELATION_EVENT_LIMIT_NUM	7
#define MM_FB_EVENTID_LEN		5
#define MM_FB_HAL_LIMIT			(300 * 1000)
#define IS_DIGITAL(x)			(((x) >= '0') && ((x) <= '9'))

static void mm_fb_kevent_upload_jobs(struct work_struct *work);

static LIST_HEAD(mm_kevent_list);
static DEFINE_MUTEX(mm_kevent_list_lock);
static DEFINE_MUTEX(mm_kevent_lock);
static DEFINE_SPINLOCK(fid_lock);
static DECLARE_DELAYED_WORK(mm_kevent_upload_work_thread,
			    mm_fb_kevent_upload_jobs);

static struct workqueue_struct *mm_kevent_wq;
static struct proc_dir_entry *mm_fb_entry;
static struct proc_dir_entry *adsp_crash_cause_entry;
static int mm_kevent_len;
static bool mm_fb_init;
static char fid[CAUSENAME_SIZE] = "12345678";

static const char level_tag[FB_LEVEL_MAX][FB_LEVEL_VALUE_MAX_LEN] = {
	"none", "low", "high", "error", "fatal", "test"
};

struct limit_upload_frq {
	unsigned int last_id;
	ktime_t last_time;
};

static struct limit_upload_frq g_limit;

struct mm_kevent {
	struct list_head head;
	enum OPLUS_MM_DIRVER_FB_EVENT_MODULE module;
	unsigned int event_id;
	unsigned int level;
	struct mutex lock;
	int count;
	int count_total;
	u32 count_limit;
	int rate_limit_ms;
	ktime_t first;
	ktime_t last;
	ktime_t last_upload;
	struct delayed_work dwork;
	char *payload;
	char name[];
};

struct relation_event_limit {
	unsigned int fst_id;
	ktime_t fst_time;
	unsigned int limit_ms;
	unsigned int limit_id[RELATION_EVENT_LIMIT_NUM];
};

static struct relation_event_limit g_relate[] = {
	{ 10001, 0, 2500, { 10003, 10004, 10008, 10041, 10042, 10046, 10047 } },
	{ 10003, 0, 1000, { 10008, 10046, 0, 0, 0, 0, 0 } },
	{ 10046, 0, 1000, { 10008, 0, 0, 0, 0, 0, 0 } },
};

static void record_relation_first_event(unsigned int id)
{
	size_t lp;

	for (lp = 0; lp < ARRAY_SIZE(g_relate); lp++) {
		if (id == g_relate[lp].fst_id)
			WRITE_ONCE(g_relate[lp].fst_time, ktime_get());
	}
}

static bool is_relation_event_limit(unsigned int id)
{
	size_t lp;
	int offset;
	ktime_t fst_time;

	for (lp = 0; lp < ARRAY_SIZE(g_relate); lp++) {
		fst_time = READ_ONCE(g_relate[lp].fst_time);
		if (fst_time == 0)
			continue;
		for (offset = 0; offset < RELATION_EVENT_LIMIT_NUM; offset++) {
			if (g_relate[lp].limit_id[offset] == 0)
				break;
			if (id == g_relate[lp].limit_id[offset] &&
			    ktime_before(ktime_get(),
					 ktime_add_ms(fst_time, g_relate[lp].limit_ms)))
				return true;
		}
	}

	return false;
}

static unsigned int bkdr_hash(const char *str, unsigned int len)
{
	unsigned int seed = 131;
	unsigned int hash = 0;
	unsigned int i;

	if (!str)
		return 0;

	for (i = 0; i < len; str++, i++)
		hash = (hash * seed) + (unsigned char)(*str);

	return hash;
}

static void calc_fid(const char *str, char *out, size_t out_len)
{
	char hash_src[MAX_PAYLOAD_DATASIZE];
	unsigned long flags;
	unsigned int hashid;
	u64 rdm;
	ktime_t t;

	t = ktime_get();
	rdm = get_random_u64();
	snprintf(hash_src, sizeof(hash_src), "%llu %lld %s", rdm, t, str);
	hashid = bkdr_hash(hash_src, strlen(hash_src));

	snprintf(out, out_len, "%u", hashid);
	spin_lock_irqsave(&fid_lock, flags);
	strscpy(fid, out, sizeof(fid));
	spin_unlock_irqrestore(&fid_lock, flags);

	pr_info("%s: fid=%u\n", __func__, hashid);
}

static int upload_mm_fb_kevent(unsigned int event_id, const unsigned char *payload)
{
	struct mm_kevent_packet *user_msg_info;
	char event_id_str[MAX_PAYLOAD_EVENTID] = {0};
	void *buffer;
	size_t len, size;
	int ret = 0;

	if (!payload)
		return -EINVAL;

	len = strnlen((const char *)payload, MAX_PAYLOAD_DATASIZE);
	if (len >= MAX_PAYLOAD_DATASIZE - 1) {
		pr_warn("payload len=%zu exceeds max %d\n", len, MAX_PAYLOAD_DATASIZE - 2);
		return -EINVAL;
	}

	size = sizeof(*user_msg_info) + len + 1;
	mutex_lock(&mm_kevent_lock);

	buffer = kzalloc(size, GFP_KERNEL);
	if (!buffer) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	user_msg_info = buffer;
	user_msg_info->type = 1;
	strscpy(user_msg_info->tag, ATLAS_FB_EVENT, sizeof(user_msg_info->tag));
	snprintf(event_id_str, sizeof(event_id_str), "%u", event_id);
	strscpy(user_msg_info->event_id, event_id_str, sizeof(user_msg_info->event_id));
	user_msg_info->len = len + 1;
	memcpy(user_msg_info->data, payload, len);
	user_msg_info->data[len] = '\0';

	mm_fb_kevent_send_to_user(user_msg_info);
	kfree(buffer);
	record_relation_first_event(event_id);

out_unlock:
	mutex_unlock(&mm_kevent_lock);
	return ret;
}

static void mm_fb_kevent_upload_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct mm_kevent *new_kevent = container_of(dwork, struct mm_kevent, dwork);
	struct mm_kevent *kevent = NULL;
	struct mm_kevent *iter;
	bool found = false;
	bool overflow = false;
	unsigned char payload[MAX_PAYLOAD_DATASIZE] = "";
	int cnt = 0;

	mutex_lock(&mm_kevent_list_lock);
	list_for_each_entry(iter, &mm_kevent_list, head) {
		if (!strcmp(iter->name, new_kevent->name)) {
			kevent = iter;
			found = true;
			break;
		}
	}

	if (!found) {
		if (mm_kevent_len >= MM_KEVENT_LIST_MAX) {
			overflow = true;
			if (new_kevent->module == OPLUS_MM_DIRVER_FB_EVENT_AUDIO) {
				cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
						 "fb_level@@%s$$", level_tag[new_kevent->level]);
				cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
						 "func@@%s$$", new_kevent->name);
				cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
						 "%s", new_kevent->payload ?
						 new_kevent->payload : "NULL");
			} else {
				scnprintf(payload, sizeof(payload), "MSG@@%s", new_kevent->name);
			}
		} else {
			new_kevent->count = 1;
			new_kevent->count_total = 1;
			list_add_tail(&new_kevent->head, &mm_kevent_list);
			mm_kevent_len++;
			new_kevent = NULL;
		}
	} else {
		mutex_lock(&kevent->lock);
		kevent->count++;
		kevent->count_total++;
		kevent->last = new_kevent->first;
		kfree(kevent->payload);
		kevent->payload = new_kevent->payload;
		new_kevent->payload = NULL;
		mutex_unlock(&kevent->lock);
	}
	mutex_unlock(&mm_kevent_list_lock);

	if (overflow) {
		pr_err("mm_kevent list limit (%d) reached\n", MM_KEVENT_LIST_MAX);
		upload_mm_fb_kevent(new_kevent->event_id, payload);
	}

	mm_fb_kevent_upload_jobs(NULL);

	if (new_kevent) {
		kfree(new_kevent->payload);
		mutex_destroy(&new_kevent->lock);
		kfree(new_kevent);
	}
}

static void mm_fb_kevent_upload_jobs(struct work_struct *work)
{
	struct mm_kevent *kevent;
	unsigned char payload[MAX_PAYLOAD_DATASIZE];
	bool has_pending = false;
	int cnt;

	mutex_lock(&mm_kevent_list_lock);
	list_for_each_entry(kevent, &mm_kevent_list, head) {
		bool should_send = false;
		unsigned int ev_id;

		mutex_lock(&kevent->lock);
		if (!kevent->count || ktime_before(kevent->last, kevent->last_upload)) {
			mutex_unlock(&kevent->lock);
			continue;
		}

		if (kevent->count_limit &&
		    (kevent->count_total % kevent->count_limit == 0)) {
			kevent->count_limit <<= 1;
			if (kevent->count_limit > 4096)
				kevent->count_limit = 4096;
			should_send = true;
		} else if (kevent->rate_limit_ms &&
			   !ktime_before(ktime_get(),
					 ktime_add_ms(kevent->last_upload,
						      kevent->rate_limit_ms))) {
			should_send = true;
		}

		if (!should_send) {
			has_pending = true;
			mutex_unlock(&kevent->lock);
			continue;
		}

		cnt = 0;
		payload[0] = '\0';
		if (kevent->module == OPLUS_MM_DIRVER_FB_EVENT_AUDIO) {
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "fb_level@@%s$$", level_tag[kevent->level]);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "func@@%s$$", kevent->name);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "CT@@%d$$", kevent->count);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "%s", kevent->payload ? kevent->payload : "NULL");
		} else {
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "EventName@@%s$$", kevent->name);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "CT@@%d$$", kevent->count);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "FT@@%lld$$", ktime_to_ms(kevent->first) / 1000);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "ET@@%lld$$", ktime_to_ms(kevent->last) / 1000);
			cnt += scnprintf(payload + cnt, sizeof(payload) - cnt,
					 "MSG@@%s", kevent->payload ? kevent->payload : "NULL");
		}

		kfree(kevent->payload);
		kevent->payload = NULL;
		kevent->count = 0;
		kevent->last_upload = ktime_get();
		ev_id = kevent->event_id;
		mutex_unlock(&kevent->lock);

		upload_mm_fb_kevent(ev_id, payload);
	}
	mutex_unlock(&mm_kevent_list_lock);

	/* Re-arm only while unsent events are deferred; never wake CPU when idle. */
	if (has_pending && READ_ONCE(mm_fb_init) && mm_kevent_wq)
		mod_delayed_work(mm_kevent_wq, &mm_kevent_upload_work_thread,
				 60 * 60 * HZ);
}

static void mm_fb_kevent_upload_recv_user(int type, int flags, char *data)
{
	pr_info("recv user type=0x%x, flags=0x%x, data=%s\n", type, flags, data);
}

/* Can be called from atomic context */
int upload_mm_fb_kevent_limit(mm_fb_param *param)
{
	struct mm_kevent *kevent;
	char buf[MAX_PAYLOAD_DATASIZE];
	char local_fid[CAUSENAME_SIZE];
	size_t fn_ln_len;
	size_t payload_len;
	unsigned int delay_s;
	ktime_t now;

	if (!READ_ONCE(mm_fb_init) || !mm_kevent_wq || !param) {
		pr_err("%s: not initialized or null param\n", __func__);
		return -EINVAL;
	}

	if (param->level != FB_FATAL && param->level != FB_TEST &&
	    is_relation_event_limit(param->event_id)) {
		pr_info("%s: relation event suppressed: %u\n",
			__func__, param->event_id);
		return -EINVAL;
	}

	fn_ln_len = strnlen(param->fn_ln, sizeof(param->fn_ln));
	kevent = kzalloc(sizeof(*kevent) + fn_ln_len + 1, GFP_ATOMIC);
	if (!kevent)
		return -ENOMEM;

	now = ktime_get();
	kevent->module = param->module;
	kevent->event_id = param->event_id;
	kevent->level = (param->level >= FB_LEVEL_MAX) ? FB_ERROR : param->level;
	kevent->count_limit = 1;
	kevent->last_upload = now;
	kevent->first = now;
	kevent->last = now;
	kevent->rate_limit_ms = param->limit_ms;
	memcpy(kevent->name, param->fn_ln, fn_ln_len);
	kevent->name[fn_ln_len] = '\0';

	payload_len = strnlen(param->payload, sizeof(param->payload));
	if (param->event_id == OPLUS_AUDIO_EVENTID_ADSP_CRASH) {
		calc_fid(param->payload, local_fid, sizeof(local_fid));
		scnprintf(buf, sizeof(buf), "EventField@@%s$$%.*s",
			  local_fid, (int)payload_len, param->payload);
		kevent->payload = kstrdup(buf, GFP_ATOMIC);
	} else {
		kevent->payload = kmemdup_nul(param->payload, payload_len, GFP_ATOMIC);
	}

	if (!kevent->payload) {
		kfree(kevent);
		return -ENOMEM;
	}

	mutex_init(&kevent->lock);
	INIT_DELAYED_WORK(&kevent->dwork, mm_fb_kevent_upload_work);

	delay_s = min_t(unsigned int, param->delay_s, FEEDBACK_DELAY_MAX_3600S);
	queue_delayed_work(mm_kevent_wq, &kevent->dwork, delay_s * HZ);
	pr_info("%s: event_id=%u, delay_s=%u\n", __func__, param->event_id, delay_s);

	return 0;
}
EXPORT_SYMBOL(upload_mm_fb_kevent_limit);

/* Must be called from sleepable context */
int upload_mm_fb_kevent_to_atlas_limit(unsigned int event_id,
				       unsigned char *payload, int limit_ms)
{
	struct mm_kevent_packet *user_msg_info;
	char event_id_str[MAX_PAYLOAD_EVENTID] = {0};
	void *buffer;
	size_t len, size;
	int ret = 0;

	if (!READ_ONCE(mm_fb_init) || !payload) {
		pr_err("%s: not initialized or null payload\n", __func__);
		return -EINVAL;
	}

	if (is_relation_event_limit(event_id)) {
		pr_info("%s: relation event suppressed: %u\n",
			__func__, event_id);
		return -EINVAL;
	}

	len = strnlen((const char *)payload, MAX_PAYLOAD_DATASIZE);
	if (len >= MAX_PAYLOAD_DATASIZE - 1) {
		pr_warn("payload len=%zu exceeds max %d\n", len, MAX_PAYLOAD_DATASIZE - 2);
		return -EINVAL;
	}

	mutex_lock(&mm_kevent_lock);

	if (limit_ms > 0 && g_limit.last_id == event_id &&
	    ktime_before(ktime_get(), ktime_add_ms(g_limit.last_time, limit_ms))) {
		pr_info("upload event_id=%u rate limited (%d ms)\n",
			event_id, limit_ms);
		ret = -EBUSY;
		goto out_unlock;
	}

	size = sizeof(*user_msg_info) + len + 1;
	buffer = kzalloc(size, GFP_KERNEL);
	if (!buffer) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	user_msg_info = buffer;
	user_msg_info->type = 1;
	strscpy(user_msg_info->tag, ATLAS_FB_EVENT, sizeof(user_msg_info->tag));
	snprintf(event_id_str, sizeof(event_id_str), "%u", event_id);
	strscpy(user_msg_info->event_id, event_id_str, sizeof(user_msg_info->event_id));
	user_msg_info->len = len + 1;
	memcpy(user_msg_info->data, payload, len);
	user_msg_info->data[len] = '\0';

	pr_info("type=%d, tag=%s, event_id=%s, len=%zu\n",
		user_msg_info->type, user_msg_info->tag,
		user_msg_info->event_id, user_msg_info->len);
	mm_fb_kevent_send_to_user(user_msg_info);
	kfree(buffer);

	g_limit.last_id = event_id;
	g_limit.last_time = ktime_get();
	record_relation_first_event(event_id);

out_unlock:
	mutex_unlock(&mm_kevent_lock);
	return ret;
}
EXPORT_SYMBOL(upload_mm_fb_kevent_to_atlas_limit);

enum {
	TAG_ID = 0,
	TAG_LEVEL,
	TAG_DELAY,
	TAG_LIMIT,
	TAG_FN_LN,
	TAG_MAX
};

static ssize_t mm_fb_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *lo)
{
	mm_fb_param param;
	char *r_buf;
	char *p1, *p2;
	unsigned int tags[TAG_MAX] = {0};
	unsigned int tag_num = 0;
	char tag_fn_ln[MAX_FUNC_LINE_SIZE] = {0};
	size_t fn_ln_len = 0;
	size_t copy_len;
	size_t offset;
	size_t len;
	int idx;

	if (!READ_ONCE(mm_fb_init)) {
		pr_err("%s: not initialized\n", __func__);
		return -ENODEV;
	}

	if (!count)
		return 0;

	r_buf = kzalloc(MAX_PAYLOAD_DATASIZE, GFP_KERNEL);
	if (!r_buf)
		return -ENOMEM;

	copy_len = min(count, (size_t)MAX_PAYLOAD_DATASIZE - 1);
	if (copy_from_user(r_buf, buf, copy_len)) {
		kfree(r_buf);
		return -EFAULT;
	}
	r_buf[copy_len] = '\0';
	len = strlen(r_buf);

	/* new format: "#event_id:level:delay:limit:func-line#payload info" */
	if (r_buf[0] == '#') {
		p1 = r_buf + 1;
		p2 = strchr(p1, '#');
		if (!p2 || (size_t)(p2 - r_buf + 1) > len) {
			pr_info("invalid format, need #event_id:level:delay:limit:func-line#\n");
			goto exit;
		}
		offset = (size_t)(p2 - r_buf + 1);

		while (p1 < p2 && tag_num < TAG_MAX) {
			if (tag_num == TAG_FN_LN) {
				fn_ln_len = min((size_t)(p2 - p1),
						(size_t)MAX_FUNC_LINE_SIZE - 1);
				memcpy(tag_fn_ln, p1, fn_ln_len);
				tag_fn_ln[fn_ln_len] = '\0';
				break;
			}
			if (IS_DIGITAL(*p1)) {
				tags[tag_num] = tags[tag_num] * 10 + (*p1 - '0');
			} else if (*p1 == ':') {
				tag_num++;
			} else {
				pr_info("invalid format, need #event_id:level:delay:limit:func-line#\n");
				goto exit;
			}
			p1++;
		}

		if (tag_num != TAG_FN_LN) {
			pr_info("invalid format, need #event_id:level:delay:limit:func-line#\n");
			goto exit;
		}
		if (tags[TAG_ID] < OPLUS_AUDIO_EVENTID_ADSP_CRASH ||
		    tags[TAG_ID] > OPLUS_MM_EVENTID_MAX) {
			pr_info("event_id=%u invalid\n", tags[TAG_ID]);
			goto exit;
		}
		if (tags[TAG_LEVEL] >= FB_LEVEL_MAX)
			tags[TAG_LEVEL] = FB_ERROR;
		if (tags[TAG_LIMIT] == 0)
			tags[TAG_LIMIT] = MM_FB_HAL_LIMIT;

		memset(&param, 0, sizeof(param));
		param.module = OPLUS_MM_DIRVER_FB_EVENT_AUDIO;
		param.event_id = tags[TAG_ID];
		param.level = tags[TAG_LEVEL];
		param.delay_s = tags[TAG_DELAY];
		param.limit_ms = tags[TAG_LIMIT] * 1000;
		strscpy(param.fn_ln, tag_fn_ln, sizeof(param.fn_ln));
		strscpy(param.payload, r_buf + offset, sizeof(param.payload));
		upload_mm_fb_kevent_limit(&param);
	} else {
		/* old format: "event_id:payload info" */
		if (len < MM_FB_EVENTID_LEN + 1) {
			pr_info("invalid format, too short\n");
			goto exit;
		}
		for (idx = 0; idx < MM_FB_EVENTID_LEN; idx++) {
			if (!IS_DIGITAL(r_buf[idx])) {
				pr_info("invalid event_id\n");
				goto exit;
			}
			tags[TAG_ID] = tags[TAG_ID] * 10 + (r_buf[idx] - '0');
		}
		if (r_buf[MM_FB_EVENTID_LEN] != ':') {
			pr_info("invalid format, need event_id:\n");
			goto exit;
		}
		upload_mm_fb_kevent_to_atlas_limit(tags[TAG_ID],
						   (unsigned char *)(r_buf + MM_FB_EVENTID_LEN + 1),
						   MM_FB_HAL_LIMIT);
	}

exit:
	kfree(r_buf);
	return count;
}

static ssize_t mm_fb_read(struct file *file, char __user *buf,
			  size_t count, loff_t *ppos)
{
	if (!READ_ONCE(mm_fb_init))
		return -ENODEV;

	return 0;
}

static const struct proc_ops mm_fb_fops = {
	.proc_write	= mm_fb_write,
	.proc_read	= mm_fb_read,
	.proc_open	= simple_open,
	.proc_lseek	= noop_llseek,
};

static ssize_t adsp_crash_cause_read(struct file *file, char __user *buf,
				     size_t count, loff_t *off)
{
	char page[CAUSENAME_SIZE];
	unsigned long flags;
	ssize_t len;

	spin_lock_irqsave(&fid_lock, flags);
	len = strscpy(page, fid, sizeof(page));
	spin_unlock_irqrestore(&fid_lock, flags);
	if (len < 0)
		len = sizeof(page) - 1;

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops adsp_crash_cause_fops = {
	.proc_read	= adsp_crash_cause_read,
	.proc_open	= simple_open,
	.proc_lseek	= default_llseek,
};

int mm_fb_kevent_init(void)
{
	int ret;

	mm_kevent_wq = alloc_workqueue("mm_kevent_wq", WQ_FREEZABLE | WQ_UNBOUND, 1);
	if (!mm_kevent_wq)
		return -ENOMEM;

	mm_fb_kevent_set_recv_user(mm_fb_kevent_upload_recv_user);

	g_limit.last_id = 0xFFFFFFFF;
	g_limit.last_time = 0;

	mm_fb_entry = proc_create_data("mm_fb", 0664, NULL, &mm_fb_fops, NULL);
	if (!mm_fb_entry) {
		pr_err("failed to create mm_fb node\n");
		ret = -ENOMEM;
		goto err_clear_cb;
	}

	adsp_crash_cause_entry = proc_create_data("adsp_crash_cause", 0664, NULL,
						  &adsp_crash_cause_fops, NULL);
	if (!adsp_crash_cause_entry) {
		pr_err("failed to create adsp_crash_cause node\n");
		ret = -ENOMEM;
		goto err_remove_mm_fb;
	}

	WRITE_ONCE(mm_fb_init, true);
	pr_info("init success, version:%s\n", MM_FB_VERSION);
	return 0;

err_remove_mm_fb:
	proc_remove(mm_fb_entry);
	mm_fb_entry = NULL;
err_clear_cb:
	mm_fb_kevent_set_recv_user(NULL);
	destroy_workqueue(mm_kevent_wq);
	mm_kevent_wq = NULL;
	return ret;
}

void mm_fb_kevent_deinit(void)
{
	struct mm_kevent *kevent, *tmp;

	WRITE_ONCE(mm_fb_init, false);

	proc_remove(adsp_crash_cause_entry);
	adsp_crash_cause_entry = NULL;
	proc_remove(mm_fb_entry);
	mm_fb_entry = NULL;

	cancel_delayed_work_sync(&mm_kevent_upload_work_thread);
	if (mm_kevent_wq) {
		destroy_workqueue(mm_kevent_wq);
		mm_kevent_wq = NULL;
	}

	mutex_lock(&mm_kevent_list_lock);
	list_for_each_entry_safe(kevent, tmp, &mm_kevent_list, head) {
		list_del(&kevent->head);
		kfree(kevent->payload);
		mutex_destroy(&kevent->lock);
		kfree(kevent);
	}
	mm_kevent_len = 0;
	mutex_unlock(&mm_kevent_list_lock);

	mm_fb_kevent_set_recv_user(NULL);
	pr_info("deinit\n");
}

module_init(mm_fb_kevent_init);
module_exit(mm_fb_kevent_deinit);

MODULE_DESCRIPTION("OPLUS multimedia kevent feedback driver");
MODULE_VERSION(MM_FB_VERSION);
MODULE_LICENSE("GPL");
