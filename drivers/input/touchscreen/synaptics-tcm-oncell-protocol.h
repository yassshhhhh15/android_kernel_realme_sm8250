/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SYNA_TCM_ONCELL_PROTOCOL_H
#define _SYNA_TCM_ONCELL_PROTOCOL_H

#define S3908_MAX_CONTACTS 10

struct s3908_contact {
	u16 x, y;
	u8 slot, classification;
};

/* Decode the explicitly negotiated report: count8 + {index4, class4, x16,
 * y16}. Validate the whole frame before touching input state.
 */
static inline int s3908_decode_contacts(const u8 *data, unsigned int len,
		unsigned int max_objects, u16 max_x, u16 max_y,
		struct s3908_contact *contacts)
{
	unsigned int i, count, used = 0;

	if (!len)
		return -EPROTO;
	count = data[0];
	if (count > max_objects || count > S3908_MAX_CONTACTS || len != 1 + count * 5)
		return -EPROTO;
	for (i = 0; i < count; i++) {
		const u8 *p = data + 1 + i * 5;
		struct s3908_contact *c = &contacts[i];

		c->slot = p[0] & 0xf;
		c->classification = p[0] >> 4;
		c->x = get_unaligned_le16(p + 1);
		c->y = get_unaligned_le16(p + 3);
		if (c->slot >= max_objects || c->slot >= S3908_MAX_CONTACTS ||
		    (used & (1U << c->slot)) || c->x > max_x || c->y > max_y)
			return -EPROTO;
		used |= 1U << c->slot;
	}
	return count;
}
#endif
