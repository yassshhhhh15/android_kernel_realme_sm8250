#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/bpf.h>
#include <linux/bpf_verifier.h>
#include <linux/cpumask.h>
#include <linux/mmu_context.h>
#include <linux/jump_label.h>
#include "sched.h"
#include <trace/hooks/sched.h>
#include "hmbird_II.h"
#include "hmbird_II_export.h"
#include "hmbird_II_freqgov.h"
#include "hmbird_II_shadow_tick.h"
#include "../hmbird_minidump.h"
#include "hmbird_common.h"
#include "../hmbird_dfx.h"
#include <linux/sched/ext.h>
#include <linux/sched/task.h>
#include <linux/kthread.h>
#include <linux/workqueue.h>
#include <linux/random.h>
#include <trace/hooks/sched.h>
#include <trace/events/task.h>
#if IS_ENABLED(CONFIG_CPU_IDLE_GOV_QCOM_LPM)
#include "trace-qcom-lpm.h"
#endif
#include <linux/preempt.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include "trace_hmbird_II.h"
#include "../hmbird_kfunc.h"

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("OPLUS KERNEL III TEAM");
MODULE_VERSION("1.0");
#define wlog(fmt, ...)	pr_err(fmt, ##__VA_ARGS__)

enum scx_ops_enable_state {
	SCX_OPS_ENABLING,
	SCX_OPS_ENABLED,
	SCX_OPS_DISABLING,
	SCX_OPS_DISABLED,
};
extern enum hmbird_switch_reason_type sw_reason;
extern struct md_info_t *md_info;

#define MAX_STATE 10
const int scx2hmbird_state[MAX_STATE] = {1, 4, 2, 0, 3, 5, 6, 7, 8, 9};

static atomic_t hb_ops_enable_state_var = ATOMIC_INIT(SCX_OPS_DISABLED);
atomic_t __hb_ops_enabled = ATOMIC_INIT(0);
unsigned int hmbird_enable = 0;
DEFINE_PER_CPU(u64, hb_lpm_disallow_jiffies);

#define addr_stop_sched_class	(&stop_sched_class)
#define addr_dl_sched_class	(&dl_sched_class)
#define addr_rt_sched_class	(&rt_sched_class)
#define addr_fair_sched_class	(&fair_sched_class)
#define addr_ext_sched_class	(&ext_sched_class)
#define addr_dl_server_stop	dl_server_stop

int hmbird_prepare_and_check(void)
{
	return 0;
}

static int __hmbird_update_ux_state_locked(struct task_struct *p, int ux_state)
{
	struct rq *rq;
	struct rq_flags rf;
	int orig_ux_state = oplus_get_ux_state(p) & SCHED_ASSIST_UX_MASK;

	if (!scx_enabled())
		return 1;

	rq = task_rq_lock(p, &rf);
	if (!scx_enabled() || !task_on_rq_queued(p) || p->on_cpu ||
	    (p->flags & PF_EXITING)) {
		task_rq_unlock(rq, p, &rf);
		return 1;
	}

	update_rq_clock(rq);
	deactivate_task(rq, p, 0);
	activate_task(rq, p, 0);
	task_rq_unlock(rq, p, &rf);

	scx_trace_printk("runnable task[%s] "
			"orig ux_state[%d] -> new ux_state[%d]\n",
			p->comm, orig_ux_state, ux_state);
	return 0;
}

static inline void hb_log_not_scx_exclusive(struct task_struct *p)
{
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
		hmbird_II_output_systrace("C|9999|not_scx_exclusive|%d\n", p ? p->pid : -1);
}

static inline void hb_log_not_scx_early(struct task_struct *p)
{
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
		hmbird_II_output_systrace("C|9999|not_scx_early|%d\n", p ? p->pid : -1);
}

static inline bool hb_is_manager_task(struct task_struct *p)
{
	pid_t mgr_pid = hmbird_get_manager_pid();

	return mgr_pid > 0 && task_tgid_nr(p) == mgr_pid;
}

static inline bool hb_task_should_scx(struct task_struct *p)
{
	int state;
	int prio_type;

	if (!atomic_read(&__hb_ops_enabled)) {
		hb_log_not_scx_early(p);
		return false;
	}

	state = atomic_read(&hb_ops_enable_state_var);
	if (unlikely(state == SCX_OPS_DISABLING)) {
		return false;
	}

	if (!p) {
		hb_log_not_scx_exclusive(p);
		return false;
	}

	prio_type = task_prio_type(p);
	if (prio_type == TASK_STOP_CLASS || prio_type == TASK_DL_CLASS) {
		hb_log_not_scx_exclusive(p);
		return false;
	}

	if (hb_is_scx_helper_task(p) || hb_is_manager_task(p)) {
		hb_log_not_scx_exclusive(p);
		return false;
	}

	return true;
}

void hmbird_state_systrace_c(void)
{
	int scx_ops_state, hmbird_state;

	scx_ops_state = atomic_read(&hb_ops_enable_state_var);
	if (scx_ops_state < 0 && scx_ops_state >= MAX_STATE) {
		return;
	}
	hmbird_state = scx2hmbird_state[scx_ops_state];

	hmbird_II_output_systrace("C|9999|hmbird_state|%d\n", hmbird_state);
}

/*
 * Fix fair_server/ext_server zombie on 6.18: on_dl_rq && !dl_server_active
 * after REPLENISH leaves server on DL tree while dl_server_stop() is a nop.
 */
#define HMBIRD_ZOMBIE_RESCUE_TICK_INTERVAL 500

static DEFINE_PER_CPU(unsigned int, zombie_rescue_tick);

