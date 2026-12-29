/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Embedded mainline FDT handoff for Qualcomm SM8250 (Kona) OPLUS boards.
 *
 * Stock ABL merges the stock DTBO onto the stock 4.19 DTB and populates
 * /memory, /chosen, and /firmware/android/vbmeta.  During early boot,
 * setup_machine_fdt() validates the stock Kona DTB + oplus,dtsi_no match,
 * switches to the kernel's embedded Linux 6.18 mainline DTB, copies those
 * runtime bootloader properties, and renames /soc@0 -> /soc and
 * usb@a600000 -> dwc3@a600000 so Android init/fstab/adbd paths stay intact.
 */
#ifndef __ASM_SM8250_FDT_HANDOFF_H
#define __ASM_SM8250_FDT_HANDOFF_H

#include <linux/libfdt.h>
#include <linux/sizes.h>

struct sm8250_dtb_entry {
	u32 project_id;
	u32 offset;
	u32 size;
};

#include "sm8250-dtb-table.inc"

static const void * __init sm8250_find_stage_dtb(u32 project_id, size_t *out_size)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sm8250_dtb_table); i++) {
		const struct sm8250_dtb_entry *e = &sm8250_dtb_table[i];

		if (e->project_id != project_id)
			continue;
		if (e->offset > sizeof(sm8250_dtb_blob) ||
		    e->size > sizeof(sm8250_dtb_blob) - e->offset)
			return NULL;
		*out_size = e->size;
		return &sm8250_dtb_blob[e->offset];
	}
	return NULL;
}

/* Unflattened DT nodes retain pointers into the FDT blob after free_initmem(). */
static unsigned char sm8250_active_dtb[SZ_512K] __ro_after_init __aligned(8);

static bool __init sm8250_cells_match(const void *fdt, int node)
{
	return fdt_address_cells(fdt, node) == 2 && fdt_size_cells(fdt, node) == 2;
}

static int __init sm8250_copy_chosen(void *dst, const void *stock)
{
	static const char * const names[] = {
		"bootargs",
		"linux,initrd-start",
		"linux,initrd-end",
		"linux,usable-memory-range",
		"rng-seed",
		"kaslr-seed",
	};
	int from = fdt_path_offset(stock, "/chosen");
	int to = fdt_path_offset(dst, "/chosen");
	unsigned int i;

	if (from < 0 || to < 0)
		return -FDT_ERR_NOTFOUND;
	if (fdt_getprop(stock, from, "linux,uefi-system-table", NULL) ||
	    fdt_getprop(stock, from, "linux,kho-fdt", NULL))
		return -FDT_ERR_BADVALUE;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		const void *value;
		int ret, len;

		value = fdt_getprop(stock, from, names[i], &len);
		if (!value) {
			if (len != -FDT_ERR_NOTFOUND)
				return len;
			continue;
		}
		ret = fdt_setprop(dst, to, names[i], value, len);
		if (ret)
			return ret;
	}
	return 0;
}

static int __init sm8250_copy_node_props(void *dst, int dst_node,
					 const void *stock, int src_node)
{
	int prop;

	fdt_for_each_property_offset(prop, stock, src_node) {
		const char *name;
		const void *val;
		int len, ret;

		val = fdt_getprop_by_offset(stock, prop, &name, &len);
		if (!val)
			return len;
		if (!strcmp(name, "phandle") || !strcmp(name, "linux,phandle"))
			continue;
		ret = fdt_setprop(dst, dst_node, name, val, len);
		if (ret)
			return ret;
	}
	return prop == -FDT_ERR_NOTFOUND ? 0 : prop;
}

static int __init sm8250_copy_android_firmware(void *dst, const void *stock)
{
	int src_android, src_vbmeta, dst_fw, dst_android, dst_vbmeta, ret;

	src_android = fdt_path_offset(stock, "/firmware/android");
	if (src_android == -FDT_ERR_NOTFOUND)
		return 0;
	if (src_android < 0)
		return src_android;

	dst_fw = fdt_path_offset(dst, "/firmware");
	if (dst_fw == -FDT_ERR_NOTFOUND)
		dst_fw = fdt_add_subnode(dst, 0, "firmware");
	if (dst_fw < 0)
		return dst_fw;

	dst_android = fdt_subnode_offset(dst, dst_fw, "android");
	if (dst_android == -FDT_ERR_NOTFOUND)
		dst_android = fdt_add_subnode(dst, dst_fw, "android");
	if (dst_android < 0)
		return dst_android;

	ret = sm8250_copy_node_props(dst, dst_android, stock, src_android);
	if (ret)
		return ret;

	src_vbmeta = fdt_subnode_offset(stock, src_android, "vbmeta");
	if (src_vbmeta >= 0) {
		dst_vbmeta = fdt_subnode_offset(dst, dst_android, "vbmeta");
		if (dst_vbmeta == -FDT_ERR_NOTFOUND)
			dst_vbmeta = fdt_add_subnode(dst, dst_android, "vbmeta");
		if (dst_vbmeta < 0)
			return dst_vbmeta;
		ret = sm8250_copy_node_props(dst, dst_vbmeta, stock, src_vbmeta);
		if (ret)
			return ret;
	}
	return 0;
}

