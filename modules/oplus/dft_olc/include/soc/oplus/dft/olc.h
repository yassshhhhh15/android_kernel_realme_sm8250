/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LIBOLC_H_
#define _LIBOLC_H_
#ifdef __cplusplus
extern "C" {
#endif

#include <linux/types.h>

#define LOG_KERNEL           (0x1U)
#define LOG_SYSTEM           (0x1U << 1)
#define LOG_MAIN             (0x1U << 2)
#define LOG_EVENTS           (0x1U << 3)
#define LOG_RADIO            (0x1U << 4)
#define LOG_ANDROID          (0x1U << 5)
#define LOG_THEIA            (0x1U << 6)
#define LOG_ADSP             (0x1U << 7)
#define LOG_OBRAIN           (0x1U << 8)
#define LOG_AUDIO            (0x1U << 9)
#define LOG_BTHCI            (0x1U << 10)
#define LOG_SYSTRACE         (0x1U << 11)
#define LOG_HPROF            (0x1U << 12)
#define LOG_QUALITYPROTECT   (0x1U << 13)
#define LOG_OTRTA            (0x1U << 14)
#define LOG_BATTERYSTATS     (0x1U << 15)
#define LOG_NWATCHCALL       (0x1U << 16)
#define LOG_VIDEO            (0x1U << 17)
#define LOG_WIFI             (0x1U << 18)
#define LOG_TCPDUMP          (0x1U << 19)
#define LOG_MODEM            (0x1U << 20)
#define LOG_WIFIMINIDUMP     (0x1U << 21)
#define LOG_GPS              (0x1U << 22)
#define LOG_SHUTDOWN_DETECT  (0x1U << 23)
#define LOG_BTSSRDUMP        (0x1U << 24)
#define LOG_BTSWITCH         (0x1U << 25)
#define LOG_PHOENIX          (0x1U << 26)
#define LOG_QCOM_MINIDUMP    (0x1U << 27)
#define LOG_STORAGE          (0x1UL << 41)
#define LOG_CHARGER          (0x1UL << 42)
#define LOG_DISPLAYUNDERRUN  (0x1UL << 48)

#define EXP_LEVEL_CRITICAL   1
#define EXP_LEVEL_IMPORTANT  2
#define EXP_LEVEL_GENERAL    3
#define EXP_LEVEL_INFO       4
#define EXP_LEVEL_DEBUG      5

enum exception_type {
	EXCEPTION_KERNEL,
	EXCEPTION_NATIVE,
	EXCEPTION_FRAMEWROK,
	EXCEPTION_APP,
};

struct exception_info {
	uint64_t time;          /* Exception time, Unix timestamp in seconds */
	uint32_t exceptionId;   /* ExceptionID 0x100XXYYY */
	uint32_t exceptionType; /* Exception type: Kernel, Native, etc. */
	uint32_t level;         /* Exception level */
	uint64_t atomicLogs;    /* Atomic log types bitmask */
	char logParams[256];    /* Extra params of atomic log */
};

int olc_raise_exception(struct exception_info *exp);

#ifdef __cplusplus
}
#endif

#endif