static bool hmbird_dl_se_zombie_hint(struct sched_dl_entity *dl_se)
{
	return dl_se->dl_server && !dl_server_active(dl_se) &&
	       !RB_EMPTY_NODE(&dl_se->rb_node);
}

static bool hmbird_rq_may_have_zombie(struct rq *rq)
{
	return hmbird_dl_se_zombie_hint(&rq->fair_server) ||
	       hmbird_dl_se_zombie_hint(&rq->ext_server);
}

static void hmbird_fixup_dl_server_zombie(struct rq *rq,
					  struct sched_dl_entity *dl_se,
					  bool has_work, const char *where)
{
	if (!dl_se->dl_server || dl_se->dl_server_active ||
	    RB_EMPTY_NODE(&dl_se->rb_node))
		return;

	pr_info("hmbird_II: %s rq[%d] zombie fixup has_work=%d dl_stop=%d\n",
		where, rq->cpu, has_work, !has_work);

	dl_se->dl_server_active = 1;
	if (!has_work)
		addr_dl_server_stop(dl_se);
}

static void hmbird_rescue_rq_dl_servers_locked(struct rq *rq)
{
	hmbird_fixup_dl_server_zombie(rq, &rq->fair_server,
				    rq->cfs.h_nr_queued > 0,
				    "hmbird_rescue:fair_server");
	hmbird_fixup_dl_server_zombie(rq, &rq->ext_server,
				      rq->scx.nr_running > 0,
				      "hmbird_rescue:ext_server");
}

static void hmbird_rescue_rq_dl_servers(struct rq *rq)
{
	struct rq_flags rf;

	rq_lock_irqsave(rq, &rf);
	hmbird_rescue_rq_dl_servers_locked(rq);
	rq_unlock_irqrestore(rq, &rf);
}

void hmbird_tick_rescue_dl_servers(struct rq *rq)
{
	unsigned int t = this_cpu_inc_return(zombie_rescue_tick);

	if (t < HMBIRD_ZOMBIE_RESCUE_TICK_INTERVAL)
		return;

	this_cpu_write(zombie_rescue_tick, 0);
	if (!hmbird_rq_may_have_zombie(rq))
		return;

	hmbird_rescue_rq_dl_servers(rq);
}

static void hmbird_rescue_all_dl_servers(void)
{
	int cpu;
	struct rq *rq;
	struct rq_flags rf;

	for_each_possible_cpu(cpu) {
		rq = cpu_rq(cpu);
		rq_lock_irqsave(rq, &rf);
		hmbird_rescue_rq_dl_servers_locked(rq);
		rq_unlock_irqrestore(rq, &rf);
	}
}

static void android_vh_scx_ops_enable_state(void *unused, int state)
{
	atomic_xchg(&hb_ops_enable_state_var, state);

	if (state == SCX_OPS_DISABLING) {
		hmbird_rescue_all_dl_servers();
		hb_scx_helper_slot_clear(HB_SCX_HELPER_SCHED_EXT);
	}

	pr_info("hmbird_II: scx_ops_enable_state = %d\n", atomic_read(&hb_ops_enable_state_var));
	if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
		hmbird_state_systrace_c();

	if (state >= 0 && state < MAX_STATE) {
		sw_update(1, scx2hmbird_state[state], HMBIRD_SWITCH_NORMAL);
	}
}

static void android_vh_scx_enabled(void *unused, int enabled)
{
	atomic_xchg(&__hb_ops_enabled, enabled);
	pr_info("hmbird_II: scx %s\n", atomic_read(&__hb_ops_enabled) ? "enabled" : "disabled");
	sw_update(1, enabled ? HMBIRD_ENABLED : HMBIRD_DISABLED, HMBIRD_SWITCH_NORMAL);
}

static inline bool move_entity(unsigned int flags)
{
	if ((flags & (DEQUEUE_SAVE | DEQUEUE_MOVE)) == DEQUEUE_SAVE)
		return false;
	return true;
}

static void android_vh_scx_restore_flags(void *unused, const struct sched_class *prev,
						const struct sched_class *next, int *flags)
{
	if (!move_entity(*flags)) {
		if ((prev == addr_rt_sched_class) && (next == &ext_sched_class)) {
			*flags |= DEQUEUE_MOVE;
		} else if ((prev == &ext_sched_class) && (next == addr_rt_sched_class)) {
			*flags |= DEQUEUE_MOVE;
		}
	}
}

/**
 * Hook to control task switching to ext_sched_class
 */
static void android_vh_setscheduler_class(void *unused,
					  const struct sched_class **next_class,
					  int *should_scx,
					  struct task_struct *p, int policy, int prio)
{
	if (hmbird_enable != HMBIRD_II_SCENE)
		return;

	if (!hb_task_should_scx(p)) {
		if (should_scx)
			*should_scx = 0;
		return;
	}

	if (should_scx)
		*should_scx = 1;
	else if (next_class && addr_ext_sched_class)
		*next_class = addr_ext_sched_class;
	else {
		if (unlikely(hmbird_debug & HMBIRD_DEBUG_FTRACE)) {
			scx_trace_printk("hmbird_II: task[%s][%d] excluded from SCX but not set.\n",
				     p->comm, p->pid);
		}
	}
}

static void android_vh_scx_ops_consider_migration(void *unused, bool *consider_migration)
{
	if (hmbird_enable != HMBIRD_II_SCENE)
		return;
	if (atomic_read(&__hb_ops_enabled))
		*consider_migration = true;
}

