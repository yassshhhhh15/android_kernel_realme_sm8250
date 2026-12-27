// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cred.h>
#include <linux/oplus_sa_eas.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include "sa_scene.h"
#include "sa_task.h"

#define CREATE_TRACE_POINTS
#include "sa_trace.h"

#define OPLUS_SA_PROC_ROOT	"oplus_scheduler"
#define OPLUS_SA_PROC_DIR	"sched_assist"
#define OPLUS_SA_SCENE_NODE	"sched_assist_scene"

static DEFINE_MUTEX(scene_lock);
static u32 current_scene;

u32 oplus_sa_scene(void)
{
	return READ_ONCE(current_scene);
}

static int sa_scene_show(struct seq_file *m, void *v)
{
	u32 scene;

	mutex_lock(&scene_lock);
	scene = current_scene;
	mutex_unlock(&scene_lock);

	seq_printf(m, "scene=%u\n", scene);
	return 0;
}

static int sa_scene_open(struct inode *inode, struct file *file)
{
	return single_open(file, sa_scene_show, NULL);
}

static ssize_t sa_scene_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	char buf[OPLUS_SA_SCENE_INPUT_LEN];
	u32 input = 0, old_scene;
	int ret;

	if (!sa_system_caller())
		ret = -EPERM;
	else if (!count || count > sizeof(buf))
		ret = -EINVAL;
	else if (copy_from_user(buf, ubuf, count))
		ret = -EFAULT;
	else
		ret = oplus_sa_scene_parse(buf, count, &input);

	/* Keep trace order consistent with updates, including failed writes. */
	mutex_lock(&scene_lock);
	old_scene = current_scene;
	if (!ret)
		WRITE_ONCE(current_scene, oplus_sa_scene_transition(old_scene, input));
	trace_oplus_sa_scene(input, old_scene, current_scene, ret);
	mutex_unlock(&scene_lock);

	if (ret)
		return ret;
	return count;
}

static const struct proc_ops sa_scene_ops = {
	.proc_open = sa_scene_open,
	.proc_read = seq_read,
	.proc_write = sa_scene_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init sa_scene_init(void)
{
	struct proc_dir_entry *sa_root, *sa_dir, *scene_node;
	int ret = -ENOMEM;

	sa_root = proc_mkdir(OPLUS_SA_PROC_ROOT, NULL);
	if (!sa_root)
		return -ENOMEM;

	sa_dir = proc_mkdir(OPLUS_SA_PROC_DIR, sa_root);
	if (!sa_dir)
		goto err_remove_root;

	scene_node = proc_create(OPLUS_SA_SCENE_NODE, 0660, sa_dir,
				 &sa_scene_ops);
	if (!scene_node)
		goto err_remove_dir;
	proc_set_user(scene_node, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	ret = sa_ux_proc_init(sa_dir);
	if (!ret)
		ret = sa_im_proc_init(sa_dir);
	if (!ret)
		ret = sa_impt_proc_init(sa_dir);
	if (!ret)
		return 0;

err_remove_dir:
	proc_remove(sa_dir);
err_remove_root:
	remove_proc_entry(OPLUS_SA_PROC_ROOT, NULL);
	return ret;
}
late_initcall(sa_scene_init);
