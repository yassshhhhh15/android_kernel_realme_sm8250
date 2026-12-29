# SPDX-License-Identifier: GPL-2.0-only
# Out-of-tree SM8250 Linux 6.18 DLKM builder

ifndef KSRC
KSRC        := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
endif
KDIR        ?= $(KSRC)/out/core
OUT_MODS    ?= $(KSRC)/out/modules/$(OPLUS_TARGET)
JOBS        ?= $(shell nproc)

include $(KSRC)/OplusKernelEnvConfig.mk

LLVM_FLAGS := ARCH=arm64 LLVM=1 LLVM_IAS=1 CC=clang LD=ld.lld \
	AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump \
	READELF=llvm-readelf STRIP=llvm-strip

.PHONY: all clean msm_vidc camera task_cpustats midas dft_olc dft_kernel_fb mm_kevent dft_feedback sensor_trace_err sensor_feedback dfr_fdleak dfr_wq_record dfr_diag dfr_escape dfr_last_boot_reason dfr_ubt dfr_kp_freeze dfr_obs dfr_keyevent_handler dfr_theia dfr_combkey_monitor dfr_shutdown_detect dfr_hung_task_enhance dfr_ext rpmh_statics sync_fence rpmh_sync_obs mm_memleak_detect mm_sigkill_diag mm_dump_tasks mm_obs mm_proactive_compact mm_kswapd_opt mm_misc mm_stat_obs mm_kshrink_slabd mm_pcppages_opt mm_async_reclaim mm_mglru_opt mm_uxmem_opt mm_dynamic_readahead mm_policy_opt mm_file_read_record secure_common storage_io_metrics storage_file_record storage_log storage_obs net_data_module net_dns_hook net_apps_monitor net_stats_calc net_base net_score net_game_first net_tuning net_ext wifi_wificapcenter wifi_routerboost wifi_coop wifi_sla locking_strategy

define build_oplus_mod
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/$(1)"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/$(1)" "$(OUT_MODS)/.build/$(1)"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/$(1)" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/$(1)/$(2)" "$(OUT_MODS)/$(2)"
	@echo "Built: $(OUT_MODS)/$(2)"
endef

all:
ifeq ($(OPLUS_FEATURE_MSM_VIDC),yes)
	$(MAKE) msm_vidc
endif
ifeq ($(OPLUS_FEATURE_CAMERA),yes)
	$(MAKE) camera
endif
ifeq ($(OPLUS_FEATURE_TASK_CPUSTATS),yes)
	$(MAKE) task_cpustats
endif
ifeq ($(OPLUS_FEATURE_MIDAS),yes)
	$(MAKE) midas
endif
ifeq ($(OPLUS_FEATURE_DFT_FEEDBACK),yes)
	$(MAKE) dft_feedback
endif
ifeq ($(OPLUS_FEATURE_SENSOR_FEEDBACK),yes)
	$(MAKE) sensor_feedback
endif
ifeq ($(OPLUS_FEATURE_DFR_DIAG),yes)
	$(MAKE) dfr_diag
endif
ifeq ($(OPLUS_FEATURE_DFR_OBS),yes)
	$(MAKE) dfr_obs
endif
ifeq ($(OPLUS_FEATURE_DFR_EXT),yes)
	$(MAKE) dfr_ext
endif
ifeq ($(OPLUS_FEATURE_RPMH_SYNC_OBS),yes)
	$(MAKE) rpmh_sync_obs
endif
ifeq ($(OPLUS_FEATURE_MM_OBS),yes)
	$(MAKE) mm_obs
endif
ifeq ($(OPLUS_FEATURE_MM_STAT_OBS),yes)
	$(MAKE) mm_stat_obs
endif
ifeq ($(OPLUS_FEATURE_MM_ASYNC_RECLAIM),yes)
	$(MAKE) mm_async_reclaim
endif
ifeq ($(OPLUS_FEATURE_MM_POLICY_OPT),yes)
	$(MAKE) mm_policy_opt
endif
ifeq ($(OPLUS_FEATURE_MM_FRR),yes)
	$(MAKE) mm_file_read_record
endif
ifeq ($(OPLUS_FEATURE_SECURE_COMMON),yes)
	$(MAKE) secure_common
