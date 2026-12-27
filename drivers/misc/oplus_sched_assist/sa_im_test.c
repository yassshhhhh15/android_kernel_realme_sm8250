// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>

#include "sa_im.h"

static void sa_im_boundaries(struct kunit *test)
{
	static const u32 bad[] = { 0, 20, 63, 64, 84, 127, 128, U32_MAX };
	u64 next = 0;
	u32 i;

	for (i = 1; i <= 19; i++) {
		KUNIT_ASSERT_EQ(test, sa_im_update(0, false, i, &next), 0);
		KUNIT_EXPECT_EQ(test, next, BIT_ULL(i));
		KUNIT_ASSERT_EQ(test, sa_im_update(next, false, i + 64, &next), 0);
		KUNIT_EXPECT_EQ(test, next, 0ULL);
	}
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		next = 42;
		KUNIT_EXPECT_EQ(test, sa_im_update(0, true, bad[i], &next), -EINVAL);
		KUNIT_EXPECT_EQ(test, next, 42ULL);
	}
}

static void sa_im_ownership(struct kunit *test)
{
	u64 state = 0;

	KUNIT_ASSERT_EQ(test, sa_im_update(state, false, 6, &state), 0);
	KUNIT_ASSERT_EQ(test, sa_im_update(state, true, 6, &state), 0);
	KUNIT_EXPECT_EQ(test, state, BIT_ULL(6) | BIT_ULL(38));
	KUNIT_ASSERT_EQ(test, sa_im_update(state, true, 70, &state), 0);
	KUNIT_EXPECT_EQ(test, state, BIT_ULL(6));
	KUNIT_ASSERT_EQ(test, sa_im_update(state, true, 19, &state), 0);
	KUNIT_ASSERT_EQ(test, sa_im_update(state, false, 70, &state), 0);
	KUNIT_EXPECT_EQ(test, state, BIT_ULL(51));
}

static struct kunit_case sa_im_cases[] = {
	KUNIT_CASE(sa_im_boundaries),
	KUNIT_CASE(sa_im_ownership),
	{}
};

static struct kunit_suite sa_im_suite = {
	.name = "oplus-sa-im",
	.test_cases = sa_im_cases,
};
kunit_test_suite(sa_im_suite);

MODULE_LICENSE("GPL");
