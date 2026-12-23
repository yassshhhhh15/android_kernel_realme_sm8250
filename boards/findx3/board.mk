# SPDX-License-Identifier: GPL-2.0-only
# OPPO Find X3 (PEDM00 / OP4E5D, Project 20061, SM8250-AC)

OPLUS_BOARD_NAME            ?= findx3
OPLUS_PROJECT_ID            ?= 20061
OPLUS_AB_SLOTS              ?= 0
OPLUS_DTB_NAME              ?= qcom/sm8250-oplus-20061.dtb
OPLUS_KMSG_WB_PART          ?= oplusreserve5
OPLUS_PANEL_FAMILY          ?= s6e3hc3

OPLUS_FEATURE_MSM_VIDC      ?= yes
OPLUS_FEATURE_CAMERA        ?= yes
OPLUS_FEATURE_TOUCH_SYNA    ?= yes
OPLUS_FEATURE_TOUCH_SEC     ?= no
OPLUS_FEATURE_CHG_2S_65W    ?= yes
OPLUS_FEATURE_CHG_1S_30W    ?= no
OPLUS_FEATURE_WIRELESS_CHG  ?= yes
OPLUS_FEATURE_TRI_STATE_KEY ?= no
OPLUS_FEATURE_PM8008        ?= yes
OPLUS_FEATURE_SDX55M        ?= yes
