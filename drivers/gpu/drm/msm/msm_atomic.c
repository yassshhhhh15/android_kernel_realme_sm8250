// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2014 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include <linux/of.h>
#include <linux/sm8250_oplus_ofp.h>

#include <drm/drm_atomic_uapi.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_vblank.h>

#include "msm_atomic_trace.h"
#include "msm_drv.h"
#include "msm_gem.h"
#include "msm_kms.h"

/*
 * Helpers to control vblanks while we flush.. basically just to ensure
 * that vblank accounting is switched on, so we get valid seqn/timestamp
 * on pageflip events (if requested)
 */

static unsigned vblank_get(struct msm_kms *kms, unsigned crtc_mask)
{
	struct drm_crtc *crtc;
	unsigned active_mask = 0;

	for_each_crtc_mask(kms->dev, crtc, crtc_mask) {
		if (!crtc->state->active)
			continue;
		drm_crtc_vblank_get(crtc);
		active_mask |= drm_crtc_mask(crtc);
	}
	return active_mask;
}

static void vblank_put(struct msm_kms *kms, unsigned active_mask)
{
	struct drm_crtc *crtc;

	for_each_crtc_mask(kms->dev, crtc, active_mask)
		drm_crtc_vblank_put(crtc);
}

static void lock_crtcs(struct msm_kms *kms, unsigned int crtc_mask)
{
	int crtc_index;
	struct drm_crtc *crtc;

	for_each_crtc_mask(kms->dev, crtc, crtc_mask) {
		crtc_index = drm_crtc_index(crtc);
		mutex_lock_nested(&kms->commit_lock[crtc_index], crtc_index);
	}
}

static void unlock_crtcs(struct msm_kms *kms, unsigned int crtc_mask)
{
	struct drm_crtc *crtc;

	for_each_crtc_mask_reverse(kms->dev, crtc, crtc_mask)
		mutex_unlock(&kms->commit_lock[drm_crtc_index(crtc)]);
}

static void msm_atomic_async_commit(struct msm_kms *kms, int crtc_idx)
{
	unsigned crtc_mask = BIT(crtc_idx);

	trace_msm_atomic_async_commit_start(crtc_mask);

	lock_crtcs(kms, crtc_mask);

	if (!(kms->pending_crtc_mask & crtc_mask)) {
		unlock_crtcs(kms, crtc_mask);
		goto out;
	}

	kms->pending_crtc_mask &= ~crtc_mask;

	kms->funcs->enable_commit(kms);

	{
		unsigned vbl_mask = vblank_get(kms, crtc_mask);

		trace_msm_atomic_flush_commit(crtc_mask);
		kms->funcs->flush_commit(kms, crtc_mask);

		trace_msm_atomic_wait_flush_start(crtc_mask);
		kms->funcs->wait_flush(kms, crtc_mask);
		trace_msm_atomic_wait_flush_finish(crtc_mask);

		vblank_put(kms, vbl_mask);
	}

	kms->funcs->complete_commit(kms, crtc_mask);
	unlock_crtcs(kms, crtc_mask);
	kms->funcs->disable_commit(kms);

out:
	trace_msm_atomic_async_commit_finish(crtc_mask);
}

static void msm_atomic_pending_work(struct kthread_work *work)
{
	struct msm_pending_timer *timer = container_of(work,
			struct msm_pending_timer, work.work);

	msm_atomic_async_commit(timer->kms, timer->crtc_idx);
}

int msm_atomic_init_pending_timer(struct msm_pending_timer *timer,
		struct msm_kms *kms, int crtc_idx)
{
	timer->kms = kms;
	timer->crtc_idx = crtc_idx;

	timer->worker = kthread_run_worker(0, "atomic-worker-%d", crtc_idx);
	if (IS_ERR(timer->worker)) {
		int ret = PTR_ERR(timer->worker);
		timer->worker = NULL;
		return ret;
	}
	sched_set_fifo(timer->worker->task);

	msm_hrtimer_work_init(&timer->work, timer->worker,
			      msm_atomic_pending_work,
			      CLOCK_MONOTONIC, HRTIMER_MODE_ABS);