#if IS_ENABLED(CONFIG_CPU_IDLE_GOV_QCOM_LPM)
static void scx_sched_lpm_disallowed_time_hook(void *unused, int cpu, int *disallow)
{
	u64 last;
	u64 window;

	if (!disallow)
		return;

	if (hmbird_enable != HMBIRD_II_SCENE)
		return;

	window = cfg_lpm_disallow_window_get();
	if (!window)
		return;

	last = per_cpu(hb_lpm_disallow_jiffies, cpu);
	if (last && time_before64(get_jiffies_64(), last + window))
		*disallow = 1;
}
#endif

static void android_vh_fix_prev_keep_slice(void *unused, struct task_struct *p)
{
	if (hmbird_enable != HMBIRD_II_SCENE)
		return;
	if (atomic_read(&__hb_ops_enabled))
		p->scx.slice = 1000000;
}

#define SCX_USER_MASK_BITS	GENMASK_ULL(31, 0)
#define SCX_HMBIRD_MASK_BITS	GENMASK_ULL(63, 32)

static inline unsigned int scx_get_user_mask32(const struct scx_entity *scx)
{
	return (unsigned int)(scx->scx_hmbird_user_affinity & SCX_USER_MASK_BITS);
}

static inline unsigned int scx_get_hmbird_mask32(const struct scx_entity *scx)
{
	return (unsigned int)((scx->scx_hmbird_user_affinity & SCX_HMBIRD_MASK_BITS) >> 32);
}

static inline void scx_set_user_mask32(struct scx_entity *scx, unsigned int mask32)
{
	scx->scx_hmbird_user_affinity =
		(scx->scx_hmbird_user_affinity & ~SCX_USER_MASK_BITS) | (unsigned long)mask32;
}

static inline void scx_set_hmbird_mask32(struct scx_entity *scx, unsigned int mask32)
{
	scx->scx_hmbird_user_affinity =
		(scx->scx_hmbird_user_affinity & ~SCX_HMBIRD_MASK_BITS) | ((unsigned long)mask32 << 32);
}

void android_vh_dup_task_struct_handler(void *unused,
		struct task_struct *tsk, struct task_struct *orig)
{
	struct scx_entity *scx,*orig_scx;

	if (!tsk || !orig)
		return;

	struct oplus_task_struct *ots = get_oplus_task_struct(tsk);
	scx = get_oplus_ext_entity(tsk);
	orig_scx = get_oplus_ext_entity(orig);
	if (!ots || !scx || !orig_scx)
		return;

	ots->cs_state_val = 0;
	ots->locking_start_time = 0;
	scx->scx_hmbird_user_affinity = 0;
	cpumask_copy(&scx->cpus_mask_back, &orig_scx->cpus_mask_back);
	scx->sched_prop = HMBIRD_SCHED_PROP_PREFER_IDLE;
	scx->scx_mask_flag = orig_scx->scx_mask_flag &
		(BIT(SCX_USER_AFFINITY) | BIT(SCX_NEED_BACK));
	scx_set_user_mask32(scx, scx_get_user_mask32(orig_scx));
}

static void hmbird_task_change_cpumask(struct task_struct *p)
{
	struct scx_entity *scx;

	if (hmbird_enable != HMBIRD_II_SCENE)
		return;

	scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	set_bit(SCX_NEED_BACK, &scx->scx_mask_flag);
	cpumask_copy(&scx->cpus_mask_back, &p->cpus_mask);
	cpumask_copy(&p->cpus_mask, task_cpu_possible_mask(p));
	p->nr_cpus_allowed = cpumask_weight(&p->cpus_mask);
}

static void hmbird_task_restore_cpumask(struct task_struct *p)
{
	struct scx_entity *scx;

	if (hmbird_enable != HMBIRD_II_SCENE)
		return;

	scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	if (test_bit(SCX_NEED_BACK, &scx->scx_mask_flag)) {
		clear_bit(SCX_NEED_BACK, &scx->scx_mask_flag);
		cpumask_copy(&p->cpus_mask, &scx->cpus_mask_back);
		p->nr_cpus_allowed = cpumask_weight(&p->cpus_mask);
	}
}


static void android_vh_switching_to_scx_handler(void *unused, struct rq *rq, struct task_struct *p)
{
	if (hmbird_enable != HMBIRD_II_SCENE)
		return;
	if (p->nr_cpus_allowed == 1) {
		return;
	}
	hmbird_task_change_cpumask(p);
}

static void android_vh_scx_task_switch_finish_handler(void *unused, struct task_struct *p, int enable)
{
	if (hmbird_enable != HMBIRD_II_SCENE)
		return;
	if (p->nr_cpus_allowed == 1)
		return;
	if (!enable) {
		hmbird_task_restore_cpumask(p);
	}
}

static void trace_set_cpus_allowed_common(void *unused, struct task_struct *p, struct affinity_context *ctx, int *done)
{
	struct scx_entity *scx;

	if (hmbird_enable != HMBIRD_II_SCENE)
		return;

	*done = 1;
	if (ctx->flags & (SCA_MIGRATE_ENABLE | SCA_MIGRATE_DISABLE)) {
		p->cpus_ptr = ctx->new_mask;
		return;
	}

	scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	if (cpumask_weight(ctx->new_mask) == 1) {
		clear_bit(SCX_NEED_BACK, &scx->scx_mask_flag);
		cpumask_copy(&p->cpus_mask, ctx->new_mask);
		p->nr_cpus_allowed = cpumask_weight(ctx->new_mask);
		if (ctx->flags & SCA_USER)
			swap(p->user_cpus_ptr, ctx->user_mask);
	} else {
		cpumask_copy(&scx->cpus_mask_back, ctx->new_mask);
		set_bit(SCX_NEED_BACK, &scx->scx_mask_flag);
		cpumask_copy(&p->cpus_mask, task_cpu_possible_mask(p));
		p->nr_cpus_allowed = cpumask_weight(&p->cpus_mask);
		if (ctx->flags & SCA_USER)
			swap(p->user_cpus_ptr, ctx->user_mask);
	}
}