endif
ifeq ($(OPLUS_FEATURE_STORAGE_OBS),yes)
	$(MAKE) storage_obs
endif
ifeq ($(OPLUS_FEATURE_NET_BASE),yes)
	$(MAKE) net_base
endif
ifeq ($(OPLUS_FEATURE_NET_EXT),yes)
	$(MAKE) net_ext
endif
ifeq ($(OPLUS_FEATURE_WIFI_COOP),yes)
	$(MAKE) wifi_coop
endif
ifeq ($(OPLUS_FEATURE_WIFI_SLA),yes)
	$(MAKE) wifi_sla
endif
ifeq ($(OPLUS_FEATURE_LOCKING_STRATEGY),yes)
	$(MAKE) locking_strategy
endif

msm_vidc:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/msm_vidc"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/msm_vidc" "$(OUT_MODS)/.build/msm_vidc"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/msm_vidc" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/msm_vidc/msm-vidc.ko" "$(OUT_MODS)/msm-vidc.ko"
	@echo "Built: $(OUT_MODS)/msm-vidc.ko"

camera:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/camera"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/camera" "$(OUT_MODS)/.build/camera"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/camera" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/camera/camera.ko" "$(OUT_MODS)/camera.ko"
	@echo "Built: $(OUT_MODS)/camera.ko"

task_cpustats:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/task_cpustats"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/task_cpustats" "$(OUT_MODS)/.build/task_cpustats"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/task_cpustats" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/task_cpustats/oplus_bsp_task_cpustats.ko" "$(OUT_MODS)/oplus_bsp_task_cpustats.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_task_cpustats.ko"

midas:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/midas"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/midas" "$(OUT_MODS)/.build/midas"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/midas" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/midas/oplus_bsp_midas.ko" "$(OUT_MODS)/oplus_bsp_midas.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_midas.ko"

dft_olc:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/dft_olc"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/dft_olc" "$(OUT_MODS)/.build/dft_olc"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/dft_olc" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/dft_olc/oplus_bsp_dft_olc.ko" "$(OUT_MODS)/oplus_bsp_dft_olc.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_dft_olc.ko"

dft_kernel_fb:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/dft_kernel_fb"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/dft_kernel_fb" "$(OUT_MODS)/.build/dft_kernel_fb"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/dft_kernel_fb" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/dft_kernel_fb/oplus_bsp_dft_kernel_fb.ko" "$(OUT_MODS)/oplus_bsp_dft_kernel_fb.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_dft_kernel_fb.ko"

mm_kevent:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/mm_kevent"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/mm_kevent" "$(OUT_MODS)/.build/mm_kevent"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/mm_kevent" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/mm_kevent/oplus_mm_kevent.ko" "$(OUT_MODS)/oplus_mm_kevent.ko"
	@cp -f "$(OUT_MODS)/.build/mm_kevent/oplus_mm_kevent_fb.ko" "$(OUT_MODS)/oplus_mm_kevent_fb.ko"
	@echo "Built: $(OUT_MODS)/oplus_mm_kevent.ko $(OUT_MODS)/oplus_mm_kevent_fb.ko"

dft_feedback: dft_olc dft_kernel_fb mm_kevent

sensor_trace_err:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/sensor_trace_err"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/sensor_trace_err" "$(OUT_MODS)/.build/sensor_trace_err"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/sensor_trace_err" OPLUS_KSRC="$(KSRC)" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/sensor_trace_err/oplus_trace_sensor_err.ko" "$(OUT_MODS)/oplus_trace_sensor_err.ko"
	@echo "Built: $(OUT_MODS)/oplus_trace_sensor_err.ko"

sensor_feedback: dft_kernel_fb sensor_trace_err
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/sensor_feedback"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/sensor_feedback" "$(OUT_MODS)/.build/sensor_feedback"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/sensor_feedback" OPLUS_KSRC="$(KSRC)" \
		KBUILD_EXTRA_SYMBOLS="$(OUT_MODS)/.build/dft_kernel_fb/Module.symvers" \
		$(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/sensor_feedback/oplus_sensor_feedback.ko" "$(OUT_MODS)/oplus_sensor_feedback.ko"
	@echo "Built: $(OUT_MODS)/oplus_sensor_feedback.ko"

