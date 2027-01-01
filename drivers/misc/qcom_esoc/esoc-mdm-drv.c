// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2015, 2017-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/reboot.h>
#include <linux/of.h>
#include <linux/wait.h>
#include <linux/esoc_client.h>
#include "esoc-mdm.h"
#include "mdm-dbg.h"

/* Default number of powerup trial requests per session */
#define ESOC_DEF_PON_REQ	3
#define ESOC_MAX_PON_TRIES	5
/* Never panic AP by default on SDX boot failure */
#define BOOT_FAIL_ACTION_DEF	BOOT_FAIL_ACTION_NOP
#define S3_RESET_DELAY_MS	1000
#define ESOC_COLD_PON_TIMEOUT_MS	120000U
#define ESOC_AUTO_PON_TIMEOUT_MS	10000U
#define ESOC_SILENT_REASON_LEN		64

enum esoc_pon_state {
	PON_INIT,
	PON_SUCCESS,
	PON_RETRY,
	PON_FAIL
};

enum {
	PWR_OFF = 0x1,
	SHUTDOWN,
	RESET,
	PEER_CRASH,
	IN_DEBUG,
	CRASH,
	PWR_ON,
	BOOT,
	RUN,
};

struct mdm_drv_data {
	const char *fw;
};

struct mdm_drv {
	unsigned int mode;
	struct esoc_eng cmd_eng;
	struct completion pon_done;
	struct completion ssr_ready;
	struct completion req_eng_wait;
	wait_queue_head_t amss_wq;
	atomic_t amss_ready_state;
	struct esoc_clink *esoc_clink;
	enum esoc_pon_state pon_state;
	struct workqueue_struct *mdm_queue;
	struct work_struct ssr_work;
	struct delayed_work early_boot_work;
	struct notifier_block esoc_restart;
	struct mutex poff_lock;
	struct mutex early_boot_lock;
	spinlock_t ssr_lock;
	bool early_boot_attempted;
	bool early_boot_held;
	bool early_boot_claimed;
	bool ssr_in_progress;
	bool ssr_failed_latched;
	bool silent_hang_pending;
	char silent_hang_reason[ESOC_SILENT_REASON_LEN];
	unsigned long last_ssr_jiffies;
	u32 ssr_attempts;
	u32 ssr_successes;
	atomic_t boot_fail_action;
	atomic_t n_pon_tries;
};
#define to_mdm_drv(d) container_of(d, struct mdm_drv, cmd_eng)

/*
 * Controlled Warm-SSR policy:
 *   ssr_max_retries=0: preserve AP/ADB and crash evidence only.
 *   ssr_max_retries>0 (default 3): allow bounded Warm-SSR attempts separated by
 *     ssr_cooldown_sec; a single failed recovery or budget exhaustion latches
 *     ssr_failed_latched=1 to prevent reboot/reload loops.
 */
static unsigned int esoc_ssr_max_retries = 3;
module_param_named(ssr_max_retries, esoc_ssr_max_retries, uint, 0644);
MODULE_PARM_DESC(ssr_max_retries, "Max controlled Warm-SSR attempts per boot (default 3, 0 = disabled)");

static unsigned int esoc_ssr_cooldown_sec = 120;
module_param_named(ssr_cooldown_sec, esoc_ssr_cooldown_sec, uint, 0644);
MODULE_PARM_DESC(ssr_cooldown_sec, "Minimum seconds between Warm-SSR attempts (default 120)");

static unsigned int esoc_ssr_pon_timeout_ms = 60000;
module_param_named(ssr_pon_timeout_ms, esoc_ssr_pon_timeout_ms, uint, 0644);
MODULE_PARM_DESC(ssr_pon_timeout_ms, "Bounded PON completion timeout during Warm-SSR in ms (default 60000)");

static unsigned int esoc_ssr_attempts;
module_param_named(ssr_attempts, esoc_ssr_attempts, uint, 0444);
MODULE_PARM_DESC(ssr_attempts, "Total Warm-SSR attempts issued this boot");

static unsigned int esoc_ssr_successes;
module_param_named(ssr_successes, esoc_ssr_successes, uint, 0444);
MODULE_PARM_DESC(ssr_successes, "Total Warm-SSR recoveries completed this boot");

static unsigned int esoc_ssr_failed_latched;
module_param_named(ssr_failed_latched, esoc_ssr_failed_latched, uint, 0444);
MODULE_PARM_DESC(ssr_failed_latched, "1 if Warm-SSR latched after a failed recovery or exhausted budget");

static int esoc_ssr_test_trigger_set(const char *val, const struct kernel_param *kp)
{
	unsigned int mode = 0;
	int ret;

	ret = kstrtouint(val, 0, &mode);
	if (ret)
		return ret;
	if (mode == 1)
		return esoc_report_silent_hang(0, "manual_ssr_test");
	return -EINVAL;
}

static const struct kernel_param_ops esoc_ssr_test_trigger_ops = {
	.set = esoc_ssr_test_trigger_set,
};
module_param_cb(ssr_test_trigger, &esoc_ssr_test_trigger_ops, NULL, 0200);
MODULE_PARM_DESC(ssr_test_trigger, "Write 1 (root-only) to trigger a controlled silent-hang Warm-SSR test");

static unsigned int esoc_amss_ready_timeout_ms = 15000;
module_param_named(amss_ready_timeout_ms, esoc_amss_ready_timeout_ms, uint, 0644);
MODULE_PARM_DESC(amss_ready_timeout_ms, "Wait (ms) for MHI AMSS channels after ESOC_BOOT_DONE (0=disable, default 15000)");

static bool esoc_early_boot = true;
module_param_named(early_boot, esoc_early_boot, bool, 0644);
MODULE_PARM_DESC(early_boot, "Pre-boot external modem in kernel once mdm_helper registers req_eng (default Y)");

static unsigned int esoc_early_boot_delay_ms = 200;
module_param_named(early_boot_delay_ms, esoc_early_boot_delay_ms, uint, 0644);
MODULE_PARM_DESC(early_boot_delay_ms, "Debounce delay (ms) after ESOC_REQ_ENG_ON before kernel pre-boot (default 200)");

static DEFINE_SPINLOCK(esoc_drv_table_lock);
static struct mdm_drv *esoc_drv_table[ESOC_DEV_MAX];

static void mdm_drv_set_amss_ready(struct mdm_drv *mdm_drv, bool ready)
{
	atomic_set(&mdm_drv->amss_ready_state, ready ? 1 : 0);
	smp_wmb();
	wake_up_all(&mdm_drv->amss_wq);
}

static int mdm_drv_wait_amss_ready(struct mdm_drv *mdm_drv, unsigned int timeout_ms)
{
	long rem;

	if (atomic_read(&mdm_drv->amss_ready_state))
		return 0;
	if (!timeout_ms)
		return -ETIMEDOUT;

	rem = wait_event_killable_timeout(mdm_drv->amss_wq,
					  atomic_read(&mdm_drv->amss_ready_state) ||
					  atomic_read(&esoc_mdm_crashed),
					  msecs_to_jiffies(timeout_ms));
	if (rem < 0)
		return -EINTR;
	if (atomic_read(&mdm_drv->amss_ready_state))
		return 0;
	if (atomic_read(&esoc_mdm_crashed))
		return -EIO;
	return -ETIMEDOUT;
}

void esoc_set_amss_ready(int esoc_id, bool ready)
{
	unsigned long flags;
	struct mdm_drv *mdm_drv;

	if (esoc_id < 0 || esoc_id >= ESOC_DEV_MAX)
		return;

	spin_lock_irqsave(&esoc_drv_table_lock, flags);
	mdm_drv = esoc_drv_table[esoc_id];
	if (mdm_drv)
		mdm_drv_set_amss_ready(mdm_drv, ready);
	spin_unlock_irqrestore(&esoc_drv_table_lock, flags);
}
EXPORT_SYMBOL_GPL(esoc_set_amss_ready);

