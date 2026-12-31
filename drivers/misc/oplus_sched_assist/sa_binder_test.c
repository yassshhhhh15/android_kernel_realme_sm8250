// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>

#include "sa_binder.h"

static void binder_txn_pack_unpack(struct kunit *test)
{
	u64 w;

	w = sa_btxn_pack(SA_BTXN_TAGGED, SA_BSRC_SYSTEM_STATIC,
			 SA_UX_HEAVY | SA_UX_ANIMATOR, 3, 0xDEADBEEFU);
	KUNIT_EXPECT_EQ(test, sa_btxn_state(w), SA_BTXN_TAGGED);
	KUNIT_EXPECT_EQ(test, sa_btxn_src(w), SA_BSRC_SYSTEM_STATIC);
	KUNIT_EXPECT_EQ(test, sa_btxn_ux(w), (u32)(SA_UX_HEAVY | SA_UX_ANIMATOR));
	KUNIT_EXPECT_EQ(test, sa_btxn_depth(w), 3U);
	KUNIT_EXPECT_EQ(test, sa_btxn_deadline(w), 0xDEADBEEFU);

	w = sa_btxn_with_state(w, SA_BTXN_ACQUIRED);
	KUNIT_EXPECT_EQ(test, sa_btxn_state(w), SA_BTXN_ACQUIRED);
	KUNIT_EXPECT_EQ(test, sa_btxn_src(w), SA_BSRC_SYSTEM_STATIC);
	KUNIT_EXPECT_EQ(test, sa_btxn_ux(w), (u32)(SA_UX_HEAVY | SA_UX_ANIMATOR));
	KUNIT_EXPECT_EQ(test, sa_btxn_depth(w), 3U);
	KUNIT_EXPECT_EQ(test, sa_btxn_deadline(w), 0xDEADBEEFU);

	w = sa_btxn_with_state(w, SA_BTXN_RELEASED);
	KUNIT_EXPECT_EQ(test, sa_btxn_state(w), SA_BTXN_RELEASED);
	KUNIT_EXPECT_EQ(test, sa_btxn_deadline(w), 0xDEADBEEFU);
}

static void binder_time_wraparound(struct kunit *test)
{
	u32 now = U32_MAX - 50U;
	u32 deadline = now + 200U;

	KUNIT_EXPECT_TRUE(test, sa_binder_time_before(now, deadline));
	KUNIT_EXPECT_TRUE(test, sa_binder_time_before(0U, deadline));
	KUNIT_EXPECT_FALSE(test, sa_binder_time_before(deadline, deadline));
	KUNIT_EXPECT_FALSE(test, sa_binder_time_before(deadline + 1U, deadline));
	KUNIT_EXPECT_EQ(test, sa_binder_deadline_max(now + 10U, deadline),
			deadline);
	KUNIT_EXPECT_EQ(test, sa_binder_deadline_max(deadline, now + 10U),
			deadline);
}

static void binder_chain_depth_and_budget(struct kunit *test)
{
	u64 txn = 0, inh = 0;
	u32 now = 1000U;
	u32 root_deadline = now + 200U;
	bool active = false;
	u32 d;

	/* Root sender with static UX creates depth=1, deadline=now+200. */
	KUNIT_ASSERT_EQ(test, sa_binder_eval_sender(SA_UX_LIGHT, 0, 7,
						    now, 200U, &txn), 0);
	KUNIT_EXPECT_EQ(test, sa_btxn_src(txn), SA_BSRC_SYSTEM_STATIC);
	KUNIT_EXPECT_EQ(test, sa_btxn_depth(txn), 1U);
	KUNIT_EXPECT_EQ(test, sa_btxn_deadline(txn), root_deadline);

	/* Chain A -> B -> C -> D up to depth 4 without extending deadline. */
	for (d = 1; d < SA_BINDER_MAX_DEPTH; d++) {
		inh = 0;
		KUNIT_ASSERT_EQ(test, sa_binder_task_apply_inc(
			inh, sa_btxn_ux(txn), sa_btxn_depth(txn),
			sa_btxn_deadline(txn), 9, now + d * 10U,
			&inh, &active), 0);
		KUNIT_EXPECT_TRUE(test, active);
		KUNIT_ASSERT_EQ(test, sa_binder_eval_sender(
			0, inh, 9, now + d * 10U, 200U, &txn), 0);
		KUNIT_EXPECT_EQ(test, sa_btxn_src(txn), SA_BSRC_INHERITED);
		KUNIT_EXPECT_EQ(test, sa_btxn_depth(txn), d + 1U);
		KUNIT_EXPECT_EQ(test, sa_btxn_deadline(txn), root_deadline);
	}

	/* Depth == SA_BINDER_MAX_DEPTH must reject further propagation. */
	inh = 0;
	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_inc(
		inh, sa_btxn_ux(txn), SA_BINDER_MAX_DEPTH,
		root_deadline, 9, now + 50U, &inh, &active), 0);
	KUNIT_EXPECT_EQ(test, sa_binder_eval_sender(0, inh, 9, now + 50U,
						    200U, &txn), -ELOOP);
}

