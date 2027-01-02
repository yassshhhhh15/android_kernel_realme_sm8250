#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the Image for 21623 and 21733 with the camera, video and OPLUS modules
# inside. A module comes after those that it needs.
# They are loaded once /data is mounted (CONFIG_MODULE_LATE_RAMDISK), so nothing
# has to be stored on the phone.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
export OPLUS_TARGET=spartan BUILD_MODE=${BUILD_MODE:-fast}
export KERNEL_OUT=${KERNEL_OUT:-$ROOT/out/spartan}
STAGE=$KERNEL_OUT/late_modules
mkdir -p "$STAGE"
cd "$ROOT"

cat > "$STAGE/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
EOF
echo "CONFIG_INITRAMFS_SOURCE=\"$STAGE/initramfs.list\"" > "$STAGE/initramfs.fragment"
export EXTRA_FRAGMENT=$STAGE/initramfs.fragment

./build.sh core --single-dtb
KDIR=$KERNEL_OUT MODULES_OUT=$KERNEL_OUT/dlkm ./build.sh modules

# The modules need the kernel above, so link the Image again with them inside.
: > "$STAGE/modules.list"
{
	echo "dir /late_modules 0755 0 0"
	echo "file /late_modules/modules.list $STAGE/modules.list 0644 0 0"
	for m in msm-vidc camera oplus_bsp_midas oplus_bsp_kswapd_opt \
		 oplus_bsp_proactive_compact oplus_bsp_mm_misc \
		 oplus_bsp_file_read_record oplus_connectivity_sla \
		 oplus_wificapcenter oplus_network_game_first \
		 oplus_bsp_task_cpustats oplus_bsp_sigkill_diagnosis \
		 oplus_bsp_dft_olc oplus_bsp_dft_kernel_fb oplus_mm_kevent \
		 oplus_mm_kevent_fb oplus_bsp_dfr_keyevent_handler \
		 oplus_bsp_dfr_theia oplus_bsp_dfr_shutdown_detect \
		 oplus_bsp_dfr_hung_task_enhance oplus_bsp_dfr_combkey_monitor \
		 oplus_bsp_dfr_fdleak_check oplus_bsp_dfr_workqueue_record \
		 oplus_bsp_dfr_escape_mode oplus_bsp_dfr_last_boot_reason \
		 oplus_bsp_dfr_ubt oplus_bsp_dfr_kp_freeze_detect \
		 oplus_rpmh_statics oplus_bsp_memleak_detect_simple \
		 oplus_bsp_kshrink_slabd oplus_bsp_pcppages_opt \
		 oplus_bsp_mglru_opt oplus_bsp_uxmem_opt \
		 oplus_bsp_dynamic_readahead oplus_bsp_storage_io_metrics \
		 oplus_file_record storage_log oplus_network_data_module \
		 oplus_network_dns_hook oplus_network_app_monitor \
		 oplus_network_stats_calc oplus_network_score \
		 oplus_network_tuning oplus_connectivity_routerboost \
		 oplus_locking_strategy oplus_bsp_dump_tasks_mem \
		 oplus_trace_sensor_err oplus_sensor_feedback; do
		llvm-strip --strip-debug -o "$STAGE/$m.ko" "$KERNEL_OUT/dlkm/spartan/$m.ko"
		echo "$m.ko" >> "$STAGE/modules.list"
		echo "file /late_modules/$m.ko $STAGE/$m.ko 0644 0 0"
	done
} >> "$STAGE/initramfs.list"
make O="$KERNEL_OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$(nproc)" Image
ls -lh "$STAGE"/*.ko "$KERNEL_OUT/arch/arm64/boot/Image"