bool esoc_is_amss_ready(int esoc_id)
{
	unsigned long flags;
	struct mdm_drv *mdm_drv;
	bool ready = false;

	if (esoc_id < 0 || esoc_id >= ESOC_DEV_MAX)
		return false;

	spin_lock_irqsave(&esoc_drv_table_lock, flags);
	mdm_drv = esoc_drv_table[esoc_id];
	if (mdm_drv)
		ready = !!atomic_read(&mdm_drv->amss_ready_state);
	spin_unlock_irqrestore(&esoc_drv_table_lock, flags);
	return ready;
}
EXPORT_SYMBOL_GPL(esoc_is_amss_ready);

int esoc_wait_amss_ready(int esoc_id, unsigned int timeout_ms)
{
	struct esoc_clink *esoc_clink;
	struct mdm_drv *mdm_drv;
	int ret;

	esoc_clink = get_esoc_clink(esoc_id);
	if (IS_ERR_OR_NULL(esoc_clink))
		return -ENODEV;

	mdm_drv = esoc_get_drv_data(esoc_clink);
	if (!mdm_drv) {
		put_esoc_clink(esoc_clink);
		return -ENODEV;
	}

	ret = mdm_drv_wait_amss_ready(mdm_drv, timeout_ms);
	put_esoc_clink(esoc_clink);
	return ret;
}
EXPORT_SYMBOL_GPL(esoc_wait_amss_ready);

static void mdm_early_boot_fn(struct work_struct *work)
{
	struct mdm_drv *mdm_drv = container_of(to_delayed_work(work),
					       struct mdm_drv,
					       early_boot_work);
	struct esoc_clink *esoc_clink = mdm_drv->esoc_clink;
	struct rproc *rproc;
	bool drop_ref = false;
	int ret;

	if (!READ_ONCE(esoc_early_boot) || esoc_clink->auto_boot)
		return;

	mutex_lock(&mdm_drv->early_boot_lock);
	if (mdm_drv->early_boot_attempted || mdm_drv->early_boot_claimed) {
		mutex_unlock(&mdm_drv->early_boot_lock);
		return;
	}
	rproc = esoc_clink->rproc;
	if (!rproc) {
		mutex_unlock(&mdm_drv->early_boot_lock);
		return;
	}
	WRITE_ONCE(mdm_drv->early_boot_attempted, true);
	mutex_unlock(&mdm_drv->early_boot_lock);

	dev_info(&esoc_clink->dev,
		 "qcom_esoc: early kernel pre-boot starting (ESOC_REQ_ENG_ON)\n");
	ret = rproc_boot(rproc);
	if (ret) {
		dev_warn(&esoc_clink->dev,
			 "qcom_esoc: early kernel pre-boot failed (%d); deferring to userspace vote\n",
			 ret);
		return;
	}

	mutex_lock(&mdm_drv->early_boot_lock);
	if (mdm_drv->early_boot_claimed)
		drop_ref = true;
	else
		mdm_drv->early_boot_held = true;
	mutex_unlock(&mdm_drv->early_boot_lock);

	if (drop_ref) {
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: early pre-boot handed off immediately to userspace\n");
		rproc_shutdown(rproc);
	} else {
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: early kernel pre-boot complete (AMSS ready, awaiting userspace vote)\n");
	}
}

void esoc_claim_early_boot(int esoc_id)
{
	struct esoc_clink *esoc_clink;
	struct mdm_drv *mdm_drv;
	struct rproc *rproc = NULL;
	bool drop_ref = false;

	esoc_clink = get_esoc_clink(esoc_id);
	if (IS_ERR_OR_NULL(esoc_clink))
		return;

	mdm_drv = esoc_get_drv_data(esoc_clink);
	if (!mdm_drv) {
		put_esoc_clink(esoc_clink);
		return;
	}

	mutex_lock(&mdm_drv->early_boot_lock);
	WRITE_ONCE(mdm_drv->early_boot_claimed, true);
	if (mdm_drv->early_boot_held) {
		mdm_drv->early_boot_held = false;
		rproc = esoc_clink->rproc;
		drop_ref = (rproc != NULL);
	}
	mutex_unlock(&mdm_drv->early_boot_lock);

	if (drop_ref) {
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: handing off early kernel pre-boot vote to userspace\n");
		rproc_shutdown(rproc);
	}

	put_esoc_clink(esoc_clink);
}
EXPORT_SYMBOL_GPL(esoc_claim_early_boot);

static int esoc_client_link_power_on(struct esoc_clink *esoc_clink, unsigned int flags);
static void esoc_client_link_power_off(struct esoc_clink *esoc_clink, unsigned int flags);
static void esoc_client_link_mdm_crash(struct esoc_clink *esoc_clink);

int esoc_set_boot_fail_action(struct esoc_clink *esoc_clink, u32 action)
{
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);

	if (action >= BOOT_FAIL_ACTION_LAST) {
		esoc_mdm_log("Unknown boot fail action requested: %u\n", action);
		return -EINVAL;
	}

	if (!mdm_drv) {
		esoc_mdm_log("esoc-mdm driver not present\n");
		return -EAGAIN;
	}

	if (action == BOOT_FAIL_ACTION_PANIC && !esoc_allow_panic) {
		esoc_mdm_log("Boot fail action PANIC requested; will act as NOP\n");
		dev_warn(&esoc_clink->dev,
			 "boot fail action PANIC requested; suppressed (allow_panic=0)\n");
	}
	atomic_set(&mdm_drv->boot_fail_action, action);
	esoc_mdm_log("Boot fail action configured to %u\n", action);

	return 0;
}

int esoc_set_n_pon_tries(struct esoc_clink *esoc_clink, u32 n_tries)
{
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);

	if (n_tries > ESOC_MAX_PON_TRIES) {
		esoc_mdm_log("Num PON tries requested (%u) is over the limit: %u\n", n_tries,
			     ESOC_MAX_PON_TRIES);
	}

	if (!mdm_drv) {
		esoc_mdm_log("esoc-mdm driver not present\n");
		return -EAGAIN;
	}

	atomic_set(&mdm_drv->n_pon_tries, n_tries);
	esoc_mdm_log("Num PON tries configured to %u\n", n_tries);

	return 0;
}