dfr_fdleak:
	$(call build_oplus_mod,dfr_fdleak,oplus_bsp_dfr_fdleak_check.ko)

dfr_wq_record:
	$(call build_oplus_mod,dfr_wq_record,oplus_bsp_dfr_workqueue_record.ko)

dfr_diag: dfr_fdleak dfr_wq_record

dfr_escape:
	$(call build_oplus_mod,dfr_escape,oplus_bsp_dfr_escape_mode.ko)

dfr_last_boot_reason:
	$(call build_oplus_mod,dfr_last_boot_reason,oplus_bsp_dfr_last_boot_reason.ko)

dfr_ubt:
	$(call build_oplus_mod,dfr_ubt,oplus_bsp_dfr_ubt.ko)

dfr_kp_freeze:
	$(call build_oplus_mod,dfr_kp_freeze,oplus_bsp_dfr_kp_freeze_detect.ko)

dfr_obs: dfr_escape dfr_last_boot_reason dfr_ubt dfr_kp_freeze

dfr_keyevent_handler:
	$(call build_oplus_mod,dfr_keyevent_handler,oplus_bsp_dfr_keyevent_handler.ko)

dfr_theia:
	$(call build_oplus_mod,dfr_theia,oplus_bsp_dfr_theia.ko)

dfr_shutdown_detect:
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/dfr_shutdown_detect"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/dfr_shutdown_detect" "$(OUT_MODS)/.build/dfr_shutdown_detect"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/dfr_shutdown_detect" OPLUS_KSRC="$(KSRC)" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/dfr_shutdown_detect/oplus_bsp_dfr_shutdown_detect.ko" "$(OUT_MODS)/oplus_bsp_dfr_shutdown_detect.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_dfr_shutdown_detect.ko"

dfr_hung_task_enhance: dfr_theia
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/dfr_hung_task_enhance"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/dfr_hung_task_enhance" "$(OUT_MODS)/.build/dfr_hung_task_enhance"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/dfr_hung_task_enhance" OPLUS_KSRC="$(KSRC)" \
		KBUILD_EXTRA_SYMBOLS="$(OUT_MODS)/.build/dfr_theia/Module.symvers" $(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/dfr_hung_task_enhance/oplus_bsp_dfr_hung_task_enhance.ko" "$(OUT_MODS)/oplus_bsp_dfr_hung_task_enhance.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_dfr_hung_task_enhance.ko"

dfr_combkey_monitor: dfr_keyevent_handler dfr_theia $(if $(filter yes,$(OPLUS_FEATURE_DFT_FEEDBACK)),dft_kernel_fb)
	@mkdir -p "$(OUT_MODS)"
	@rm -rf "$(OUT_MODS)/.build/dfr_combkey_monitor"
	@mkdir -p "$(OUT_MODS)/.build"
	@cp -a "$(CURDIR)/oplus/dfr_combkey_monitor" "$(OUT_MODS)/.build/dfr_combkey_monitor"
	$(MAKE) -C "$(KSRC)" O="$(KDIR)" M="$(OUT_MODS)/.build/dfr_combkey_monitor" OPLUS_KSRC="$(KSRC)" \
		$(if $(filter yes,$(OPLUS_FEATURE_DFT_FEEDBACK)),OPLUS_HAS_DFT_FEEDBACK=1) \
		KBUILD_EXTRA_SYMBOLS="$(OUT_MODS)/.build/dfr_keyevent_handler/Module.symvers $(OUT_MODS)/.build/dfr_theia/Module.symvers$(if $(filter yes,$(OPLUS_FEATURE_DFT_FEEDBACK)), $(OUT_MODS)/.build/dft_kernel_fb/Module.symvers)" \
		$(LLVM_FLAGS) -j$(JOBS) modules
	@cp -f "$(OUT_MODS)/.build/dfr_combkey_monitor/oplus_bsp_dfr_combkey_monitor.ko" "$(OUT_MODS)/oplus_bsp_dfr_combkey_monitor.ko"
	@echo "Built: $(OUT_MODS)/oplus_bsp_dfr_combkey_monitor.ko"

dfr_ext: dfr_keyevent_handler dfr_theia dfr_shutdown_detect dfr_hung_task_enhance dfr_combkey_monitor