	return 0;
}

void msm_atomic_destroy_pending_timer(struct msm_pending_timer *timer)
{
	if (timer->worker)
		kthread_destroy_worker(timer->worker);
}

static bool can_do_async(struct drm_atomic_state *state,
		struct drm_crtc **async_crtc)
{
	struct drm_connector_state *connector_state;
	struct drm_connector *connector;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	int i, num_crtcs = 0;

	if (!(state->legacy_cursor_update || state->async_update))
		return false;

	/* any connector change, means slow path: */
	for_each_new_connector_in_state(state, connector, connector_state, i)
		return false;

	for_each_new_crtc_in_state(state, crtc, crtc_state, i) {
		if (drm_atomic_crtc_needs_modeset(crtc_state))
			return false;
		if (!crtc_state->active)
			return false;
		if (++num_crtcs > 1)
			return false;
		*async_crtc = crtc;
	}

	return true;
}

/* Get bitmask of crtcs that will need to be flushed.  The bitmask
 * can be used with for_each_crtc_mask() iterator, to iterate
 * effected crtcs without needing to preserve the atomic state.
 */
static unsigned get_crtc_mask(struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	unsigned i, mask = 0;

	for_each_new_crtc_in_state(state, crtc, crtc_state, i)
		mask |= drm_crtc_mask(crtc);

	return mask;
}

int msm_atomic_check(struct drm_device *dev, struct drm_atomic_state *state)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	struct drm_crtc_state *old_crtc_state, *new_crtc_state;
	struct drm_crtc *crtc;
	int i, ret = 0;

	/*
	 * FIXME: stop setting allow_modeset and move this check to the DPU
	 * driver.
	 */
	for_each_oldnew_crtc_in_state(state, crtc, old_crtc_state,
				      new_crtc_state, i) {
		if ((old_crtc_state->ctm && !new_crtc_state->ctm) ||
		    (!old_crtc_state->ctm && new_crtc_state->ctm)) {
			new_crtc_state->mode_changed = true;
			state->allow_modeset = true;
		}
	}

	if (kms && kms->funcs && kms->funcs->check_mode_changed)
		ret = kms->funcs->check_mode_changed(kms, state);
	if (ret)
		return ret;

	return drm_atomic_helper_check(dev, state);
}

static int msm_atomic_wait_commit(struct drm_crtc_commit *commit, bool wait_flip)
{
	struct completion *comp;
	long ret;

	if (!commit)
		return 0;

	comp = wait_flip ? &commit->flip_done : &commit->hw_done;
	if (try_wait_for_completion(comp))
		return 0;

	drm_crtc_commit_get(commit);
	ret = wait_for_completion_interruptible_timeout(comp,
							msecs_to_jiffies(500));
	drm_crtc_commit_put(commit);
	if (ret < 0)
		return ret;

	return 0;
}

struct msm_rt_commit_work {
	struct kthread_work work;
	struct drm_atomic_state *state;
};

static void msm_rt_commit_work_fn(struct kthread_work *work)
{
	struct msm_rt_commit_work *cw = container_of(work,
						     struct msm_rt_commit_work,
						     work);
	struct drm_atomic_state *state = cw->state;

	kfree(cw);
	drm_atomic_helper_wait_for_fences(state->dev, state, false);
	drm_atomic_helper_wait_for_dependencies(state);
	msm_atomic_commit_tail(state);
	drm_atomic_helper_commit_cleanup_done(state);
	drm_atomic_state_put(state);
}

static bool msm_atomic_needs_sync(struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_crtc_state, *new_crtc_state;
	int i;

	for_each_oldnew_crtc_in_state(state, crtc, old_crtc_state, new_crtc_state, i) {
		if (drm_atomic_crtc_needs_modeset(new_crtc_state) ||
		    old_crtc_state->mode_blob != new_crtc_state->mode_blob)
			return true;
	}
	return false;
}

/*
 * Legacy QCOM SDM submits back-to-back nonblocking commits (including
 * NullCommit/PowerOff) expecting the driver to serialize against an
 * in-flight frame instead of failing with -EBUSY inside setup_commit().
 */