static int esoc_msm_restart_handler(struct notifier_block *nb, unsigned long action, void *data)
{
	struct mdm_drv *mdm_drv = container_of(nb, struct mdm_drv, esoc_restart);
	struct esoc_clink *esoc_clink = mdm_drv->esoc_clink;
	const struct esoc_clink_ops *const clink_ops = esoc_clink->clink_ops;

	if (action == SYS_RESTART) {
		if (mdm_dbg_stall_notify(ESOC_PRIMARY_REBOOT))
			return NOTIFY_OK;
		mutex_lock(&mdm_drv->poff_lock);
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: reboot notifier enter (mode=%u crashed=%d)\n",
			 mdm_drv->mode, atomic_read(&esoc_mdm_crashed));
		if (mdm_drv->mode == PWR_OFF) {
			esoc_mdm_log("Reboot notifier: mdm already powered-off\n");
			dev_info(&esoc_clink->dev,
				 "qcom_esoc: reboot notifier exit (already PWR_OFF)\n");
			mutex_unlock(&mdm_drv->poff_lock);
			return NOTIFY_OK;
		}
		if (mdm_drv->mode == IN_DEBUG) {
			dev_info(&esoc_clink->dev,
				 "qcom_esoc: reboot notifier clearing IN_DEBUG\n");
			clink_ops->cmd_exe(ESOC_EXIT_DEBUG, esoc_clink);
		}
		mdm_drv->mode = SHUTDOWN;
		mdm_drv_set_amss_ready(mdm_drv, false);
		esoc_client_link_power_off(esoc_clink, ESOC_HOOK_MDM_DOWN);
		esoc_mdm_log("Reboot notifier: Notifying esoc of cold reboot\n");
		clink_ops->notify(ESOC_PRIMARY_REBOOT, esoc_clink);
		mdm_drv->mode = PWR_OFF;
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: reboot notifier exit (mode=PWR_OFF)\n");
		mutex_unlock(&mdm_drv->poff_lock);
	}
	return NOTIFY_OK;
}
static void mdm_handle_clink_evt(enum esoc_evt evt, struct esoc_eng *eng)
{
	struct mdm_drv *mdm_drv = to_mdm_drv(eng);
	bool unexpected_state = false;

	switch (evt) {
	case ESOC_INVALID_STATE:
		esoc_mdm_log("ESOC_INVALID_STATE: Calling complete with state: PON_FAIL\n");
		mdm_drv->pon_state = PON_FAIL;
		complete(&mdm_drv->pon_done);
		complete(&mdm_drv->ssr_ready);
		break;
	case ESOC_BOOT_STATE:
		if (mdm_drv->mode == PWR_OFF) {
			esoc_mdm_log("ESOC_BOOT_STATE: Observed status high from modem.\n");
			mdm_drv->mode = BOOT;
		}
		break;
	case ESOC_RUN_STATE:
		esoc_mdm_log("ESOC_RUN_STATE: Calling complete with state: PON_SUCCESS\n");
		mdm_drv->pon_state = PON_SUCCESS;
		mdm_drv->mode = RUN;
		complete(&mdm_drv->pon_done);
		complete(&mdm_drv->ssr_ready);
		break;
	case ESOC_RETRY_PON_EVT:
		esoc_mdm_log("ESOC_RETRY_PON_EVT: Calling complete with state: PON_RETRY\n");
		mdm_drv->pon_state = PON_RETRY;
		complete(&mdm_drv->pon_done);
		complete(&mdm_drv->ssr_ready);
		break;
	case ESOC_UNEXPECTED_RESET:
		esoc_mdm_log("evt_state: ESOC_UNEXPECTED_RESET\n");
		unexpected_state = true;
		fallthrough;
	case ESOC_ERR_FATAL:
		if (!unexpected_state)
			esoc_mdm_log("evt_state: ESOC_ERR_FATAL\n");

		/*
		 * Ignore all modem errfatals if the status is not up
		 * or modem in run state.
		 */
		if (mdm_drv->mode <= CRASH) {
			esoc_mdm_log("Modem in crash state or not booted. Ignoring.\n");
			return;
		}
		esoc_mdm_log("Setting crash flag\n");
		mdm_drv->mode = CRASH;
		mdm_drv_set_amss_ready(mdm_drv, false);
		queue_work(mdm_drv->mdm_queue, &mdm_drv->ssr_work);
		break;
	case ESOC_REQ_ENG_ON:
		esoc_mdm_log("evt_state: ESOC_REQ_ENG_ON; Registered a req engine\n");
		complete(&mdm_drv->req_eng_wait);
		if (READ_ONCE(esoc_early_boot) &&
		    !mdm_drv->esoc_clink->auto_boot &&
		    !READ_ONCE(mdm_drv->early_boot_attempted) &&
		    !READ_ONCE(mdm_drv->early_boot_claimed)) {
			queue_delayed_work(mdm_drv->mdm_queue,
					   &mdm_drv->early_boot_work,
					   msecs_to_jiffies(READ_ONCE(esoc_early_boot_delay_ms)));
		}
		break;
	default:
		break;
	}
}

static void mdm_ssr_finalize(struct mdm_drv *mdm_drv, int ret)
{
	struct esoc_clink *esoc_clink = mdm_drv->esoc_clink;
	unsigned long flags;
	bool was_in_ssr;
	bool succeeded;
	u32 successes, attempts;

	spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
	was_in_ssr = mdm_drv->ssr_in_progress;
	if (!was_in_ssr) {
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		return;
	}
	mdm_drv->ssr_in_progress = false;
	mdm_drv->silent_hang_pending = false;
	/* Re-arm gate so every future crash must re-pass budget/cooldown */
	if (esoc_clink->rproc)
		esoc_clink->rproc->recovery_disabled = true;
	succeeded = (!ret && mdm_drv->pon_state == PON_SUCCESS);
	if (succeeded) {
		mdm_drv->ssr_successes++;
		esoc_ssr_successes = mdm_drv->ssr_successes;
	} else {
		mdm_drv->ssr_failed_latched = true;
		esoc_ssr_failed_latched = 1;
	}
	successes = mdm_drv->ssr_successes;
	attempts = mdm_drv->ssr_attempts;
	spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

	if (succeeded)
		dev_info(&esoc_clink->dev,
			 "qcom_esoc: Warm-SSR completed cleanly (successes=%u/%u)\n",
			 successes, attempts);
	else
		dev_err(&esoc_clink->dev,
			"qcom_esoc: Warm-SSR failed (ret=%d); entered FAILED_LATCHED to preserve AP/ADB\n",
			ret);
}

static void mdm_crash_power_off_no_ssr(struct mdm_drv *mdm_drv)
{
	struct esoc_clink *esoc_clink = mdm_drv->esoc_clink;
	const struct esoc_clink_ops * const clink_ops = esoc_clink->clink_ops;
	int ret;

	/*
	 * Tear down AP MHI / PCIe RC2 first, then reset/power off the crashed
	 * external modem under poff_lock so it cannot stay wedged in a
	 * high-power crash loop draining battery while AP sleeps.
	 */
	esoc_client_link_power_off(esoc_clink, ESOC_HOOK_MDM_CRASH);

	mutex_lock(&mdm_drv->poff_lock);
	if (mdm_drv->mode == PWR_OFF) {
		mutex_unlock(&mdm_drv->poff_lock);
		return;
	}
	dev_warn(&esoc_clink->dev,
		 "qcom_esoc: SSR skipped on hw crash -> ESOC_FORCE_PWR_OFF\n");
	esoc_mdm_log("SSR skipped on hw crash: executing ESOC_FORCE_PWR_OFF\n");
	ret = clink_ops->cmd_exe(ESOC_FORCE_PWR_OFF, esoc_clink);
	if (ret)
		dev_err(&esoc_clink->dev,
			"qcom_esoc: no-SSR force power off failed: %d\n", ret);
	else
		mdm_drv->mode = PWR_OFF;
	mutex_unlock(&mdm_drv->poff_lock);
}