static void binder_expiry_and_exec_isolation(struct kunit *test)
{
	u64 inh = 0, txn = 0;
	bool active = false;

	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_inc(
		0, SA_UX_ANIMATOR, 1, 500U, 42, 400U, &inh, &active), 0);
	KUNIT_EXPECT_EQ(test, sa_binder_eval_task_ux(inh, 42, 450U),
			(u32)(SA_UX_ANIMATOR | SA_TYPE_INHERIT));

	/* Expired deadline hides UX and rejects sender propagation. */
	KUNIT_EXPECT_EQ(test, sa_binder_eval_task_ux(inh, 42, 500U), 0U);
	KUNIT_EXPECT_EQ(test, sa_binder_eval_sender(0, inh, 42, 500U,
						    200U, &txn), -ETIMEDOUT);

	/* Exec generation mismatch hides UX and rejects sender propagation. */
	KUNIT_EXPECT_EQ(test, sa_binder_eval_task_ux(inh, 43, 450U), 0U);
	KUNIT_EXPECT_EQ(test, sa_binder_eval_sender(0, inh, 43, 450U,
						    200U, &txn), -ENOENT);
}

static void binder_reentrancy_and_pool_cleanup(struct kunit *test)
{
	u64 inh = 0;
	bool active = false, inactive = false;

	/* First acquire: 0 -> 1 transitions active. */
	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_inc(
		inh, SA_UX_LIGHT, 1, 1200U, 5, 1000U, &inh, &active), 0);
	KUNIT_EXPECT_TRUE(test, active);
	KUNIT_EXPECT_EQ(test, sa_binh_refs(inh), 1U);

	/* Nested re-entrant acquire: 1 -> 2 merges UX and keeps max depth. */
	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_inc(
		inh, SA_UX_HEAVY, 3, 1150U, 5, 1010U, &inh, &active), 0);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, sa_binh_refs(inh), 2U);
	KUNIT_EXPECT_EQ(test, sa_binh_ux(inh), (u32)(SA_UX_LIGHT | SA_UX_HEAVY));
	KUNIT_EXPECT_EQ(test, sa_binh_depth(inh), 3U);
	KUNIT_EXPECT_EQ(test, sa_binh_deadline(inh), 1200U);

	/* Inner release: 2 -> 1 stays active. */
	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_dec(inh, &inh, &inactive), 0);
	KUNIT_EXPECT_FALSE(test, inactive);
	KUNIT_EXPECT_EQ(test, sa_binh_refs(inh), 1U);

	/* Outer release: 1 -> 0 clears entire word so pool thread has no residue. */
	KUNIT_ASSERT_EQ(test, sa_binder_task_apply_dec(inh, &inh, &inactive), 0);
	KUNIT_EXPECT_TRUE(test, inactive);
	KUNIT_EXPECT_EQ(test, inh, 0ULL);

	/* Underflow rejected cleanly without mutating zero state. */
	KUNIT_EXPECT_EQ(test, sa_binder_task_apply_dec(inh, &inh, &inactive),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, inh, 0ULL);
}

static void binder_refcount_overflow(struct kunit *test)
{
	u64 inh = sa_binh_pack(SA_BINDER_MAX_REFS, SA_UX_LIGHT, 1, 3, 2000U);
	u64 next = 42ULL;
	bool active = false;

	KUNIT_EXPECT_EQ(test, sa_binder_task_apply_inc(
		inh, SA_UX_LIGHT, 1, 2000U, 3, 1900U, &next, &active),
		-EOVERFLOW);
	KUNIT_EXPECT_EQ(test, next, 42ULL);
}

static struct kunit_case binder_cases[] = {
	KUNIT_CASE(binder_txn_pack_unpack),
	KUNIT_CASE(binder_time_wraparound),
	KUNIT_CASE(binder_chain_depth_and_budget),
	KUNIT_CASE(binder_expiry_and_exec_isolation),
	KUNIT_CASE(binder_reentrancy_and_pool_cleanup),
	KUNIT_CASE(binder_refcount_overflow),
	{}
};

static struct kunit_suite binder_suite = {
	.name = "oplus-sa-binder",
	.test_cases = binder_cases,
};
kunit_test_suite(binder_suite);

MODULE_LICENSE("GPL");