static inline int task_specific_type(struct task_struct *p, bool is_ext)
{
	if (rt_prio(p->prio))
		return is_ext ? TASK_EXT_CLASS_RT : TASK_UNKNOWN_CLASS;
	else if (hb_bpf_is_ux(p))
		return is_ext ? TASK_EXT_CLASS_UX : TASK_FAIR_CLASS_UX;
	else if (hb_bpf_is_vip_mvp(p))
		return is_ext ? TASK_EXT_CLASS_VM : TASK_FAIR_CLASS_VM;
	else
		return is_ext ? TASK_EXT_CLASS : TASK_FAIR_CLASS;
}

int task_prio_type(struct task_struct *p)
{
	if (addr_ext_sched_class && p->sched_class == addr_ext_sched_class)
		return task_specific_type(p, 1);
	else if (addr_stop_sched_class && p->sched_class == addr_stop_sched_class)
		return TASK_STOP_CLASS;
	else if (addr_dl_sched_class && p->sched_class == addr_dl_sched_class)
		return TASK_DL_CLASS;
	else if (addr_rt_sched_class && p->sched_class == addr_rt_sched_class)
		return TASK_RT_CLASS;
	else if (addr_fair_sched_class && p->sched_class == addr_fair_sched_class)
		return task_specific_type(p, 0);
	else if (is_idle_task(p))
		return TASK_IDLE_CLASS;
	else
		return TASK_UNKNOWN_CLASS;
}

static void hb_locking_state_systrace_c(int cpu, struct task_struct *p)
{
	if (!locking_protect_enable())
		return;
	locking_state_systrace_c(cpu, p);
}

static void dsq_id_systrace_c(int cpu, struct task_struct *p)
{
	int task_type = task_prio_type(p);
	hmbird_II_output_systrace("C|9999|Cpu%d_dsq_id|%u\n", cpu, task_type);
}

static void sched_switch_handler(void *unused, bool preempt,
                        struct task_struct *prev, struct task_struct *next, unsigned int prev_state)
{
	int cpu = smp_processor_id();

	if (scx_enabled() && unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE)) {
		hb_locking_state_systrace_c(cpu, next);
		ux_state_systrace_c(cpu, next);
	}

	trace_hb_sched_switch(preempt, prev, next, prev_state, NULL);
	if (sched_hook_executed(cpu))
		return;

	if (scx_enabled() && unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
		dsq_id_systrace_c(cpu, next);
}

void get_scx_state(int *ops_enabled, int *ops_enable_state_var)
{
	*ops_enabled = atomic_read(&__hb_ops_enabled);
	*ops_enable_state_var = atomic_read(&hb_ops_enable_state_var);
}

noinline int tracing_mark_write(const char *buf)
{
	trace_printk(buf);
	return 0;
}

int nr_cluster;
struct hmbird_sched_cluster hmbird_cluster[MAX_NR_CLUSTER];


static DEFINE_MUTEX(qos_lock);
static DEFINE_PER_CPU(struct freq_qos_request, hmbird_II_qos_min);

struct hmbird_qos_req {
	struct delayed_work qos_work;
	struct cpumask req_mask;
	unsigned int min_freq;
	unsigned int max_freq; // may be unused now
};

static struct hmbird_qos_req request_req, reset_req;

#define FREQ_QOS_REQ_MAX_MS				(5 * MSEC_PER_SEC)

static void hmbird_qos_update_handler(struct work_struct *work)
{
	int cpu;
	struct cpumask req_mask;
	struct freq_qos_request *req;
	struct cpufreq_policy *policy;
	struct hmbird_qos_req *hreq = container_of((struct delayed_work *)work, struct hmbird_qos_req, qos_work);
	if (hreq != &reset_req)
		cancel_delayed_work_sync(&reset_req.qos_work);
	mutex_lock(&qos_lock);
	cpus_read_lock();
	cpumask_and(&req_mask, &hreq->req_mask, cpu_present_mask);
	for_each_cpu(cpu, &req_mask) {
		policy = cpufreq_cpu_get_raw(cpu);
		if (!policy) {
			continue;
		}
		req = &per_cpu(hmbird_II_qos_min, policy->cpu);
		cpumask_andnot(&req_mask, &req_mask, policy->related_cpus);
		freq_qos_update_request(req, hreq->min_freq);
	}
	cpus_read_unlock();
	mutex_unlock(&qos_lock);
	if (hreq != &reset_req && hreq->min_freq != FREQ_QOS_MIN_DEFAULT_VALUE)
		schedule_delayed_work(&reset_req.qos_work, msecs_to_jiffies(FREQ_QOS_REQ_MAX_MS));
}

void hmbird_qos_request_min(const struct cpumask *cpus, unsigned int min_freq)
{
	cancel_delayed_work(&request_req.qos_work);
	cpumask_copy(&request_req.req_mask, cpus);
	request_req.min_freq = min_freq;
	queue_delayed_work_on(0, system_highpri_wq, &request_req.qos_work, 0);
}

static inline void hmbird_freq_qos_request_exit(void)
{
	struct freq_qos_request *req;
	int cpu;
	for_each_present_cpu(cpu) {
		req = &per_cpu(hmbird_II_qos_min, cpu);
		if (req && freq_qos_request_active(req))
			freq_qos_remove_request(req);
	}
}