rpmh_statics:
	$(call build_oplus_mod,rpmh_statics,oplus_rpmh_statics.ko)

sync_fence:
	$(call build_oplus_mod,sync_fence,oplus_sync_fence.ko)

rpmh_sync_obs: rpmh_statics sync_fence

mm_memleak_detect:
	$(call build_oplus_mod,mm_memleak_detect,oplus_bsp_memleak_detect_simple.ko)

mm_sigkill_diag:
	$(call build_oplus_mod,mm_sigkill_diag,oplus_bsp_sigkill_diagnosis.ko)

mm_dump_tasks:
	$(call build_oplus_mod,mm_dump_tasks,oplus_bsp_dump_tasks_mem.ko)

mm_obs: mm_memleak_detect mm_sigkill_diag mm_dump_tasks

mm_proactive_compact:
	$(call build_oplus_mod,mm_proactive_compact,oplus_bsp_proactive_compact.ko)

mm_kswapd_opt:
	$(call build_oplus_mod,mm_kswapd_opt,oplus_bsp_kswapd_opt.ko)

mm_misc:
	$(call build_oplus_mod,mm_misc,oplus_bsp_mm_misc.ko)

mm_stat_obs: mm_proactive_compact mm_kswapd_opt mm_misc

mm_kshrink_slabd:
	$(call build_oplus_mod,mm_kshrink_slabd,oplus_bsp_kshrink_slabd.ko)

mm_pcppages_opt:
	$(call build_oplus_mod,mm_pcppages_opt,oplus_bsp_pcppages_opt.ko)

mm_async_reclaim: mm_kshrink_slabd mm_pcppages_opt

mm_mglru_opt:
	$(call build_oplus_mod,mm_mglru_opt,oplus_bsp_mglru_opt.ko)

mm_uxmem_opt:
	$(call build_oplus_mod,mm_uxmem_opt,oplus_bsp_uxmem_opt.ko)

mm_dynamic_readahead:
	$(call build_oplus_mod,mm_dynamic_readahead,oplus_bsp_dynamic_readahead.ko)

mm_policy_opt: mm_mglru_opt mm_uxmem_opt mm_dynamic_readahead

mm_file_read_record:
	$(call build_oplus_mod,mm_file_read_record,oplus_bsp_file_read_record.ko)

secure_common:
	$(call build_oplus_mod,secure_common,oplus_secure_common.ko)

storage_io_metrics:
	$(call build_oplus_mod,storage_io_metrics,oplus_bsp_storage_io_metrics.ko)

storage_file_record:
	$(call build_oplus_mod,storage_file_record,oplus_file_record.ko)

storage_log:
	$(call build_oplus_mod,storage_log,storage_log.ko)

storage_obs: storage_io_metrics storage_file_record storage_log

net_data_module:
	$(call build_oplus_mod,net_data_module,oplus_network_data_module.ko)

net_dns_hook:
	$(call build_oplus_mod,net_dns_hook,oplus_network_dns_hook.ko)

net_apps_monitor:
	$(call build_oplus_mod,net_apps_monitor,oplus_network_app_monitor.ko)

net_stats_calc:
	$(call build_oplus_mod,net_stats_calc,oplus_network_stats_calc.ko)

net_base: net_data_module net_dns_hook net_apps_monitor net_stats_calc

net_score:
	$(call build_oplus_mod,net_score,oplus_network_score.ko)

net_game_first:
	$(call build_oplus_mod,net_game_first,oplus_network_game_first.ko)

net_tuning:
	$(call build_oplus_mod,net_tuning,oplus_network_tuning.ko)

net_ext: net_score net_game_first net_tuning

wifi_wificapcenter:
	$(call build_oplus_mod,wifi_wificapcenter,oplus_wificapcenter.ko)

wifi_routerboost:
	$(call build_oplus_mod,wifi_routerboost,oplus_connectivity_routerboost.ko)

wifi_coop: wifi_wificapcenter wifi_routerboost

wifi_sla:
	$(call build_oplus_mod,wifi_sla,oplus_connectivity_sla.ko)

locking_strategy:
	$(call build_oplus_mod,locking_strategy,oplus_locking_strategy.ko)

clean:
	@rm -rf "$(OUT_MODS)"