int msm_atomic_commit(struct drm_device *dev, struct drm_atomic_state *state,
		      bool nonblock)
{
	if (nonblock && of_machine_is_compatible("qcom,sm8250")) {
		struct drm_crtc *crtc;
		struct drm_crtc_state *old_crtc_state;
		struct drm_connector *conn;
		struct drm_connector_state *old_conn_state;
		struct drm_plane *plane;
		struct drm_plane_state *old_plane_state;
		bool wait_flip = msm_atomic_needs_sync(state);
		int i, ret;

		for_each_old_crtc_in_state(state, crtc, old_crtc_state, i) {
			struct drm_crtc_commit *commit = NULL;

			spin_lock(&crtc->commit_lock);
			commit = list_first_entry_or_null(&crtc->commit_list,
							  struct drm_crtc_commit,
							  commit_entry);
			if (commit)
				drm_crtc_commit_get(commit);
			spin_unlock(&crtc->commit_lock);

			if (commit) {
				ret = msm_atomic_wait_commit(commit, wait_flip);
				drm_crtc_commit_put(commit);
				if (ret)
					return ret;
			}
		}

		for_each_old_connector_in_state(state, conn, old_conn_state, i) {
			ret = msm_atomic_wait_commit(old_conn_state->commit, wait_flip);
			if (ret)
				return ret;
		}

		for_each_old_plane_in_state(state, plane, old_plane_state, i) {
			ret = msm_atomic_wait_commit(old_plane_state->commit, wait_flip);
			if (ret)
				return ret;
		}

		if (!state->async_update) {
			struct msm_drm_private *priv = dev->dev_private;
			struct msm_kms *kms = priv ? priv->kms : NULL;
			struct msm_rt_commit_work *cw;

			if (kms && kms->commit_workers[0]) {
				cw = kmalloc(sizeof(*cw), GFP_KERNEL);
				if (cw) {
					ret = drm_atomic_helper_setup_commit(state, true);
					if (ret) {
						kfree(cw);
						return ret;
					}
					ret = drm_atomic_helper_prepare_planes(dev, state);
					if (ret) {
						kfree(cw);
						return ret;
					}
					ret = drm_atomic_helper_swap_state(state, true);
					if (ret) {
						drm_atomic_helper_unprepare_planes(dev, state);
						kfree(cw);
						return ret;
					}
					drm_atomic_state_get(state);
					kthread_init_work(&cw->work, msm_rt_commit_work_fn);
					cw->state = state;
					i = atomic_inc_return(&kms->commit_worker_idx) &
					    (MSM_COMMIT_WORKERS - 1);
					kthread_queue_work(kms->commit_workers[i], &cw->work);
					return 0;
				}
			}
		}
	}

	return drm_atomic_helper_commit(dev, state, nonblock);
}

static bool msm_state_has_active_fb(struct drm_atomic_state *state)
{
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	int i;

	for_each_new_plane_in_state(state, plane, ps, i) {
		if (ps->fb && ps->crtc)
			return true;
	}

	return false;
}

/* An imported buffer is a handoff marker, not proof of visible content. */
static u32 msm_handoff_fb(struct drm_atomic_state *state, bool async)
{
	static unsigned long seen;
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	int i;

	if (READ_ONCE(seen) == (BIT(0) | BIT(1)))
		return 0;

	for_each_new_plane_in_state(state, plane, ps, i) {
		struct drm_framebuffer *fb = ps->fb;
		struct drm_gem_object *bo;
		bool imported;

		if (!fb || !ps->crtc)
			continue;
		bo = msm_framebuffer_bo(fb, 0);
		imported = bo && drm_gem_is_imported(bo);
		if (test_and_set_bit(imported, &seen))
			continue;
		dev_info(state->dev->dev,
			 "handoff: first fb=%u plane=%s type=%d creator=%s imported=%d async=%d\n",
			 fb->base.id, plane->name, plane->type, fb->comm, imported, async);
		return fb->base.id;
	}

	return 0;
}

