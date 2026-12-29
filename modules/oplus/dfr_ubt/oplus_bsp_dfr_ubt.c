// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023-2030 Oplus. All rights reserved.
 *
 * Userspace backtrace observer triggered via android_vh_sysrq_crash or
 * platform device binding ("ubt,shutdown" / "ubt,hung_task").
 */

#define pr_fmt(fmt) "oplus_bsp_dfr_ubt: " fmt

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/mm.h>
#include <linux/string.h>
#include <asm/memory.h>
#include <asm/ptrace.h>
#include <trace/hooks/sysrqcrash.h>

#include <soc/oplus/dfr/oplus_bsp_dfr_ubt.h>

#define OPLUS_PATH_NAME_LEN	256
#define OPLUS_HEAD_INFO_LEN	128
#define OPLUS_BT_MAX_DEPTH	16

static const char * const anon_name_array[] = {
	"[null]",
	"[anon]",
	"[heap]",
	"[stack]",
	"[vdso]"
};

enum anon_name_type {
	ANON_NAME_NULL = 0,
	ANON_NAME_ANON,
	ANON_NAME_HEAP,
	ANON_NAME_STACK,
	ANON_NAME_VDSO
};

static int read_remote_vm_locked(struct mm_struct *mm, unsigned long addr,
				 void *buf, int len)
{
	char *dst = buf;
	int total = 0;

	while (len > 0) {
		struct page *page = NULL;
		int bytes, ret, offset;
		void *maddr;

		ret = get_user_pages_remote(mm, addr, 1, 0, &page, NULL);
		if (ret <= 0) {
#ifdef CONFIG_HAVE_IOREMAP_PROT
			struct vm_area_struct *vma = vma_lookup(mm, addr);

			if (!vma || !vma->vm_ops || !vma->vm_ops->access)
				break;
			ret = vma->vm_ops->access(vma, addr, dst, len, 0);
			if (ret <= 0)
				break;
			bytes = ret;
#else
			break;
#endif
		} else {
			offset = addr & (PAGE_SIZE - 1);
			bytes = min_t(int, len, PAGE_SIZE - offset);

			maddr = kmap_local_page(page);
			memcpy(dst, (char *)maddr + offset, bytes);
			kunmap_local(maddr);
			put_page(page);
		}

		len -= bytes;
		dst += bytes;
		addr += bytes;
		total += bytes;
	}

	return total;
}

static void dump_frames(const unsigned long *stack_frames, int frames,
			struct task_struct *task, char *tpath, int size)
{
	int current_frame;

	for (current_frame = 0; current_frame < frames; current_frame++) {
		unsigned long current_pc = stack_frames[current_frame];
		struct vm_area_struct *vma;
		const char *path_p;
		unsigned long long pgoff;

		if (!current_pc)
			continue;

		vma = find_vma(task->mm, current_pc);
		if (!vma)
			continue;

		pgoff = ((loff_t)vma->vm_pgoff) << PAGE_SHIFT;

		if (vma->vm_file) {
			path_p = d_path(&vma->vm_file->f_path, tpath, size);
			if (IS_ERR(path_p))
				path_p = anon_name_array[ANON_NAME_NULL];
		} else if (vma->vm_ops && vma->vm_ops->name) {
			path_p = vma->vm_ops->name(vma);
			if (!path_p)
				path_p = anon_name_array[ANON_NAME_NULL];
		} else if (vma->vm_mm) {
			struct mm_struct *mm = vma->vm_mm;

			if (vma->vm_start <= mm->brk &&
			    vma->vm_end >= mm->start_brk)
				path_p = anon_name_array[ANON_NAME_HEAP];
			else if (vma->vm_start <= mm->start_stack &&
				 vma->vm_end >= mm->start_stack)
				path_p = anon_name_array[ANON_NAME_STACK];
			else if (vma->anon_name)
				path_p = anon_name_array[ANON_NAME_ANON];
			else
				path_p = anon_name_array[ANON_NAME_NULL];
		} else {
			path_p = anon_name_array[ANON_NAME_VDSO];
		}

		printk_deferred(KERN_ERR "ubt: #%d 0x%08llx %s\n",
				current_frame,
				current_pc - vma->vm_start + pgoff, path_p);
	}
}