static int hmbird_freq_qos_request_init(void)
{
	unsigned int cpu;
	int ret;

	struct cpufreq_policy *policy;
	struct freq_qos_request *req;
	reset_req.req_mask.bits[0] = 0xff;
	INIT_DELAYED_WORK(&request_req.qos_work, hmbird_qos_update_handler);
	INIT_DELAYED_WORK(&reset_req.qos_work, hmbird_qos_update_handler);

	for_each_cpu(cpu, cpu_possible_mask) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			HMBIRD_ERR("%s: Failed to get cpufreq policy for cpu%d\n",
				__func__, cpu);
			ret = -EINVAL;
			goto cleanup;
		}

		req = &per_cpu(hmbird_II_qos_min, cpu);
		ret = freq_qos_add_request(&policy->constraints, req,
			FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
		if (ret < 0) {
			HMBIRD_ERR("%s: Failed to add min freq constraint (%d)\n",
				__func__, ret);
			cpufreq_cpu_put(policy);
			goto cleanup;
		}

		cpufreq_cpu_put(policy);
	}
	return 0;

cleanup:
	hmbird_freq_qos_request_exit();
	return ret;
}

struct kick_cpu_irq_work {
	struct cpumask cpus_to_kick;
	struct irq_work irq_work;
};

static DEFINE_PER_CPU(struct kick_cpu_irq_work, hmbird_II_kick_cpu_work);

static bool can_skip_idle_kick(struct rq *rq)
{
	lockdep_assert_rq_held(rq);

	/*
	 * We can skip idle kicking if @rq is going to go through at least one
	 * full SCX scheduling cycle before going idle. Just checking whether
	 * curr is not idle is insufficient because we could be racing
	 * balance_one() trying to pull the next task from a remote rq, which
	 * may fail, and @rq may become idle afterwards.
	 *
	 * The race window is small and we don't and can't guarantee that @rq is
	 * only kicked while idle anyway. Skip only when sure.
	 */
	return !is_idle_task(rq->curr) && !(rq->scx.flags & SCX_RQ_IN_BALANCE);
}

static void kick_one_cpu_if_idle(s32 cpu, struct rq *this_rq)
{
	struct rq *rq = cpu_rq(cpu);
	unsigned long flags;

	raw_spin_rq_lock_irqsave(rq, flags);
	if (!can_skip_idle_kick(rq) &&
		(cpu_online(cpu) || cpu == cpu_of(this_rq))) {
			resched_curr(rq);
			if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
				hmbird_II_output_systrace("C|9999|cpu_kick|%d", cpu);
	}
	raw_spin_rq_unlock_irqrestore(rq, flags);
}

static void kick_cpus_irq_workfn(struct irq_work *irq_work)
{
	struct rq *this_rq = this_rq();
	struct kick_cpu_irq_work *work = &per_cpu(hmbird_II_kick_cpu_work, this_rq->cpu);
	int cpu;

	for_each_cpu(cpu, &work->cpus_to_kick) {
		kick_one_cpu_if_idle(cpu, this_rq);
		cpumask_clear_cpu(cpu, &work->cpus_to_kick);
		if (unlikely(hmbird_debug & HMBIRD_DEBUG_SYSTRACE))
			hmbird_II_output_systrace("C|9999|cpu_kick_if_idle|%d", cpu);
	}
}

/**
 * Since scx_bpf_kick_cpu skips the CPUs that can_skip_idle_kick,
 * and when we call scx_bpf_kick_cpu, the task has not yet been re-queued,
 * we re-implemented the kick_if_idle logic here.
 *
 * Background:
 * - scx_bpf_kick_cpu has an optimization to skip CPUs which are not definitely idle.
 * - In our top-app migration path, kick is requested before the wakee is re-queued,
 *   and the optimization can incorrectly skip the target CPU.
 * - This helper enforces "kick if (maybe) idle" semantics to reduce migration latency.
 */
void hmbird_II_kick_cpu_if_idle(int cpu)
{
	unsigned long irq_flags;
	struct rq *this_rq;
	struct kick_cpu_irq_work *work;

	local_irq_save(irq_flags);
	this_rq = this_rq();
	work = &per_cpu(hmbird_II_kick_cpu_work, this_rq->cpu);
	cpumask_set_cpu(cpu, &work->cpus_to_kick);
	irq_work_queue(&work->irq_work);
	local_irq_restore(irq_flags);
}

static void hmbird_kick_cpus_work_init(void)
{
	struct kick_cpu_irq_work *work;
	int cpu;

	for_each_cpu(cpu, cpu_possible_mask) {
		work = &per_cpu(hmbird_II_kick_cpu_work, cpu);
		cpumask_clear(&work->cpus_to_kick);
		init_irq_work(&work->irq_work, kick_cpus_irq_workfn);
	}
}

static int hmbird_cpu_to_cluster[NR_CPUS];
static bool hmbird_cluster_map_ready;

int hmbird_cpu_cluster_id(unsigned int cpu)
{
	if (cpu >= nr_cpu_ids || cpu >= NR_CPUS)
		return -1;
	if (READ_ONCE(hmbird_cluster_map_ready))
		return hmbird_cpu_to_cluster[cpu];
	return topology_cluster_id(cpu);
}