void msm_atomic_commit_tail(struct drm_atomic_state *state)
{
	struct drm_device *dev = state->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct msm_kms *kms = priv->kms;
	struct drm_crtc *async_crtc = NULL;
	unsigned crtc_mask = get_crtc_mask(state);
	bool async = can_do_async(state, &async_crtc);
	u32 handoff_fb = msm_handoff_fb(state, async);
	bool has_active_fb = msm_state_has_active_fb(state);

	trace_msm_atomic_commit_tail_start(async, crtc_mask);

	kms->funcs->enable_commit(kms);

	/*
	 * Ensure any previous (potentially async) commit has
	 * completed:
	 */
	lock_crtcs(kms, crtc_mask);
	trace_msm_atomic_wait_flush_start(crtc_mask);
	kms->funcs->wait_flush(kms, crtc_mask);
	trace_msm_atomic_wait_flush_finish(crtc_mask);

	atomic_set(&kms->fault_snapshot_capture, 0);

	/*
	 * Now that there is no in-progress flush, prepare the
	 * current update:
	 */
	if (kms->funcs->prepare_commit)
		kms->funcs->prepare_commit(kms, state);

	/*
	 * Push atomic updates down to hardware:
	 */
	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);

	if (async) {
		struct msm_pending_timer *timer =
			&kms->pending_timers[drm_crtc_index(async_crtc)];

		/* async updates are limited to single-crtc updates: */
		WARN_ON(crtc_mask != drm_crtc_mask(async_crtc));

		/*
		 * Start timer if we don't already have an update pending
		 * on this crtc:
		 */
		if (!(kms->pending_crtc_mask & crtc_mask)) {
			ktime_t vsync_time, wakeup_time;

			kms->pending_crtc_mask |= crtc_mask;

			if (drm_crtc_next_vblank_start(async_crtc, &vsync_time))
				goto fallback;

			wakeup_time = ktime_sub(vsync_time, ms_to_ktime(1));

			msm_hrtimer_queue_work(&timer->work, wakeup_time,
					HRTIMER_MODE_ABS);
		}

		kms->funcs->disable_commit(kms);
		unlock_crtcs(kms, crtc_mask);
		/*
		 * At this point, from drm core's perspective, we
		 * are done with the atomic update, so we can just
		 * go ahead and signal that it is done:
		 */
		drm_atomic_helper_commit_hw_done(state);
		drm_atomic_helper_cleanup_planes(dev, state);

		trace_msm_atomic_commit_tail_finish(async, crtc_mask);

		return;
	}

fallback:
	{
		unsigned vbl_mask;
		bool early_hw_done = of_machine_is_compatible("qcom,sm8250") &&
				     !msm_atomic_needs_sync(state);

		kms->pending_crtc_mask &= ~crtc_mask;

		vbl_mask = vblank_get(kms, crtc_mask);

		trace_msm_atomic_flush_commit(crtc_mask);
		kms->funcs->flush_commit(kms, crtc_mask);
		unlock_crtcs(kms, crtc_mask);

		if (early_hw_done)
			drm_atomic_helper_commit_hw_done(state);

		trace_msm_atomic_wait_flush_start(crtc_mask);
		kms->funcs->wait_flush(kms, vbl_mask);
		trace_msm_atomic_wait_flush_finish(crtc_mask);
		if (handoff_fb)
			dev_info(dev->dev, "handoff: wait_flush returned fb=%u mask=%#x\n",
				 handoff_fb, vbl_mask);
		if (has_active_fb && vbl_mask &&
		    of_machine_is_compatible("qcom,sm8250"))
			oplus_display_post_first_frame();

		vblank_put(kms, vbl_mask);

		lock_crtcs(kms, crtc_mask);
		kms->funcs->complete_commit(kms, crtc_mask);
		unlock_crtcs(kms, crtc_mask);
		kms->funcs->disable_commit(kms);

		if (!early_hw_done)
			drm_atomic_helper_commit_hw_done(state);
		drm_atomic_helper_cleanup_planes(dev, state);
	}

	trace_msm_atomic_commit_tail_finish(async, crtc_mask);
}