static void mdm_ssr_fn(struct work_struct *work)
{
	struct mdm_drv *mdm_drv = container_of(work, struct mdm_drv, ssr_work);
	struct esoc_clink *esoc_clink = mdm_drv->esoc_clink;
	unsigned long flags;
	unsigned int max_retries, cooldown_sec;
	bool is_silent_hang;
	char reason[ESOC_SILENT_REASON_LEN];
	bool do_ssr = false;

	/* Wait for pon to complete. Start SSR only if pon is success */
	wait_for_completion(&mdm_drv->ssr_ready);
	if (mdm_drv->pon_state != PON_SUCCESS) {
		spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
		mdm_drv->silent_hang_pending = false;
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		esoc_mdm_log("Got crash/hang but ignoring as boot failed\n");
		return;
	}

	spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
	is_silent_hang = mdm_drv->silent_hang_pending;
	strscpy(reason, mdm_drv->silent_hang_reason, sizeof(reason));
	spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

	/*
	 * For a real hardware crash (MDM2AP_ERRFATAL / unexpected reset),
	 * block PCIe BAR0 MMIO immediately even if Warm-SSR is disabled.
	 * For a software silent-hang report, check policy gates first so a
	 * suppressed report never kills a live PCIe link without recovering.
	 */
	if (!is_silent_hang) {
		atomic_set(&esoc_mdm_crashed, 1);
		/* Ensure BAR0 MMIO guard is visible before crash hooks run */
		smp_wmb();
		mdm_drv_set_amss_ready(mdm_drv, false);
		esoc_client_link_mdm_crash(esoc_clink);
	}

	max_retries = READ_ONCE(esoc_ssr_max_retries);
	cooldown_sec = READ_ONCE(esoc_ssr_cooldown_sec);

	spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
	if (mdm_drv->ssr_in_progress) {
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		dev_warn(&esoc_clink->dev,
			 "qcom_esoc: SSR already in progress; coalescing duplicate event\n");
		return;
	}
	if (mdm_drv->ssr_failed_latched) {
		if (is_silent_hang) {
			mdm_drv->silent_hang_pending = false;
			if (mdm_drv->mode == CRASH)
				mdm_drv->mode = RUN;
		}
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		dev_err(&esoc_clink->dev,
			"qcom_esoc: SSR in FAILED_LATCHED state; preserving AP/ADB evidence\n");
		if (!is_silent_hang)
			mdm_crash_power_off_no_ssr(mdm_drv);
		return;
	}
	if (max_retries == 0) {
		if (is_silent_hang) {
			mdm_drv->silent_hang_pending = false;
			if (mdm_drv->mode == CRASH)
				mdm_drv->mode = RUN;
		}
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		dev_err(&esoc_clink->dev,
			"qcom_esoc: modem %s (%s); Warm-SSR disabled (ssr_max_retries=0), preserving AP/ADB\n",
			is_silent_hang ? "silent hang" : "crashed",
			is_silent_hang ? reason : "hw_crash");
		if (!is_silent_hang)
			mdm_crash_power_off_no_ssr(mdm_drv);
		return;
	}
	if (mdm_drv->ssr_attempts >= max_retries) {
		mdm_drv->ssr_failed_latched = true;
		esoc_ssr_failed_latched = 1;
		if (is_silent_hang) {
			mdm_drv->silent_hang_pending = false;
			if (mdm_drv->mode == CRASH)
				mdm_drv->mode = RUN;
		}
		if (esoc_clink->rproc)
			esoc_clink->rproc->recovery_disabled = true;
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		dev_err(&esoc_clink->dev,
			"qcom_esoc: SSR budget exhausted (%u/%u); latching FAILED_LATCHED\n",
			mdm_drv->ssr_attempts, max_retries);
		if (!is_silent_hang)
			mdm_crash_power_off_no_ssr(mdm_drv);
		return;
	}
	if (mdm_drv->ssr_attempts > 0 && cooldown_sec > 0 &&
	    time_before(jiffies, mdm_drv->last_ssr_jiffies + cooldown_sec * HZ)) {
		if (is_silent_hang) {
			mdm_drv->silent_hang_pending = false;
			if (mdm_drv->mode == CRASH)
				mdm_drv->mode = RUN;
		}
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);
		dev_warn(&esoc_clink->dev,
			 "qcom_esoc: SSR suppressed by %us cooldown; preserving AP/ADB\n",
			 cooldown_sec);
		if (!is_silent_hang)
			mdm_crash_power_off_no_ssr(mdm_drv);
		return;
	}

	mdm_drv->ssr_in_progress = true;
	mdm_drv->ssr_attempts++;
	mdm_drv->last_ssr_jiffies = jiffies;
	esoc_ssr_attempts = mdm_drv->ssr_attempts;
	if (esoc_clink->rproc) {
		esoc_clink->rproc->recovery_disabled = false;
		do_ssr = true;
	} else {
		mdm_drv->ssr_in_progress = false;
	}
	spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

	if (!do_ssr)
		return;

	if (is_silent_hang) {
		atomic_set(&esoc_mdm_crashed, 1);
		/* Ensure BAR0 MMIO guard is visible before crash hooks run */
		smp_wmb();
		mdm_drv_set_amss_ready(mdm_drv, false);
		esoc_client_link_mdm_crash(esoc_clink);
	}

	dev_warn(&esoc_clink->dev,
		 "qcom_esoc: starting controlled Warm-SSR attempt %u/%u (cause=%s)\n",
		 mdm_drv->ssr_attempts, max_retries,
		 is_silent_hang ? reason : "hw_crash");
	esoc_mdm_log("Starting controlled Warm-SSR attempt %u/%u (cause=%s)\n",
		     mdm_drv->ssr_attempts, max_retries,
		     is_silent_hang ? reason : "hw_crash");

	/*
	 * Do NOT call mdm_wait_for_status_low() here before MHI/RC2 are torn
	 * down in mdm_rproc_shutdown(); issuing SPMI reset while PCIe/MHI is
	 * still active risks an AP AXI bus hang.
	 */
	esoc_clink_request_ssr(esoc_clink);

	/*
	 * Wait for remoteproc's crash_handler to complete and finalize SSR
	 * state if remoteproc aborted before invoking mdm_rproc_powerup()
	 * (e.g. mdm_rproc_shutdown error, request_firmware failure, or
	 * RPROC_OFFLINE).
	 */
	if (esoc_clink->rproc) {
		flush_work(&esoc_clink->rproc->crash_handler);
		mdm_ssr_finalize(mdm_drv, -EIO);
	}
}

int esoc_report_silent_hang(int esoc_id, const char *reason)
{
	struct esoc_clink *esoc_clink;
	struct mdm_drv *mdm_drv;
	unsigned long flags;
	unsigned int max_retries, cooldown_sec;
	int ret = 0;

	esoc_clink = get_esoc_clink(esoc_id);
	if (IS_ERR_OR_NULL(esoc_clink))
		return -ENODEV;

	mdm_drv = esoc_get_drv_data(esoc_clink);
	if (!mdm_drv) {
		put_esoc_clink(esoc_clink);
		return -ENODEV;
	}

	max_retries = READ_ONCE(esoc_ssr_max_retries);
	cooldown_sec = READ_ONCE(esoc_ssr_cooldown_sec);

	spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
	if (mdm_drv->ssr_failed_latched || max_retries == 0) {
		ret = -EPERM;
	} else if (mdm_drv->ssr_in_progress) {
		ret = -EALREADY;
	} else if (mdm_drv->mode != RUN) {
		ret = -EBUSY;
	} else if (mdm_drv->ssr_attempts >= max_retries) {
		mdm_drv->ssr_failed_latched = true;
		esoc_ssr_failed_latched = 1;
		if (esoc_clink->rproc)
			esoc_clink->rproc->recovery_disabled = true;
		ret = -EPERM;
	} else if (mdm_drv->ssr_attempts > 0 && cooldown_sec > 0 &&
		   time_before(jiffies, mdm_drv->last_ssr_jiffies + cooldown_sec * HZ)) {
		ret = -EAGAIN;
	} else {
		mdm_drv->mode = CRASH;
		mdm_drv->silent_hang_pending = true;
		strscpy(mdm_drv->silent_hang_reason,
			(reason && reason[0]) ? reason : "silent_hang",
			sizeof(mdm_drv->silent_hang_reason));
	}
	spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

	if (!ret) {
		esoc_mdm_log("Silent hang reported: %s; scheduling ssr_work\n",
			     mdm_drv->silent_hang_reason);
		dev_warn(&esoc_clink->dev,
			 "qcom_esoc: silent hang reported (%s); scheduling SSR evaluation\n",
			 mdm_drv->silent_hang_reason);
		queue_work(mdm_drv->mdm_queue, &mdm_drv->ssr_work);
	}

	put_esoc_clink(esoc_clink);
	return ret;
}
EXPORT_SYMBOL_GPL(esoc_report_silent_hang);