static void hmbird_build_clusters(void)
{
	int cpu;
	struct hmbird_sched_cluster *cluster;
	int cluster_id;
	int first_topo = -1;
	bool topo_multi = false;

	memset(hmbird_cluster, 0, sizeof(struct hmbird_sched_cluster) * MAX_NR_CLUSTER);
	nr_cluster = 0;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
		hmbird_cpu_to_cluster[cpu] = -1;

	for_each_cpu(cpu, cpu_possible_mask) {
		int tid = topology_cluster_id(cpu);
		if (tid < 0 || tid >= MAX_NR_CLUSTER)
			continue;
		if (first_topo < 0)
			first_topo = tid;
		else if (tid != first_topo)
			topo_multi = true;
	}

	if (topo_multi) {
		for_each_cpu(cpu, cpu_possible_mask) {
			cluster_id = topology_cluster_id(cpu);
			if (cluster_id < 0 || cluster_id >= MAX_NR_CLUSTER) {
				HMBIRD_ERR("build clusters bug!\n");
				break;
			}
			hmbird_cpu_to_cluster[cpu] = cluster_id;
			cpumask_set_cpu(cpu, &hmbird_cluster[cluster_id].cpus);
		}
	} else {
		int next_cid = 0;

		/*
		 * SM8250 mainline DT places all 8 cores under cluster0 while
		 * exposing 3 distinct cpufreq domains (0-3, 4-6, 7). Derive
		 * cluster IDs from cpufreq policy->related_cpus.
		 */
		for_each_cpu(cpu, cpu_possible_mask) {
			struct cpufreq_policy *policy;
			int rcpu;

			if (hmbird_cpu_to_cluster[cpu] >= 0)
				continue;
			if (next_cid >= MAX_NR_CLUSTER - 1) {
				HMBIRD_ERR("too many cpufreq clusters!\n");
				break;
			}

			policy = cpufreq_cpu_get(cpu);
			if (policy) {
				for_each_cpu(rcpu, policy->related_cpus) {
					if (rcpu < NR_CPUS) {
						hmbird_cpu_to_cluster[rcpu] = next_cid;
						cpumask_set_cpu(rcpu, &hmbird_cluster[next_cid].cpus);
					}
				}
				cpufreq_cpu_put(policy);
				next_cid++;
			} else {
				hmbird_cpu_to_cluster[cpu] = 0;
				cpumask_set_cpu(cpu, &hmbird_cluster[0].cpus);
			}
		}
	}

	/* check nr_cluster */
	for (cluster_id = 0; cluster_id < MAX_NR_CLUSTER - 1; cluster_id++) {
		cluster = &hmbird_cluster[cluster_id];
		if (cpumask_empty(&cluster->cpus))
			break;
		cluster->id = cluster_id;
		nr_cluster++;
	}

	hmbird_cluster[nr_cluster].id = MAX_NR_CLUSTER;
	smp_wmb();
	WRITE_ONCE(hmbird_cluster_map_ready, true);

	for_each_sched_cluster(cluster) {
		for_each_cpu(cpu, &cluster->cpus) {
			pr_info("hmbird_II::for_each_cluster=%d, cpu=%d\n", cluster->id, cpu);
		}
	}
}

static bool task_is_percpu(struct task_struct *p)
{
	return (p->nr_cpus_allowed == 1) || is_migration_disabled(p);
}

static void set_task_vtime(struct task_struct *p, u64 vtime)
{
	if (p->scx.dsq_vtime == 0) {
		p->scx.dsq_vtime = vtime;
	} else {
		if (vtime < LOW_CFS_VTIME) {
			p->scx.dsq_vtime = vtime + 1;
		} else {
			p->scx.dsq_vtime = LOW_CFS_VTIME;
		}
	}
}

static void set_task_vtime_from_prio(struct task_struct *p)
{
	int type = task_prio_type(p);
	switch (type) {
	case TASK_DL_CLASS:
	case TASK_RT_CLASS:
	case TASK_EXT_CLASS_RT:
		set_task_vtime(p, RT_VTIME);
		break;
	case TASK_FAIR_CLASS_UX:
	case TASK_EXT_CLASS_UX:
		set_task_vtime(p, UX_VTIME);
		break;
	case TASK_FAIR_CLASS_VM:
	case TASK_EXT_CLASS_VM:
		set_task_vtime(p, VIP_MVP_VTIME);
		break;
	case TASK_FAIR_CLASS:
	case TASK_EXT_CLASS:
		if (task_is_percpu(p))
			set_task_vtime(p, PCP_CFS_VTIME);
		else if (p->prio < NORMAL_PRIO)
			set_task_vtime(p, HIGH_CFS_VTIME);
		else if (p->prio > NORMAL_PRIO)
			set_task_vtime(p, LOW_CFS_VTIME);
		else
			set_task_vtime(p, NORM_CFS_VTIME);
		break;
	default:
		set_task_vtime(p, NORM_CFS_VTIME);
	}
}

static void android_vh_scx_enq_to_priq_handler(void *unused, struct scx_dispatch_q *dsq, struct task_struct *p, bool *enq_priq)
{
	if (dsq->id == SCX_DSQ_GLOBAL) {
		set_task_vtime_from_prio(p);
		*enq_priq = 1;
		return;
	}
	if(feat_enable(HMBIRD_PREEMPT_PROTECT_FEATURE) && !list_empty(&dsq->list)) {
		trace_hmbird_dispatch_enqueue_locked(dsq, p);
	}
}

bool is_pre_switch_task(struct task_struct *p)
{
	return rt_prio(p->prio) || hb_bpf_is_ux(p) || hb_bpf_is_vip_mvp(p);
}

static enum scx_task_state scx_get_task_state(const struct task_struct *p)
{
	return (p->scx.flags & SCX_TASK_STATE_MASK) >> SCX_TASK_STATE_SHIFT;
}