static int get_stack_frames(struct task_struct *task,
			    unsigned long *stack_frames, int max_frames)
{
	struct pt_regs *user_regs;
	struct vm_area_struct *vma;
	unsigned long stack_start, stack_end;
	unsigned long tmp_fp, tmp_fp_next, tmp_lr;
	unsigned long pc_mask = GENMASK(VA_BITS - 1, 0);
	int index = 0;

	if (max_frames < 2)
		return -EINVAL;

	user_regs = task_pt_regs(task);
	if (!user_mode(user_regs))
		return -EFAULT;

	if (compat_user_mode(user_regs))
		return -EOPNOTSUPP;

	stack_start = user_regs->user_regs.sp;
	vma = vma_lookup(task->mm, stack_start);
	if (!vma)
		return -EFAULT;

	stack_end = vma->vm_end;
	if (stack_end - stack_start < 2 * sizeof(unsigned long))
		return -EFAULT;

	stack_frames[index++] = user_regs->user_regs.pc & pc_mask;
	tmp_lr = user_regs->user_regs.regs[30] & pc_mask;
	stack_frames[index] = tmp_lr >= 4 ? tmp_lr - 4 : 0;
	tmp_fp = user_regs->user_regs.regs[29];

	while (tmp_fp > stack_start &&
	       tmp_fp <= stack_end - 2 * sizeof(unsigned long) &&
	       IS_ALIGNED(tmp_fp, sizeof(unsigned long)) &&
	       index < max_frames - 1) {
		if (read_remote_vm_locked(task->mm, tmp_fp, &tmp_fp_next,
					  sizeof(tmp_fp_next)) !=
		    sizeof(tmp_fp_next))
			return -EFAULT;

		if (read_remote_vm_locked(task->mm, tmp_fp + sizeof(unsigned long),
					  &tmp_lr, sizeof(tmp_lr)) !=
		    sizeof(tmp_lr))
			return -EFAULT;

		if (tmp_fp_next <= tmp_fp)
			break;

		tmp_fp = tmp_fp_next;
		tmp_lr &= pc_mask;
		stack_frames[++index] = tmp_lr >= 4 ? tmp_lr - 4 : 0;
	}

	return index + 1;
}

static void show_user_backtrace(struct task_struct *task)
{
	unsigned long stack_frames[OPLUS_BT_MAX_DEPTH];
	char path_name[OPLUS_PATH_NAME_LEN];
	struct mm_struct *mm;
	int frames;

	mm = get_task_mm(task);
	if (!mm)
		return;

	if (unlikely(!mmap_read_trylock(mm))) {
		mmput_async(mm);
		return;
	}

	frames = get_stack_frames(task, stack_frames, OPLUS_BT_MAX_DEPTH);
	if (frames > 0)
		dump_frames(stack_frames, frames, task, path_name,
			    sizeof(path_name));

	mmap_read_unlock(mm);
	mmput_async(mm);
}

void dump_userspace_backtrace(struct task_struct *task)
{
	char process_info[OPLUS_HEAD_INFO_LEN];
	int str_size;

	if (!in_task()) {
		printk_deferred(KERN_ERR "ubt: atomic context, skipping\n");
		return;
	}

	if (!task || task != task->group_leader)
		return;

	get_task_struct(task);
	str_size = scnprintf(process_info, sizeof(process_info),
			     "name:%s status:%c pid:%d",
			     task->comm,
			     task_state_to_char(task),
			     task_pid_nr(task));

#if IS_ENABLED(CONFIG_SCHED_INFO)
	scnprintf(process_info + str_size, sizeof(process_info) - str_size,
		  " last_sched:%llu", task->sched_info.last_arrival);
#endif
	printk_deferred(KERN_ERR "ubt: %s\n", process_info);

	show_user_backtrace(task);
	put_task_struct(task);
}
EXPORT_SYMBOL_GPL(dump_userspace_backtrace);

static void userspace_backtrace_systrigger(void *unused, void *data)
{
	dump_userspace_backtrace((struct task_struct *)data);
}

static int userspace_backtrace_probe(struct platform_device *pdev)
{
	dev_set_drvdata(&pdev->dev, dump_userspace_backtrace);
	return 0;
}

static void userspace_backtrace_remove(struct platform_device *pdev)
{
	dev_set_drvdata(&pdev->dev, NULL);
}

static const struct platform_device_id userspace_backtrace_id_table[] = {
	{ "ubt,shutdown", 0 },
	{ "ubt,hung_task", 0 },
	{ },
};
MODULE_DEVICE_TABLE(platform, userspace_backtrace_id_table);

static struct platform_driver userspace_backtrace_driver = {
	.probe		= userspace_backtrace_probe,
	.remove		= userspace_backtrace_remove,
	.driver		= {
		.name	= "userspace_backtrace",
	},
	.id_table	= userspace_backtrace_id_table,
};

static int __init userspace_backtrace_init(void)
{
	int ret;

	ret = platform_driver_register(&userspace_backtrace_driver);
	if (ret) {
		pr_err("platform_driver_register failed: %d\n", ret);
		return ret;
	}

	ret = register_trace_android_vh_sysrq_crash(
		userspace_backtrace_systrigger, NULL);
	if (ret) {
		pr_err("register_trace_android_vh_sysrq_crash failed: %d\n",
		       ret);
		platform_driver_unregister(&userspace_backtrace_driver);
		return ret;
	}

	pr_info("installed\n");
	return 0;
}

static void __exit userspace_backtrace_exit(void)
{
	unregister_trace_android_vh_sysrq_crash(
		userspace_backtrace_systrigger, NULL);
	platform_driver_unregister(&userspace_backtrace_driver);
	pr_info("removed\n");
}

module_init(userspace_backtrace_init);
module_exit(userspace_backtrace_exit);

MODULE_DESCRIPTION("OPLUS userspace backtrace observer");
MODULE_LICENSE("GPL");