static int esoc_client_link_power_on(struct esoc_clink *esoc_clink, unsigned int flags)
{
	int i, ret = 0;
	bool invoked = false;
	struct esoc_client_hook *client_hook;

	dev_dbg(&esoc_clink->dev, "Calling power_on hooks\n");
	esoc_mdm_log("Calling power_on hooks with flags: 0x%x\n", flags);

	for (i = 0; i < ESOC_MAX_HOOKS; i++) {
		client_hook = esoc_clink->client_hook[i];
		if (client_hook && client_hook->esoc_link_power_on) {
			invoked = true;
			ret = client_hook->esoc_link_power_on(client_hook->priv, flags);
			if (ret) {
				dev_err(&esoc_clink->dev,
					"qcom_esoc: power_on hook '%s' failed: %d\n",
					client_hook->name ? client_hook->name : "unknown",
					ret);
				esoc_mdm_log("power_on hook failed: %d\n", ret);
				return ret;
			}
		}
	}

	if (!invoked) {
		atomic_set(&esoc_mdm_crashed, 0);
		smp_wmb();
	}

	return 0;
}

static void esoc_client_link_power_off(struct esoc_clink *esoc_clink, unsigned int flags)
{
	int i;
	struct esoc_client_hook *client_hook;

	dev_dbg(&esoc_clink->dev, "Calling power_off hooks\n");
	esoc_mdm_log("Calling power_off hooks with flags: 0x%x\n", flags);

	for (i = 0; i < ESOC_MAX_HOOKS; i++) {
		client_hook = esoc_clink->client_hook[i];
		if (client_hook && client_hook->esoc_link_power_off)
			client_hook->esoc_link_power_off(client_hook->priv, flags);
	}
}

static void esoc_client_link_mdm_crash(struct esoc_clink *esoc_clink)
{
	int i;
	struct esoc_client_hook *client_hook;

	dev_dbg(&esoc_clink->dev, "Calling mdm_crash hooks\n");
	esoc_mdm_log("Calling mdm_crash hooks\n");

	for (i = 0; i < ESOC_MAX_HOOKS; i++) {
		client_hook = esoc_clink->client_hook[i];
		if (client_hook && client_hook->esoc_link_mdm_crash)
			client_hook->esoc_link_mdm_crash(client_hook->priv);
	}
}

static unsigned long mdm_rproc_panic(struct rproc *rproc)
{
	struct esoc_clink *esoc_clink = container_of(rproc->dev.parent, struct esoc_clink, dev);
	const struct esoc_clink_ops * const clink_ops = esoc_clink->clink_ops;

	esoc_mdm_log("MDM crashed notification from SSR\n");

	if (mdm_dbg_stall_notify(ESOC_PRIMARY_CRASH))
		return 0;
	clink_ops->notify(ESOC_PRIMARY_CRASH, esoc_clink);
	return 0;
}

static int mdm_rproc_shutdown(struct rproc *rproc)
{
	int ret = 0;
	struct esoc_clink *esoc_clink = container_of(rproc->dev.parent, struct esoc_clink, dev);
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);
	const struct esoc_clink_ops * const clink_ops = esoc_clink->clink_ops;
	struct mdm_ctrl *mdm = get_esoc_clink_data(mdm_drv->esoc_clink);

	esoc_mdm_log("Shutdown request from SSR\n");

	mutex_lock(&mdm_drv->poff_lock);
	dev_info(&esoc_clink->dev,
		 "qcom_esoc: rproc shutdown enter (mode=%u crashed=%d sys_state=%d)\n",
		 mdm_drv->mode, atomic_read(&esoc_mdm_crashed), system_state);
	mdm_drv_set_amss_ready(mdm_drv, false);
	if (mdm_drv->mode == CRASH || mdm_drv->mode == PEER_CRASH) {
		unsigned long flags;
		unsigned int max_retries = READ_ONCE(esoc_ssr_max_retries);
		bool is_silent_hang, ssr_active, ssr_latched;
		bool system_stopping = (system_state == SYSTEM_HALT ||
					system_state == SYSTEM_POWER_OFF ||
					system_state == SYSTEM_RESTART);
		bool skip_debug;

		spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
		is_silent_hang = mdm_drv->silent_hang_pending;
		ssr_active = mdm_drv->ssr_in_progress;
		ssr_latched = mdm_drv->ssr_failed_latched;
		spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

		skip_debug = is_silent_hang || system_stopping ||
			     max_retries == 0 || ssr_latched || !ssr_active;

		esoc_mdm_log("Shutdown in crash mode (silent=%d skip_debug=%d ssr_active=%d max_retries=%u latched=%d sys_state=%d)\n",
			     is_silent_hang, skip_debug, ssr_active,
			     max_retries, ssr_latched, system_state);

		/*
		 * Always block BAR0 MMIO and tear down MHI / suspend PCIe RC2
		 * BEFORE resetting or signaling the modem to prevent AXI hang.
		 */
		atomic_set(&esoc_mdm_crashed, 1);
		smp_wmb();
		esoc_client_link_power_off(esoc_clink, ESOC_HOOK_MDM_CRASH);

		if (is_silent_hang) {
			/*
			 * Controlled silent-hang recovery: disable IRQs, drop
			 * AP2MDM_STATUS, notify mdm_helper, issue SPMI warm
			 * reset, and wait for MDM2AP_STATUS / MDM2AP_ERRFATAL
			 * to settle low before ESOC_PWR_ON.
			 */
			mdm_prepare_silent_hang_shutdown(esoc_clink);
			mdm_drv->mode = PWR_OFF;
		} else if (skip_debug) {
			/*
			 * Skip ESOC_PREPARE_DEBUG (AP2MDM_ERRFATAL=1 / IN_DEBUG)
			 * when SSR is disabled/latched/inactive or during
			 * system halt/reboot; power off cleanly via
			 * ESOC_FORCE_PWR_OFF -> PWR_OFF.
			 */
			dev_info(&esoc_clink->dev,
				 "qcom_esoc: crash shutdown -> ESOC_FORCE_PWR_OFF (silent=%d ssr_active=%d max_retries=%u latched=%d sys_state=%d)\n",
				 is_silent_hang, ssr_active, max_retries,
				 ssr_latched, system_state);
			esoc_mdm_log("Crash shutdown: skipping ESOC_PREPARE_DEBUG, executing ESOC_FORCE_PWR_OFF\n");
			ret = clink_ops->cmd_exe(ESOC_FORCE_PWR_OFF, esoc_clink);
			if (ret) {
				dev_err(&esoc_clink->dev,
					"qcom_esoc: crash force power off failed: %d\n",
					ret);
				goto unlock;
			}
			mdm_drv->mode = PWR_OFF;
		} else {
			/*
			 * Disable modem IRQs and clear mdm->ready before
			 * waiting for MDM2AP_STATUS to drop so controlled
			 * crash shutdown does not emit a spurious
			 * ESOC_UNEXPECTED_RESET event.
			 */
			mdm_disable_irqs(mdm);
			mdm->ready = false;
			esoc_clink_queue_request(ESOC_REQ_CRASH_SHUTDOWN, esoc_clink);
			mdm_wait_for_status_low(mdm, false);
			if (mdm_dbg_stall_cmd(ESOC_PREPARE_DEBUG)) {
				/* We want to mask debug command.
				 * In this case return success
				 * to move to next stage
				 */
				goto unlock;
			}

			esoc_mdm_log("Executing the ESOC_PREPARE_DEBUG command\n");
			ret = clink_ops->cmd_exe(ESOC_PREPARE_DEBUG, esoc_clink);
			if (ret) {
				esoc_mdm_log("ESOC_PREPARE_DEBUG command failed\n");
				dev_err(&esoc_clink->dev, "failed to enter debug\n");
				goto unlock;
			}
			mdm_drv->mode = IN_DEBUG;
		}
	} else {
		esoc_mdm_log("Graceful shutdown mode\n");
		if (mdm_drv->mode == PWR_OFF) {
			esoc_mdm_log("mdm already powered-off\n");
			goto unlock;
		}
		/*
		 * Mark SHUTDOWN (<= CRASH) before tearing down MHI so any
		 * errfatal edge emitted by SDX55M while PCIe/MHI goes down
		 * does not queue a spurious SSR work item.
		 */
		mdm_drv->mode = SHUTDOWN;
		/*
		 * Always tear down MHI and suspend PCIe RC2 BEFORE resetting
		 * or powering off SDX55M to prevent dead-link PCIe BAR0 MMIO hang.
		 */
		esoc_client_link_power_off(esoc_clink, ESOC_HOOK_MDM_DOWN);
		esoc_mdm_log("Executing the ESOC_FORCE_PWR_OFF command\n");
		ret = clink_ops->cmd_exe(ESOC_FORCE_PWR_OFF, esoc_clink);
		if (ret) {
			esoc_mdm_log(
			"Executing the ESOC_FORCE_PWR_OFF command failed\n");
			dev_err(&esoc_clink->dev, "failed to exe force power off\n");
			goto unlock;
		}
		mdm_drv->mode = PWR_OFF;
	}
	esoc_mdm_log("Shutdown completed\n");