static bool check_task_need_skip_switch(bool enable, int curr_round, struct task_struct *p)
{
	if (enable) {
		if (curr_round == 1) {
			if (!is_pre_switch_task(p))
				return false;
		} else {
			if (p->sched_class != addr_ext_sched_class)
				return false;
		}
	} else {
		if (curr_round == 1) {
			if (is_pre_switch_task(p))
				return false;
		} else {
			if (p->sched_class == addr_ext_sched_class)
				return false;
			if (scx_get_task_state(p) != SCX_TASK_NONE)
				return false;
		}
	}
	return true;
}

static void android_vh_scx_switch_repeat_skip_handler(void *unused, struct task_struct *p,
													bool *skip, int *repeat)
{
	if (*repeat == 0) {
		(*repeat)++;
	} else if (*repeat == SCX_SWITCH_MAX_REPEAT) {
		*repeat = -1;
	}
	if ((atomic_read(&hb_ops_enable_state_var) == SCX_OPS_ENABLING)) {
		*skip = check_task_need_skip_switch(true, *repeat, p);
	} else if ((atomic_read(&hb_ops_enable_state_var) == SCX_OPS_DISABLING)) {
		*skip = check_task_need_skip_switch(false, *repeat, p);
	}
}

unsigned int taskset_affinity_by_cpumask(struct scx_entity *scx, unsigned int cpumask)
{
	int cpu, cluster_id, last_cluster_id = -1;
	struct cpumask tmp_mask;
	unsigned long mask;

	tmp_mask.bits[0] = cpumask;

	if (cpumask_weight(&tmp_mask) == 1) {
		return tmp_mask.bits[0];
	}
	cpumask_clear(&tmp_mask);
	mask = cpumask;
	for_each_set_bit(cpu, &mask, MAX_NR_CPUS) {
		cluster_id = hmbird_cpu_cluster_id(cpu);
		if (cluster_id != last_cluster_id) {
			cpumask_or(&tmp_mask, &tmp_mask, topology_cluster_cpumask(cpu));
			last_cluster_id = cluster_id;
		}
	}
	return tmp_mask.bits[0];
}

unsigned int taskset_affinity_by_clsmask(struct scx_entity *scx, unsigned int clsmask)
{
	int cluster_id;
	struct cpumask tmp_mask;
	unsigned long mask;

	cpumask_clear(&tmp_mask);
	mask = clsmask;
	for_each_set_bit(cluster_id, &mask, MAX_NR_CLUSTER) {
		if (cluster_id < nr_cluster) {
			cpumask_or(&tmp_mask, &tmp_mask, &hmbird_cluster[cluster_id].cpus);
		}
	}
	return tmp_mask.bits[0];
}

void hmbird_sched_taskset_affinity(struct task_struct *p, unsigned int affinity, bool is_cpumask)
{
	struct cpumask tmp_mask;
	struct scx_entity *scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	if (is_cpumask) {
		tmp_mask.bits[0] = taskset_affinity_by_cpumask(scx, affinity);
	} else {
		tmp_mask.bits[0] = taskset_affinity_by_clsmask(scx, affinity);
	}
	if (cpumask_empty(&tmp_mask))
		cpumask_copy(&tmp_mask, cpu_possible_mask);
	scx_set_hmbird_mask32(scx, (unsigned int)tmp_mask.bits[0]);
	/* Clear stale HMBIRD affinity on single-CPU binding. */
	if (is_cpumask && cpumask_weight(&tmp_mask) == 1)
		clear_bit(SCX_HMBIRD_AFFINITY, &scx->scx_mask_flag);
	else
		set_bit(SCX_HMBIRD_AFFINITY, &scx->scx_mask_flag);
}

void hmbird_sched_prop_set_prefer_cluster(struct task_struct *p, unsigned int clusters, bool set)
{
	struct scx_entity *scx;
	if (set) {
		hmbird_sched_taskset_affinity(p, clusters, false);
	} else {
		scx = get_oplus_ext_entity(p);
		if (!scx)
			return;
		scx_set_hmbird_mask32(scx, (unsigned int)cpu_possible_mask->bits[0]);
		clear_bit(SCX_HMBIRD_AFFINITY, &scx->scx_mask_flag);
	}
}

unsigned int hmbird_get_allow_mask(struct task_struct *p, struct cpumask *mask, bool check_sub_sence)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	unsigned int allow_mask_type = 0;

	cpumask_clear(mask);
	if (scx && (scx->scx_mask_flag & SCX_AFFINITY_FLAG_MASK)) {
		if (!check_sub_sence || (scx->sched_prop & camera_sub_scene_bit)) {
			if (scx->sched_prop & HMBIRD_SCHED_PROP_PREFER_CPU_SET)
				goto out;
			if (scx->scx_mask_flag & (1UL << SCX_HMBIRD_AFFINITY)) {
				mask->bits[0] = scx_get_hmbird_mask32(scx);
				allow_mask_type = SCX_HMBIRD_AFFINITY;
				goto out;
			}
		}
		if (scx->scx_mask_flag & (1UL << SCX_USER_AFFINITY)) {
			mask->bits[0] = scx_get_user_mask32(scx);
			allow_mask_type = SCX_USER_AFFINITY;
		}
	}

out:
	if (cpumask_empty(mask))
		cpumask_copy(mask, cpu_possible_mask);
	return allow_mask_type;
}

