# SPDX-License-Identifier: GPL-2.0-only
# Out-of-tree SM8250 Linux 6.18 DLKM builder

KSRC        ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
KDIR        ?= $(KSRC)/out/core
OUT_MODS    ?= $(KSRC)/out/modules/$(OPLUS_TARGET)
JOBS        ?= $(shell nproc)

include $(KSRC)/OplusKernelEnvConfig.mk

LLVM_FLAGS := ARCH=arm64 LLVM=1 LLVM_IAS=1 CC=clang LD=ld.lld \
	AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump \
	READELF=llvm-readelf STRIP=llvm-strip

.PHONY: all clean msm_vidc camera task_cpustats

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

clean:
	@rm -rf "$(OUT_MODS)"
