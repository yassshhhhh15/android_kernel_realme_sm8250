/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ColorOS / OPLUS 48-byte F2FS extra inode compatibility.
 *
 * OPLUS 4.19/5.4/5.15 kernels extend struct f2fs_inode with 12 bytes
 * (i_inner_ino, i_dedup_flags, i_dedup_rsvd) after i_extra_end, producing
 * inodes with i_extra_isize == 48 even when superblock feature 0x80000000
 * is not set. Accept non-dedup 48-byte inodes safely while rejecting actual
 * layered dedup or OPLUS fixed-output compressed layouts to protect /data.
 */
#ifndef _F2FS_OPLUS_INODE_COMPAT_H
#define _F2FS_OPLUS_INODE_COMPAT_H

#define F2FS_OPLUS_EXTRA_ATTR_SIZE \
	(offsetof(struct f2fs_inode, i_oplus_extra_end) - \
	 offsetof(struct f2fs_inode, i_extra_isize))
#define F2FS_OPLUS_DEDUP_ADVISORY_FLAGS (BIT(2) | BIT(8) | BIT(9))
#define F2FS_OPLUS_COMPRESS_LAYOUT_MASK GENMASK(2, 1)

static_assert(F2FS_TOTAL_EXTRA_ATTR_SIZE == 36);
static_assert(F2FS_OPLUS_EXTRA_ATTR_SIZE == 48);

static inline bool f2fs_is_oplus_extra_isize(unsigned int size)
{
	return size == F2FS_OPLUS_EXTRA_ATTR_SIZE;
}

static inline bool f2fs_oplus_has_dedup(const struct f2fs_inode *raw)
{
	return raw->i_inner_ino || raw->i_dedup_rsvd ||
	       (le32_to_cpu(raw->i_dedup_flags) & ~F2FS_OPLUS_DEDUP_ADVISORY_FLAGS);
}

static inline bool f2fs_oplus_has_fixed_output(const struct f2fs_inode *raw)
{
	return (le32_to_cpu(raw->i_flags) & F2FS_COMPR_FL) &&
	       (le16_to_cpu(raw->i_compress_flag) & F2FS_OPLUS_COMPRESS_LAYOUT_MASK);
}

static inline int f2fs_check_oplus_inode(struct f2fs_sb_info *sbi,
					 const struct f2fs_inode *raw,
					 unsigned long ino)
{
	unsigned int size;

	if (!(raw->i_inline & F2FS_EXTRA_ATTR))
		return 0;

	size = le16_to_cpu(raw->i_extra_isize);
	if (size == F2FS_OPLUS_EXTRA_ATTR_SIZE && f2fs_oplus_has_dedup(raw)) {
		f2fs_warn(sbi,
			  "unsupported OPLUS dedup inode ino=%lx (inner=%u flags=%#x rsvd=%#x)",
			  ino, le32_to_cpu(raw->i_inner_ino),
			  le32_to_cpu(raw->i_dedup_flags),
			  le32_to_cpu(raw->i_dedup_rsvd));
		return -EOPNOTSUPP;
	}
	if (size >= F2FS_TOTAL_EXTRA_ATTR_SIZE && f2fs_oplus_has_fixed_output(raw)) {
		f2fs_warn(sbi, "unsupported OPLUS compression layout ino=%lx", ino);
		return -EOPNOTSUPP;
	}
	return 0;
}

#endif /* _F2FS_OPLUS_INODE_COMPAT_H */