unlock:
	dev_info(&esoc_clink->dev,
		 "qcom_esoc: rproc shutdown exit (mode=%u ret=%d)\n",
		 mdm_drv->mode, ret);
	mutex_unlock(&mdm_drv->poff_lock);
	if (ret)
		mdm_ssr_finalize(mdm_drv, ret);
	return ret;
}

static void mdm_subsys_retry_powerup_cleanup(struct esoc_clink *esoc_clink, unsigned int poff_flags)
{
	struct mdm_ctrl *mdm = get_esoc_clink_data(esoc_clink);
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);

	esoc_mdm_log("Doing cleanup\n");

	esoc_client_link_power_off(esoc_clink, poff_flags);
	mdm_drv_set_amss_ready(mdm_drv, false);
	mdm_disable_irqs(mdm);
	mdm_drv->pon_state = PON_INIT;
	mdm_drv->mode = PWR_OFF;
	reinit_completion(&mdm_drv->pon_done);
	reinit_completion(&mdm_drv->ssr_ready);
	reinit_completion(&mdm_drv->req_eng_wait);
}

/* Returns 0 to proceed towards another retry, or an error code to quit */
static int mdm_handle_boot_fail(struct esoc_clink *esoc_clink, u8 *pon_trial)
{
	struct mdm_ctrl *mdm = get_esoc_clink_data(esoc_clink);
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);

	if (*pon_trial == atomic_read(&mdm_drv->n_pon_tries)) {
		esoc_mdm_log("Reached max. number of boot trials\n");
		atomic_set(&mdm_drv->boot_fail_action, esoc_allow_panic ?
			   BOOT_FAIL_ACTION_PANIC : BOOT_FAIL_ACTION_NOP);
	}

	switch (atomic_read(&mdm_drv->boot_fail_action)) {
	case BOOT_FAIL_ACTION_RETRY:
		mdm_subsys_retry_powerup_cleanup(esoc_clink, 0);
		esoc_mdm_log("Request to retry a warm reset\n");
		(*pon_trial)++;
		break;
	/*
	 * Issue a shutdown here and rerun the powerup again.
	 * This way it becomes a cold reset. Else, we end up
	 * issuing a cold reset & a warm reset back to back.
	 */
	case BOOT_FAIL_ACTION_COLD_RESET:
		mdm_subsys_retry_powerup_cleanup(esoc_clink, ESOC_HOOK_MDM_DOWN);
		esoc_mdm_log("Doing cold reset by power-down and warm reset\n");
		(*pon_trial)++;
		mdm_power_down(mdm);
		break;
	case BOOT_FAIL_ACTION_S3_RESET:
		mdm_subsys_retry_powerup_cleanup(esoc_clink, ESOC_HOOK_MDM_DOWN);
		esoc_mdm_log("Doing an S3 reset\n");
		(*pon_trial)++;
		mdm_power_down(mdm);
		msleep(S3_RESET_DELAY_MS);
		break;
	case BOOT_FAIL_ACTION_PANIC:
		if (esoc_allow_panic) {
			esoc_mdm_log("Calling panic!!\n");
			panic("Panic requested on external modem boot failure\n");
		}
		esoc_mdm_log("Panic suppressed (allow_panic=0); acting as NOP\n");
		dev_err(&esoc_clink->dev, "boot failed; AP panic suppressed\n");
		fallthrough;
	case BOOT_FAIL_ACTION_NOP:
		esoc_mdm_log("Leaving the modem in its curent state\n");
		/*
		 * Reset IRQ masks and completions (no power-off hooks, no reset)
		 * so that a later powerup does not consume a stale pon_done.
		 */
		mdm_subsys_retry_powerup_cleanup(esoc_clink, 0);
		return -EIO;
	case BOOT_FAIL_ACTION_SHUTDOWN:
	default:
		mdm_subsys_retry_powerup_cleanup(esoc_clink, ESOC_HOOK_MDM_DOWN);
		esoc_mdm_log("Shutdown the modem and quit\n");
		mdm_power_down(mdm);
		return -EIO;
	}

	return 0;
}