void android_vh_sched_setaffinity_early_handler(void *unused, struct task_struct *task, const struct cpumask *new_mask, bool *skip)
{
	struct cpumask tmp_mask;
	struct scx_entity *scx;

	if(!feat_enable(HMBIRD_AFFINITY_FEATURE)) {
		return;
	}
	if (*skip || cpumask_empty(new_mask))
		return;
	scx = get_oplus_ext_entity(task);
	if (!scx)
		return;

	tmp_mask.bits[0] = taskset_affinity_by_cpumask(scx, new_mask->bits[0]);
	if (cpumask_empty(&tmp_mask))
		cpumask_copy(&tmp_mask, cpu_possible_mask);
	scx_set_user_mask32(scx, (unsigned int)tmp_mask.bits[0]);
	set_bit(SCX_USER_AFFINITY, &scx->scx_mask_flag);
}

void hmbird_disallow_run_rq(struct task_struct *p)
{
	struct scx_entity *scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	set_bit(SCX_DISALLOW_RUN_RQ, &scx->scx_mask_flag);
}

static bool scx_rq_bypassing(struct rq *rq)
{
	return unlikely(rq->scx.flags & SCX_RQ_BYPASSING);
}

void android_vh_scx_task_can_run_on_handler(void *unused, bool *disallow, struct task_struct *p, struct rq *rq)
{
	struct scx_entity *scx;
	*disallow = false;

	if(!feat_enable(HMBIRD_AFFINITY_FEATURE)) {
		return;
	}
	if (scx_rq_bypassing(rq)) {
		return;
	}
	scx = get_oplus_ext_entity(p);
	if (!scx)
		return;
	if (!(scx->scx_mask_flag & SCX_AFFINITY_FLAG_MASK) || cpumask_weight(p->cpus_ptr) == 1)
		return;
	trace_hmbird_task_can_run_on_rq(p, rq);
	if (test_and_clear_bit(SCX_DISALLOW_RUN_RQ, &scx->scx_mask_flag)) {
			*disallow = true;
	}
}

void android_vh_sca_migrate_same_handler(void *unused, struct task_struct *p, struct affinity_context *ctx)
{
	struct scx_entity *scx;

	if (!scx_enabled()) {
		return;
	}
	scx = get_oplus_ext_entity(p);
	if (!scx) {
		return;
	}
	if (cpumask_equal(&scx->cpus_mask_back, ctx->new_mask)) {
		return;
	}
	cpumask_copy(&scx->cpus_mask_back, ctx->new_mask);
	set_bit(SCX_NEED_BACK, &scx->scx_mask_flag);
}


#define HMBIRD_CAMERA_PHOTO_SCENE  (1U << 1)

/*
 * "imgsys-cmdqcb" is a kernel thread (kthread_worker), not part of the camera
 * package's process group, so it cannot be reached through the comm matching
 * path below. Resolve the imgsys_cmdq_worker symbol on first use (idempotent)
 * and tag its task directly.
 */
void hmbird_tag_imgsys_cmdq_worker(bool set)
{
	/* MediaTek-only imgsys_cmdq_worker tagging; no-op on QCOM SM8250. */
}

int hmbird_II_init(void)
{
	hmbird_build_clusters();
	hmbird_kick_cpus_work_init();
	hmbird_sysctl_init();
	hmbird_freqgov_init();
	hmbird_shadow_tick_init();
	hmbird_freq_qos_request_init();
	register_trace_android_vh_setscheduler_class(android_vh_setscheduler_class, NULL);
	register_trace_android_vh_scx_ops_consider_migration(android_vh_scx_ops_consider_migration, NULL);
	register_trace_android_vh_scx_fix_prev_slice(android_vh_fix_prev_keep_slice, NULL);
	register_trace_android_vh_scx_enabled(android_vh_scx_enabled, NULL);
	register_trace_android_vh_scx_ops_enable_state(android_vh_scx_ops_enable_state, NULL);
	register_trace_android_vh_dup_task_struct(android_vh_dup_task_struct_handler, NULL);
	register_trace_android_vh_scx_task_switch_finish(android_vh_scx_task_switch_finish_handler, NULL);
	register_trace_android_vh_scx_set_cpus_allowed(trace_set_cpus_allowed_common, NULL);
	register_trace_android_vh_scx_restore_flags(android_vh_scx_restore_flags, NULL);
#if IS_ENABLED(CONFIG_CPU_IDLE_GOV_QCOM_LPM)
	register_trace_android_vh_scx_sched_lpm_disallowed_time(scx_sched_lpm_disallowed_time_hook, NULL);
#endif
	register_trace_android_vh_switching_to_scx(android_vh_switching_to_scx_handler, NULL);
	register_trace_sched_switch(sched_switch_handler, NULL);
	hmbird_update_ux_state_cb_init(__hmbird_update_ux_state_locked);
	register_trace_android_vh_scx_enq_to_priq(android_vh_scx_enq_to_priq_handler, NULL);
	register_trace_android_vh_scx_switch_repeat_skip(android_vh_scx_switch_repeat_skip_handler, NULL);
	register_trace_android_vh_sched_setaffinity_early(android_vh_sched_setaffinity_early_handler, NULL);
	register_trace_android_vh_scx_task_can_run_on(android_vh_scx_task_can_run_on_handler, NULL);
	register_trace_android_vh_sca_migrate_same(android_vh_sca_migrate_same_handler, NULL);
	return 0;
}

void hmbird_II_exit(void)
{
#if IS_ENABLED(CONFIG_CPU_IDLE_GOV_QCOM_LPM)
	unregister_trace_android_vh_scx_sched_lpm_disallowed_time(scx_sched_lpm_disallowed_time_hook, NULL);
#endif
	hmbird_tag_imgsys_cmdq_worker(false);
	hmbird_sysctl_deinit();
	ko_exceps_update(KO_DEINITED, get_jiffies_64());
}
