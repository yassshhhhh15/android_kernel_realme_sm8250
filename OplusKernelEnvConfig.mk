# SPDX-License-Identifier: GPL-2.0-only
#
# OplusKernelEnvConfig.mk — Unified SM8250 (Kona) Linux 6.18 target & feature matrix
#
# Design invariants:
#   1. All supported SM8250 devices share ONE core arm64 Image embedding a
#      multi-DTB handoff table selected at early boot by stock oplus,dtsi_no.
#   2. Never fork core kernel ABI per device with #ifdef guards; select
#      hardware variants via Device Tree properties and project tables.
#   3. OPLUS_FEATURE_* toggles control out-of-tree module staging and board
#      packaging in boards/<target>/board.mk.

OPLUS_TARGET ?= kebab

OPLUS_MK_ROOT := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
BOARD_DIR := $(OPLUS_MK_ROOT)/boards/$(OPLUS_TARGET)
ifeq ($(wildcard $(BOARD_DIR)/board.mk),)
$(error Unsupported OPLUS_TARGET='$(OPLUS_TARGET)': missing $(BOARD_DIR)/board.mk)
endif

include $(BOARD_DIR)/board.mk

OPLUS_FEATURE_SELINUX_ENFORCING ?= yes
OPLUS_FEATURE_KSU               ?= no
OPLUS_FEATURE_KMSG_WB           ?= yes
OPLUS_FEATURE_MSM_VIDC          ?= yes
OPLUS_FEATURE_CAMERA            ?= yes
OPLUS_FEATURE_TASK_CPUSTATS     ?= yes
OPLUS_FEATURE_MIDAS             ?= no
OPLUS_FEATURE_DFT_FEEDBACK      ?= no
OPLUS_FEATURE_DFR_DIAG          ?= no
OPLUS_FEATURE_DFR_OBS           ?= no
OPLUS_FEATURE_RPMH_SYNC_OBS     ?= no
OPLUS_FEATURE_MM_OBS            ?= no
OPLUS_FEATURE_MM_STAT_OBS       ?= no
OPLUS_FEATURE_MM_ASYNC_RECLAIM  ?= no
OPLUS_FEATURE_MM_POLICY_OPT     ?= no
OPLUS_FEATURE_MM_FRR            ?= no
OPLUS_FEATURE_SECURE_COMMON     ?= no
OPLUS_FEATURE_STORAGE_OBS       ?= no
OPLUS_FEATURE_TOUCH_SYNA        ?= yes
OPLUS_FEATURE_TOUCH_SEC         ?= no
OPLUS_FEATURE_CHG_2S_65W        ?= yes
OPLUS_FEATURE_CHG_1S_30W        ?= no
OPLUS_FEATURE_WIRELESS_CHG      ?= no
OPLUS_FEATURE_TRI_STATE_KEY     ?= no
OPLUS_FEATURE_PM8008            ?= yes
OPLUS_FEATURE_SDX55M            ?= yes

export OPLUS_TARGET OPLUS_PROJECT_ID OPLUS_BOARD_NAME OPLUS_DTB_NAME
export OPLUS_AB_SLOTS OPLUS_KMSG_WB_PART OPLUS_PANEL_FAMILY
export OPLUS_FEATURE_SELINUX_ENFORCING OPLUS_FEATURE_KSU OPLUS_FEATURE_KMSG_WB
export OPLUS_FEATURE_MSM_VIDC OPLUS_FEATURE_CAMERA OPLUS_FEATURE_TASK_CPUSTATS OPLUS_FEATURE_TOUCH_SYNA OPLUS_FEATURE_TOUCH_SEC
export OPLUS_FEATURE_MIDAS OPLUS_FEATURE_DFT_FEEDBACK
export OPLUS_FEATURE_DFR_DIAG OPLUS_FEATURE_DFR_OBS OPLUS_FEATURE_RPMH_SYNC_OBS OPLUS_FEATURE_MM_OBS OPLUS_FEATURE_MM_STAT_OBS OPLUS_FEATURE_MM_ASYNC_RECLAIM OPLUS_FEATURE_MM_POLICY_OPT OPLUS_FEATURE_MM_FRR OPLUS_FEATURE_SECURE_COMMON OPLUS_FEATURE_STORAGE_OBS
export OPLUS_FEATURE_CHG_2S_65W OPLUS_FEATURE_CHG_1S_30W OPLUS_FEATURE_WIRELESS_CHG
export OPLUS_FEATURE_TRI_STATE_KEY OPLUS_FEATURE_PM8008 OPLUS_FEATURE_SDX55M