static int mdm_rproc_powerup(struct rproc *rproc)
{
	int ret = 0;
	struct esoc_clink *esoc_clink = container_of(rproc->dev.parent, struct esoc_clink, dev);
	struct mdm_drv *mdm_drv = esoc_get_drv_data(esoc_clink);
	const struct esoc_clink_ops * const clink_ops = esoc_clink->clink_ops;
	unsigned int timeout_ms = ESOC_COLD_PON_TIMEOUT_MS;
	unsigned long flags;
	bool in_ssr;
	u8 pon_trial = 0;

	spin_lock_irqsave(&mdm_drv->ssr_lock, flags);
	in_ssr = mdm_drv->ssr_in_progress;
	spin_unlock_irqrestore(&mdm_drv->ssr_lock, flags);

	esoc_mdm_log("Powerup request from SSR (in_ssr=%d)\n", in_ssr);

	do {
		unsigned int hook_flags = 0;

		esoc_mdm_log("Boot trial: %d\n", pon_trial);
		if (!esoc_clink->auto_boot &&
			!esoc_req_eng_enabled(esoc_clink)) {
			esoc_mdm_log("Wait for req eng registration\n");
			dev_dbg(&esoc_clink->dev, "Wait for req eng registration\n");
			/* killable: an opener of /dev/subsys_esoc0 can be killed */
			if (wait_for_completion_killable(&mdm_drv->req_eng_wait)) {
				esoc_mdm_log("Req eng wait killed\n");
				ret = -EINTR;
				goto out_finalize;
			}
		}
		esoc_mdm_log("Req eng available\n");

		/*
		 * Reset completions and pon_state BEFORE issuing ESOC_PWR_ON so
		 * Warm-SSR never consumes a stale PON_SUCCESS from the prior boot.
		 */
		mdm_drv->pon_state = PON_INIT;
		mdm_drv_set_amss_ready(mdm_drv, false);
		reinit_completion(&mdm_drv->pon_done);
		reinit_completion(&mdm_drv->ssr_ready);

		if (mdm_drv->mode == PWR_OFF) {
			esoc_mdm_log("In normal power-on mode\n");
			if (mdm_dbg_stall_cmd(ESOC_PWR_ON)) {
				ret = -EBUSY;
				goto out_finalize;
			}
			/*
			 * On mainline 6.18 qcom-pcie, PCIe2 is already up from
			 * early probe. Ensure the link is safely suspended
			 * (idempotent if already down during SSR) before PMX55
			 * resets SDX55M.
			 */
			esoc_client_link_power_off(esoc_clink, ESOC_HOOK_MDM_DOWN);
			esoc_mdm_log("Executing the ESOC_PWR_ON command\n");
			ret = clink_ops->cmd_exe(ESOC_PWR_ON, esoc_clink);
			if (ret) {
				esoc_mdm_log("ESOC_PWR_ON command failed\n");
				dev_err(&esoc_clink->dev, "pwr on fail\n");
				goto out_finalize;
			}
			hook_flags = in_ssr ? ESOC_HOOK_MDM_CRASH : 0;
			ret = esoc_client_link_power_on(esoc_clink, hook_flags);
		} else if (mdm_drv->mode == IN_DEBUG) {
			esoc_mdm_log("In SSR power-on mode\n");
			esoc_mdm_log("Executing the ESOC_EXIT_DEBUG command\n");
			ret = clink_ops->cmd_exe(ESOC_EXIT_DEBUG, esoc_clink);
			if (ret) {
				esoc_mdm_log("ESOC_EXIT_DEBUG command failed\n");
				dev_err(&esoc_clink->dev, "cannot exit debug mode\n");
				goto out_finalize;
			}
			mdm_drv->mode = PWR_OFF;
			esoc_mdm_log("Executing the ESOC_PWR_ON command\n");
			ret = clink_ops->cmd_exe(ESOC_PWR_ON, esoc_clink);
			if (ret) {
				dev_err(&esoc_clink->dev, "pwr on fail\n");
				goto out_finalize;
			}
			hook_flags = ESOC_HOOK_MDM_CRASH;
			ret = esoc_client_link_power_on(esoc_clink, hook_flags);
		}

		if (ret) {
			dev_err(&esoc_clink->dev,
				"qcom_esoc: link power_on failed (%d); aborting boot trial %u\n",
				ret, pon_trial);
			ret = mdm_handle_boot_fail(esoc_clink, &pon_trial);
			if (ret)
				goto out_finalize;
			continue;
		}

		if (esoc_clink->auto_boot)
			timeout_ms = ESOC_AUTO_PON_TIMEOUT_MS;
		else if (in_ssr)
			timeout_ms = READ_ONCE(esoc_ssr_pon_timeout_ms);
		else
			timeout_ms = ESOC_COLD_PON_TIMEOUT_MS;

		esoc_mdm_log("Modem turned-on. Waiting (%ums) for pon_done notification..\n",
			     timeout_ms);
		ret = wait_for_completion_killable_timeout(&mdm_drv->pon_done,
							   msecs_to_jiffies(timeout_ms));
		if (ret < 0) {
			esoc_mdm_log("pon_done wait killed; cleaning up\n");
			dev_err(&esoc_clink->dev, "powerup aborted by signal\n");
			mdm_subsys_retry_powerup_cleanup(esoc_clink, 0);
			ret = -EINTR;
			goto out_finalize;
		}
		if (mdm_drv->pon_state == PON_FAIL || ret == 0) {
			dev_err(&esoc_clink->dev, "booting failed (pon_state=%d ret=%d)\n",
				mdm_drv->pon_state, ret);
			esoc_mdm_log("booting failed (pon_state=%d ret=%d)\n",
				     mdm_drv->pon_state, ret);
			ret = mdm_handle_boot_fail(esoc_clink, &pon_trial);
			if (ret)
				goto out_finalize;
		} else if (mdm_drv->pon_state == PON_RETRY) {
			esoc_mdm_log("Boot failed. Doing cleanup and attempting to retry\n");
			mdm_subsys_retry_powerup_cleanup(esoc_clink, 0);
		} else if (mdm_drv->pon_state == PON_SUCCESS) {
			ret = 0;
			break;
		}
	} while (pon_trial <= atomic_read(&mdm_drv->n_pon_tries));

	if (mdm_drv->pon_state != PON_SUCCESS && ret == 0)
		ret = -EIO;

	/*
	 * Synchronize rproc_boot() completion with MHI AMSS channel readiness
	 * (IPCR/EFS/IP_HW0/RMNET_CTL + rmnet_mhi0) so userspace clients such as
	 * per_proxy/qcrild never observe ONLINE before QRTR/data transports are
	 * bound.
	 */
	if (!ret && mdm_drv->pon_state == PON_SUCCESS) {
		unsigned int amss_ms = READ_ONCE(esoc_amss_ready_timeout_ms);

		if (amss_ms > 0 && esoc_clink->client_hook[ESOC_MHI_HOOK]) {
			int amss_ret = mdm_drv_wait_amss_ready(mdm_drv, amss_ms);

			if (amss_ret == -EINTR) {
				dev_warn(&esoc_clink->dev,
					 "qcom_esoc: MHI AMSS readiness wait interrupted\n");
			} else if (amss_ret) {
				dev_warn(&esoc_clink->dev,
					 "qcom_esoc: MHI AMSS channels not ready within %ums after ESOC_BOOT_DONE (ret=%d); proceeding\n",
					 amss_ms, amss_ret);
			} else {
				dev_info(&esoc_clink->dev,
					 "qcom_esoc: MHI AMSS channels ready; completing rproc_boot\n");
			}
		}
	}

out_finalize:
	if (in_ssr)
		mdm_ssr_finalize(mdm_drv, ret);

	return ret;
}

static int mdm_rproc_elf_load_segments(struct rproc *rproc, const struct firmware *fw)
{
	return 0;
}

static int mdm_register_ssr(struct esoc_clink *esoc_clink)
{

	esoc_clink->ops.stop = mdm_rproc_shutdown;
	esoc_clink->ops.start = mdm_rproc_powerup;
	esoc_clink->ops.panic = mdm_rproc_panic;
	esoc_clink->ops.load = mdm_rproc_elf_load_segments;
	return esoc_clink_register_rproc(esoc_clink);
}

