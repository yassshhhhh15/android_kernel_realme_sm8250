// SPDX-License-Identifier: GPL-2.0-only
/*
 * Late loading of modules carried in the ramdisk.
 *
 * Some out-of-tree drivers (camera, video codec) need firmware from the vendor
 * partitions, which init mounts long after it has thrown the ramdisk away.
 * Read them into memory while the ramdisk is still there and load them from a
 * kernel thread once /data is mounted, which init does last and before it
 * starts the HALs. Nothing has to be stored on the device for this.
 *
 * /late_modules/modules.list holds one "file.ko [parameters]" per line, in
 * load order. Without that file nothing happens. No failure in here is fatal.
 */
#define pr_fmt(fmt) "late_modules: " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/initrd.h>
#include <linux/jiffies.h>
#include <linux/kernel_read_file.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/magic.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/path.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "internal.h"

#define LATE_DIR		"/late_modules/"
#define LATE_LIST_MAX		SZ_16K
#define LATE_MODULE_MAX		SZ_64M
#define LATE_FAST_POLL		(60 * HZ)
#define LATE_GIVE_UP		(600 * HZ)
#define LATE_DENIED_WAIT	(15 * HZ)

struct late_module {
	struct list_head node;
	void *buf;
	size_t len;
	char *args;
	char name[];
};

static LIST_HEAD(late_modules);

static void late_free(struct late_module *m)
{
	list_del(&m->node);
	vfree(m->buf);
	kfree(m->args);
	kfree(m);
}

/* 1: mounted, 0: not yet, negative: cannot tell */
static int late_data_mounted(void)
{
	struct path path;
	unsigned long magic;
	bool mounted;
	int ret;

	ret = kern_path("/data", LOOKUP_FOLLOW, &path);
	if (ret)
		return ret == -ENOENT ? 0 : ret;
	/* before the mount, /data is a plain directory of the system image */
	mounted = path.dentry == path.mnt->mnt_root;
	magic = path.mnt->mnt_sb->s_magic;
	path_put(&path);
	return mounted && (magic == F2FS_SUPER_MAGIC ||
			   magic == EXT4_SUPER_MAGIC);
}

static bool late_wait_for_data(void)
{
	unsigned long start = jiffies, denied_since = 0;
	bool denied = false;

	for (;;) {
		int ret = late_data_mounted();

		if (ret > 0)
			return true;
		if (ret == 0) {
			denied = false;
		} else if (!denied) {
			denied = true;
			denied_since = jiffies;
		} else if (time_after(jiffies, denied_since + LATE_DENIED_WAIT)) {
			pr_warn("cannot look up /data (%d), going on\n", ret);
			return true;
		}
		if (time_after(jiffies, start + LATE_GIVE_UP))
			return false;
		msleep(time_after(jiffies, start + LATE_FAST_POLL) ? 1000 : 50);
	}
}

static int late_thread(void *unused)
{
	struct late_module *m, *tmp;
	int ok = 0, present = 0, failed = 0;
	bool ready = late_wait_for_data();

	if (!ready)
		pr_warn("/data never mounted, modules not loaded\n");

	list_for_each_entry_safe(m, tmp, &late_modules, node) {
		if (ready) {
			void *buf = m->buf;
			int ret;

			pr_info("loading %s\n", m->name);
			/* the module loader frees the buffer, also on error */
			m->buf = NULL;
			ret = load_module_from_buffer(buf, m->len, m->args);
			if (!ret) {
				ok++;
			} else if (ret == -EEXIST) {
				present++;
			} else {
				failed++;
				pr_err("%s failed: %d\n", m->name, ret);
			}
		}
		late_free(m);
	}
	if (ready)
		pr_info("%d loaded, %d already there, %d failed\n",
			ok, present, failed);
	return 0;
}

static void __init late_read_module(const char *name, const char *args)
{
	size_t size = strlen(name) + 1;
	struct late_module *m;
	ssize_t len;
	char *path;

	m = kzalloc(sizeof(*m) + size, GFP_KERNEL);
	path = kasprintf(GFP_KERNEL, LATE_DIR "%s", name);
	if (!m || !path)
		goto err;
	memcpy(m->name, name, size);
	m->args = kstrdup(args, GFP_KERNEL);
	if (!m->args)
		goto err;

	len = kernel_read_file_from_path(path, 0, &m->buf, LATE_MODULE_MAX,
					 NULL, READING_MODULE);
	if (len <= 0) {
		pr_err("cannot read %s: %zd\n", path, len);
		goto err;
	}
	m->len = len;
	list_add_tail(&m->node, &late_modules);
	kfree(path);
	return;
err:
	kfree(path);
	if (m)
		kfree(m->args);
	kfree(m);
}

static int __init late_modules_init(void)
{
	struct late_module *m, *tmp;
	struct task_struct *t;
	char *list, *line, *p;
	void *buf = NULL;
	ssize_t len;

	wait_for_initramfs();

	len = kernel_read_file_from_path(LATE_DIR "modules.list", 0, &buf,
					 LATE_LIST_MAX, NULL, READING_UNKNOWN);
	if (len <= 0)
		return 0;
	list = kstrndup(buf, len, GFP_KERNEL);
	vfree(buf);
	if (!list)
		return -ENOMEM;

	p = list;
	while ((line = strsep(&p, "\n"))) {
		char *name;

		line = strim(line);
		if (!*line || *line == '#')
			continue;
		name = strsep(&line, " \t");
		late_read_module(name, line ? skip_spaces(line) : "");
	}
	kfree(list);

	if (list_empty(&late_modules))
		return 0;

	t = kthread_run(late_thread, NULL, "late_modules");
	if (!IS_ERR(t))
		return 0;

	list_for_each_entry_safe(m, tmp, &late_modules, node)
		late_free(m);
	return PTR_ERR(t);
}
late_initcall_sync(late_modules_init);
