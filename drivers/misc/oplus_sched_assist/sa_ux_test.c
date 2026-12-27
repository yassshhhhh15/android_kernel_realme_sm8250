// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/module.h>

#include "sa_ux.h"

static void ux_system_commands(struct kunit *test)
{
	static const u32 commands[] = { 130, 129, 2, 260, 0, 131, 128 };
	static const u32 expected[] = { 2, 3, 1, 4, 0, 3, 0 };
	u32 state = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(commands); i++) {
		KUNIT_ASSERT_EQ(test, sa_ux_update(state, commands[i], false, &state), 0);
		KUNIT_EXPECT_EQ(test, state, expected[i]);
	}
}

static void ux_source_isolation(struct kunit *test)
{
	u32 state = 0;
	int i;

	for (i = 0; i < 16; i++) {
		u32 app = i << SA_UX_APP_SHIFT;

		KUNIT_ASSERT_EQ(test, sa_ux_update(2, SA_UX_SET | i, true, &state), 0);
		KUNIT_EXPECT_EQ(test, state, 2U | app);
		KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0, false, &state), 0);
		KUNIT_EXPECT_EQ(test, state, app);
		KUNIT_ASSERT_EQ(test, sa_ux_update(2, SA_UX_RESET | app, true, &state), 0);
		KUNIT_EXPECT_EQ(test, state, 2U | app);
		KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0, true, &state), 0);
		KUNIT_EXPECT_EQ(test, state, 2U);
	}
}

static void ux_priority(struct kunit *test)
{
	u32 state = 0x402;

	KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0x06000200, false, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0x06000402U);
	KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0, true, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0x06000002U);
	KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0x03000281, false, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0x03000003U);
	KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0x02000304, false, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0x02000004U);
	KUNIT_ASSERT_EQ(test, sa_ux_update(state, 0, false, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0x02000000U);
}

static void ux_invalid(struct kunit *test)
{
	static const struct {
		u32 value;
		bool app;
		int error;
	} cases[] = {
		{ 384, false, -EINVAL },
		{ 384, true, -EINVAL },
		{ 0x481, true, -EINVAL },
		{ 0x200, true, -EPERM },
		{ 0x1000000, true, -EPERM },
		{ 0x10000, true, -EPERM },
		{ 0x10000, false, -EINVAL },
		{ 0x400, false, -EINVAL },
		{ 0x80000200, false, -EINVAL },
		{ 0x200, false, -EINVAL },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u32 next = 42;
		int ret = sa_ux_update(0, cases[i].value, cases[i].app, &next);

		KUNIT_EXPECT_EQ_MSG(test, ret, cases[i].error, "case %d", i);
		KUNIT_EXPECT_EQ(test, next, 42U);
	}
}

static struct kunit_case ux_cases[] = {
	KUNIT_CASE(ux_system_commands),
	KUNIT_CASE(ux_source_isolation),
	KUNIT_CASE(ux_priority),
	KUNIT_CASE(ux_invalid),
	{}
};

static struct kunit_suite ux_suite = {
	.name = "oplus-sa-ux",
	.test_cases = ux_cases,
};
kunit_test_suite(ux_suite);

MODULE_LICENSE("GPL");
