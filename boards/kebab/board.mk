# SPDX-License-Identifier: GPL-2.0-only
# OnePlus 8T (KB2000 / kebab, Project 19805, SM8250)

OPLUS_BOARD_NAME            ?= kebab
OPLUS_PROJECT_ID            ?= 19805
OPLUS_AB_SLOTS              ?= 1
OPLUS_DTB_NAME              ?= qcom/sm8250-oplus-19805.dtb
OPLUS_KMSG_WB_PART          ?= kernel_log
OPLUS_PANEL_FAMILY          ?= amb655x

OPLUS_FEATURE_MSM_VIDC      ?= yes
OPLUS_FEATURE_CAMERA        ?= yes
OPLUS_FEATURE_TOUCH_SYNA    ?= yes
OPLUS_FEATURE_TOUCH_SEC     ?= no
OPLUS_FEATURE_CHG_2S_65W    ?= yes
OPLUS_FEATURE_CHG_1S_30W    ?= no
OPLUS_FEATURE_WIRELESS_CHG  ?= no
OPLUS_FEATURE_TRI_STATE_KEY ?= yes
OPLUS_FEATURE_PM8008        ?= yes
OPLUS_FEATURE_SDX55M        ?= yes
