// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/oplus_sa_eas.h>

static void sa_eas_exact_tie(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, oplus_sa_eas_tie(1, 1, 256, 256));
	KUNIT_EXPECT_FALSE(test, oplus_sa_eas_tie(1, 1, 255, 256));
	KUNIT_EXPECT_FALSE(test, oplus_sa_eas_tie(1, 1, 257, 256));
	KUNIT_EXPECT_FALSE(test, oplus_sa_eas_tie(-1, -1, 256, 256));
	KUNIT_EXPECT_FALSE(test, oplus_sa_eas_tie(0, 0, 256, 256));
	KUNIT_EXPECT_FALSE(test, oplus_sa_eas_tie(1, -1, 256, 256));
}

static void sa_eas_winning_domain(struct kunit *test)
{
	struct oplus_sa_eas obs = { .alternate = 0, .domains = 1 };

	KUNIT_EXPECT_EQ(test, oplus_sa_eas_alternate(&obs, 2, 2), -1);
	KUNIT_EXPECT_EQ(test, oplus_sa_eas_alternate(&obs, 1, 2), 0);
	/* A later domain won without a tie, despite an earlier tied domain. */
	obs.alternate = -1;
	KUNIT_EXPECT_EQ(test, oplus_sa_eas_alternate(&obs, 4, 2), -1);
}

static struct kunit_case sa_eas_cases[] = {
	KUNIT_CASE(sa_eas_exact_tie),
	KUNIT_CASE(sa_eas_winning_domain),
	{}
};

static struct kunit_suite sa_eas_suite = {
	.name = "oplus-sa-eas",
	.test_cases = sa_eas_cases,
};
kunit_test_suite(sa_eas_suite);

MODULE_LICENSE("GPL");