static int esoc_ssr_probe(struct esoc_clink *esoc_clink, struct esoc_drv *drv)
{
	int ret;
	struct mdm_drv *mdm_drv;
	struct mdm_drv_data *data;
	struct esoc_eng *esoc_eng;

	data = esoc_device_get_match_data(&esoc_clink->dev);
	if (IS_ERR(data)) {
		dev_err(&esoc_clink->dev, "esoc match data failed: %ld\n", PTR_ERR(data));
		return PTR_ERR(data);
	}

	esoc_clink->fw = data->fw;

	mdm_drv = devm_kzalloc(&esoc_clink->dev, sizeof(*mdm_drv), GFP_KERNEL);
	if (!mdm_drv)
		return -ENOMEM;
	/*
	 * Initialise all state before the cmd engine (event callbacks)
	 * and the rproc (start/stop callbacks) become reachable.
	 */
	mutex_init(&mdm_drv->poff_lock);
	mutex_init(&mdm_drv->early_boot_lock);
	spin_lock_init(&mdm_drv->ssr_lock);
	init_completion(&mdm_drv->pon_done);
	init_completion(&mdm_drv->ssr_ready);
	init_completion(&mdm_drv->req_eng_wait);
	init_waitqueue_head(&mdm_drv->amss_wq);
	atomic_set(&mdm_drv->amss_ready_state, 0);
	INIT_WORK(&mdm_drv->ssr_work, mdm_ssr_fn);
	INIT_DELAYED_WORK(&mdm_drv->early_boot_work, mdm_early_boot_fn);
	mdm_drv->esoc_clink = esoc_clink;
	mdm_drv->mode = PWR_OFF;
	mdm_drv->pon_state = PON_INIT;
	atomic_set(&mdm_drv->boot_fail_action, BOOT_FAIL_ACTION_DEF);
	atomic_set(&mdm_drv->n_pon_tries, ESOC_DEF_PON_REQ);
	mdm_drv->mdm_queue = alloc_workqueue("mdm_drv_queue", 0, 0);
	if (!mdm_drv->mdm_queue) {
		dev_err(&esoc_clink->dev, "could not create mdm_queue\n");
		return -ENOMEM;
	}
	esoc_set_drv_data(esoc_clink, mdm_drv);
	if (esoc_clink->id < ESOC_DEV_MAX) {
		unsigned long flags;

		spin_lock_irqsave(&esoc_drv_table_lock, flags);
		esoc_drv_table[esoc_clink->id] = mdm_drv;
		spin_unlock_irqrestore(&esoc_drv_table_lock, flags);
	}
	esoc_eng = &mdm_drv->cmd_eng;
	esoc_eng->handle_clink_evt = mdm_handle_clink_evt;
	ret = esoc_clink_register_cmd_eng(esoc_clink, esoc_eng);
	if (ret) {
		dev_err(&esoc_clink->dev, "failed to register cmd engine\n");
		goto queue_err;
	}
	ret = mdm_register_ssr(esoc_clink);
	if (ret)
		goto ssr_err;
	ret = sm8250_esoc_subsys_register(esoc_clink->pdev, esoc_clink);
	if (ret)
		dev_warn(&esoc_clink->dev, "sm8250_esoc_subsys_register failed: %d\n", ret);
	mdm_drv->esoc_restart.notifier_call = esoc_msm_restart_handler;
	ret = register_reboot_notifier(&mdm_drv->esoc_restart);
	if (ret)
		dev_err(&esoc_clink->dev, "register for reboot failed\n");

	ret = register_dbg_req_eng(esoc_clink);
	if (ret)
		dev_err(&esoc_clink->dev, "Failed to register esoc dbg req eng\n");
	return 0;
ssr_err:
	esoc_clink_unregister_cmd_eng(esoc_clink, esoc_eng);
queue_err:
	if (esoc_clink->id < ESOC_DEV_MAX) {
		unsigned long flags;

		spin_lock_irqsave(&esoc_drv_table_lock, flags);
		if (esoc_drv_table[esoc_clink->id] == mdm_drv)
			esoc_drv_table[esoc_clink->id] = NULL;
		spin_unlock_irqrestore(&esoc_drv_table_lock, flags);
	}
	esoc_set_drv_data(esoc_clink, NULL);
	destroy_workqueue(mdm_drv->mdm_queue);
	return ret;
}

static int esoc_ssr_remove(struct esoc_clink *esoc_clink, struct esoc_drv *drv)
{
	int ret;
	struct mdm_drv *mdm_drv;

	mdm_drv = esoc_get_drv_data(esoc_clink);
	mutex_lock(&mdm_drv->early_boot_lock);
	WRITE_ONCE(mdm_drv->early_boot_claimed, true);
	mutex_unlock(&mdm_drv->early_boot_lock);
	cancel_delayed_work_sync(&mdm_drv->early_boot_work);
	{
		bool drop_ref = false;

		mutex_lock(&mdm_drv->early_boot_lock);
		if (mdm_drv->early_boot_held) {
			mdm_drv->early_boot_held = false;
			drop_ref = true;
		}
		mutex_unlock(&mdm_drv->early_boot_lock);
		if (drop_ref && esoc_clink->rproc)
			rproc_shutdown(esoc_clink->rproc);
	}
	/* rproc_del() may call ->stop(), which still needs drvdata */
	sm8250_esoc_subsys_unregister();
	esoc_clink_unregister_rproc(esoc_clink);
	esoc_clink_unregister_cmd_eng(esoc_clink, &mdm_drv->cmd_eng);
	if (esoc_clink->id < ESOC_DEV_MAX) {
		unsigned long flags;

		spin_lock_irqsave(&esoc_drv_table_lock, flags);
		if (esoc_drv_table[esoc_clink->id] == mdm_drv)
			esoc_drv_table[esoc_clink->id] = NULL;
		spin_unlock_irqrestore(&esoc_drv_table_lock, flags);
	}
	esoc_set_drv_data(esoc_clink, NULL);
	if (mdm_drv->mdm_queue)
		destroy_workqueue(mdm_drv->mdm_queue);
	ret = unregister_reboot_notifier(&mdm_drv->esoc_restart);
	if (ret)
		dev_err(&esoc_clink->dev, "unregister reboot notifier failed\n");

	unregister_dbg_req_eng(esoc_clink);

	return 0;
}

struct mdm_drv_data mdm_9x55 = {
	.fw = "mdm9x55/sbl1.mbn",
};

struct mdm_drv_data sdx_50m = {
	.fw = "sdx50m/sbl1.mbn",
};

struct mdm_drv_data sdx_55m = {
	.fw = "sdx55m/sbl1.mbn",
};

struct mdm_drv_data sdx_lemur = {
	.fw = "sdx65m/xbl.elf",
};

struct mdm_drv_data sdx_pinn = {
	.fw = "sdx75m/xbl_s.melf",
};

struct mdm_drv_data sdx_baagha = {
	.fw = "sdx35m/xbl.elf",
};

struct esoc_compat compat_table[] = {
	{
		.name = "MDM9x55",
		.data = &mdm_9x55,
	},
	{
		.name = "SDX50M",
		.data = &sdx_50m,
	},
	{
		.name = "SDX55M",
		.data = &sdx_55m,
	},
	{
		.name = "SDXLEMUR",
		.data = &sdx_lemur,
	},
	{
		.name = "SDXPINN",
		.data = &sdx_pinn,
	},
	{
		.name = "SDXBAAGHA",
		.data = &sdx_baagha,
	},
};

static struct esoc_drv esoc_ssr_drv = {
	.owner = THIS_MODULE,
	.probe = esoc_ssr_probe,
	.remove = esoc_ssr_remove,
	.compat_table = compat_table,
	.compat_entries = ARRAY_SIZE(compat_table),
	.driver = {
		.name = "mdm-4x",
	},
};

int __init mdm_drv_init(void)
{
	int ret;

	ret = mdm_dbg_eng_init();
	if (ret) {
		debug_init_done = false;
		pr_err("esoc dbg engine failure\n");
	} else {
		debug_init_done = true;
		pr_debug("esoc dbg engine initialized\n");
	}

	ret = esoc_driver_register(&esoc_ssr_drv);
	if (ret) {
		pr_err("esoc ssr driver registration failed\n");
		mdm_dbg_eng_exit();
	}

	return ret;
}

void mdm_drv_exit(void)
{
	esoc_driver_unregister(&esoc_ssr_drv);
	mdm_dbg_eng_exit();
}
