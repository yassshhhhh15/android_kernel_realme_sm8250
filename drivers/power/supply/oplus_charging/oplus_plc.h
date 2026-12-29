/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_PLC_H_
#define _OPLUS_PLC_H_

#include <linux/errno.h>
#include <linux/bits.h>
#include <linux/kstrtox.h>
#include <linux/minmax.h>
#include <linux/string.h>

/* Numeric values are part of the charger HAL ABI. */
enum oplus_plc_status {
	OPLUS_PLC_STATUS_DISABLE = 1,
	OPLUS_PLC_STATUS_WAIT = 2,
	OPLUS_PLC_STATUS_ENABLE = 3,
	OPLUS_PLC_STATUS_TIMEOUT = 5,
};

#define OPLUS_PLC_SOC_MIN		20
#define OPLUS_PLC_SOC_MAX		95
#define OPLUS_PLC_HYSTERESIS_SOC	2

struct oplus_plc_request {
	bool enabled;
	int soc;
	int callname;
	bool buck;
};

/*
 * Parse the ColorOS "1+switch=...|soc=...|callname=...|buck=..." payload.
 * A partial update is allowed, as in the original sysfs ABI. The caller must
 * pass the current request so unspecified fields retain their values.
 */
static inline int oplus_plc_parse(struct oplus_plc_request *req,
				  const char *buf, size_t count)
{
	struct oplus_plc_request next;
	char input[128], *p;
	unsigned int seen = 0;

	if (!count || count >= sizeof(input) ||
	    memchr(buf, '\0', count))
		return -EINVAL;

	memcpy(input, buf, count);
	input[count] = '\0';
	p = strim(input);
	if (!*p)
		return -EINVAL;
	if (!strncmp(p, "1+", 2))
		p += 2;
	if (!*p)
		return -EINVAL;

	next = *req;
	while (p) {
		char *token = strsep(&p, "|, "), *eq;
		int value;
		unsigned int bit;

		if (p)
			p = skip_spaces(p);
		eq = strchr(token, '=');
		if (!eq || eq == token || !eq[1] || strchr(eq + 1, '='))
			return -EINVAL;
		*eq++ = '\0';
		if (kstrtoint(eq, 10, &value))
			return -EINVAL;

		if (!strcmp(token, "switch")) {
			bit = BIT(0);
			if (value != 0 && value != 1)
				return -EINVAL;
			next.enabled = value;
		} else if (!strcmp(token, "soc")) {
			bit = BIT(1);
			next.soc = clamp(value, OPLUS_PLC_SOC_MIN,
					 OPLUS_PLC_SOC_MAX);
		} else if (!strcmp(token, "callname")) {
			bit = BIT(2);
			next.callname = value;
		} else if (!strcmp(token, "buck")) {
			bit = BIT(3);
			if (value != 0 && value != 1)
				return -EINVAL;
			next.buck = value;
		} else {
			return -EINVAL;
		}
		if (seen & bit)
			return -EINVAL;
		seen |= bit;
	}

	*req = next;
	return 0;
}

/* Return the donor-compatible status and retain the active SOC hysteresis. */
static inline int oplus_plc_status(const struct oplus_plc_request *req,
				   bool online, bool valid, int soc,
				   bool active, bool timed_out)
{
	if (!req->enabled)
		return OPLUS_PLC_STATUS_DISABLE;
	if (!online)
		return OPLUS_PLC_STATUS_WAIT;
	if (timed_out)
		return OPLUS_PLC_STATUS_TIMEOUT;

	if (!active)
		return valid && soc >= req->soc ? OPLUS_PLC_STATUS_ENABLE :
						 OPLUS_PLC_STATUS_WAIT;

	/* Never resume charging solely because a gauge sample was lost. */
	if (!valid || soc > req->soc - OPLUS_PLC_HYSTERESIS_SOC)
		return OPLUS_PLC_STATUS_ENABLE;
	return OPLUS_PLC_STATUS_WAIT;
}

#endif /* _OPLUS_PLC_H_ */