static int __init sm8250_copy_mem_rsv(void *dst, const void *stock)
{
	int count = fdt_num_mem_rsv(stock);
	int i;

	if (count < 0 || count > 32)
		return -FDT_ERR_BADVALUE;

	for (i = 0; i < count; i++) {
		u64 base, size;
		int ret = fdt_get_mem_rsv(stock, i, &base, &size);

		if (!ret && size)
			ret = fdt_add_mem_rsv(dst, base, size);
		if (ret)
			return ret;
	}
	return 0;
}

static int __init sm8250_rename_node(void *fdt, const char *old_path,
				     const char *new_path)
{
	static const char * const tables[] = { "/__symbols__", "/aliases" };
	const size_t old_len = strlen(old_path), new_len = strlen(new_path);
	const char *name = strrchr(new_path, '/') + 1;
	int node, prop, len, ret;
	size_t i;

	node = fdt_path_offset(fdt, old_path);
	if (node < 0)
		return node;
	ret = fdt_path_offset(fdt, new_path);
	if (ret >= 0 && ret != node)
		return -FDT_ERR_EXISTS;
	if (ret < 0 && ret != -FDT_ERR_NOTFOUND)
		return ret;
	ret = fdt_set_name(fdt, node, name);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		node = fdt_path_offset(fdt, tables[i]);
		if (node == -FDT_ERR_NOTFOUND)
			continue;
		if (node < 0)
			return node;
		fdt_for_each_property_offset(prop, fdt, node) {
			char path[256];
			const char *key, *value;
			size_t suffix_len;

			value = fdt_getprop_by_offset(fdt, prop, &key, &len);
			if (!value)
				return len;
			if (len < 0 || (size_t)len <= old_len ||
			    memcmp(value, old_path, old_len) ||
			    (value[old_len] != '\0' && value[old_len] != '/'))
				continue;
			suffix_len = len - old_len;
			if (value[len - 1] || memchr(value, '\0', len - 1) ||
			    suffix_len > sizeof(path) - new_len)
				return -FDT_ERR_BADVALUE;
			memcpy(path, new_path, new_len);
			memcpy(path + new_len, value + old_len, suffix_len);
			ret = fdt_setprop_string(fdt, node, key, path);
			if (ret)
				return ret;
		}
		if (prop != -FDT_ERR_NOTFOUND)
			return prop;
	}
	return 0;
}

/*
 * The merged stock tree keeps the project list of the base DTB; which overlay
 * was applied only shows in what the overlay changed.  Boards that need it
 * repeat the stock compass calibration in their sm8250-ssc node.
 */
static bool __init sm8250_calibration_matches(const void *stock,
					      const void *stage)
{
	const void *stock_cal, *stage_cal;
	int stock_node, stage_node, stock_len, stage_len;

	stock_node = fdt_path_offset(stock, "/soc/oplus_sensor/msensor@1");
	stage_node = fdt_path_offset(stage, "/sm8250-ssc");
	if (stock_node < 0 || stage_node < 0)
		return false;

	stock_cal = fdt_getprop(stock, stock_node, "soft-mag-parameter",
				&stock_len);
	stage_cal = fdt_getprop(stage, stage_node, "oplus,soft-mag-parameter",
				&stage_len);
	return stock_cal && stage_cal && stock_len == stage_len &&
	       !memcmp(stock_cal, stage_cal, stock_len);
}

static int __init sm8250_prepare_fdt(void *dst, size_t capacity,
				     const void *stock, size_t stock_size,
				     u32 *out_project)
{
	const void *stage;
	size_t stage_size = 0;
	const fdt32_t *stock_proj, *stage_proj;
	const fdt64_t *ranges;
	u32 proj_val;
	int len, from, to, i, ret;

	if (!stock || stock_size < sizeof(struct fdt_header) ||
	    fdt_check_header(stock) || fdt_totalsize(stock) > stock_size)
		return -FDT_ERR_BADMAGIC;

	if (fdt_node_check_compatible(stock, 0, "qcom,kona") ||
	    !sm8250_cells_match(stock, 0))
		return -FDT_ERR_BADVALUE;

	stock_proj = fdt_getprop(stock, 0, "oplus,dtsi_no", &len);
	if (!stock_proj || len < (int)sizeof(*stock_proj) ||
	    len % sizeof(*stock_proj))
		return -FDT_ERR_BADVALUE;

	/*
	 * One stock base DTB can serve several projects (e.g. 0x5477, 0x54e5).
	 * Take the one with the calibration of this phone, else the first.
	 */
	stage = NULL;
	proj_val = 0;
	for (i = 0; i < len / (int)sizeof(*stock_proj); i++) {
		u32 project = fdt32_ld(stock_proj + i);
		const void *dtb;
		size_t size;
		bool match;

		dtb = sm8250_find_stage_dtb(project, &size);
		if (!dtb)
			continue;
		match = sm8250_calibration_matches(stock, dtb);
		if (stage && !match)
			continue;
		stage = dtb;
		stage_size = size;
		proj_val = project;
		if (match)
			break;
	}
	if (!stage)
		return -FDT_ERR_NOTFOUND;

	if (fdt_check_header(stage) || fdt_totalsize(stage) != stage_size)
		return -FDT_ERR_BADMAGIC;

	if (fdt_node_check_compatible(stage, 0, "qcom,sm8250") ||
	    !sm8250_cells_match(stage, 0))
		return -FDT_ERR_BADVALUE;

	stage_proj = fdt_getprop(stage, 0, "oplus,dtsi_no", &len);
	if (!stage_proj || len != sizeof(*stage_proj) ||
	    proj_val != fdt32_ld(stage_proj))
		return -FDT_ERR_BADVALUE;

	from = fdt_path_offset(stock, "/memory");
	if (from < 0)
		from = fdt_path_offset(stock, "/memory@80000000");
	to = fdt_path_offset(stage, "/memory@80000000");
	if (from < 0 || to < 0)
		return -FDT_ERR_NOTFOUND;

	ranges = fdt_getprop(stock, from, "reg", &len);
	if (!ranges || len < 16 || len > 16 * 16 || len % 16)
		return -FDT_ERR_BADVALUE;
	for (i = 0; i < len / 8; i += 2) {
		u64 base = fdt64_ld(ranges + i);
		u64 size = fdt64_ld(ranges + i + 1);

		if (!size || base + size < base || ((base | size) & 4095))
			return -FDT_ERR_BADVALUE;
	}

	ret = fdt_open_into(stage, dst, capacity);
	if (!ret) {
		to = fdt_path_offset(dst, "/memory@80000000");
		if (to < 0)
			ret = to;
		else {
			const void *ddr_type;
			int ddr_len;

			ret = fdt_setprop(dst, to, "reg", ranges, len);
			if (!ret) {
				ddr_type = fdt_getprop(stock, from,
						       "ddr_device_type",
						       &ddr_len);
				if (ddr_type && ddr_len == sizeof(u32))
					ret = fdt_setprop(dst, to,
							  "ddr_device_type",
							  ddr_type, ddr_len);
			}
		}
	}
	if (!ret)
		ret = sm8250_copy_chosen(dst, stock);
	if (!ret)
		ret = sm8250_copy_android_firmware(dst, stock);
	if (!ret)
		ret = sm8250_copy_mem_rsv(dst, stock);
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0/usb@a6f8800/usb@a600000",
					 "/soc@0/usb@a6f8800/dwc3@a600000");
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0/pcie@1c00000",
					 "/soc@0/qcom,pcie@1c00000");
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0/remoteproc@5c00000",
					 "/soc@0/qcom,ssc@5c00000");
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0/remoteproc@8300000",
					 "/soc@0/qcom,turing@8300000");
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0/remoteproc@17300000",
					 "/soc@0/qcom,lpass@17300000");
	if (!ret)
		ret = sm8250_rename_node(dst, "/soc@0", "/soc");
	if (!ret)
		ret = fdt_pack(dst);
	if (!ret && out_project)
		*out_project = proj_val;
	return ret;
}

#endif /* __ASM_SM8250_FDT_HANDOFF_H */
