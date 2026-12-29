# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I$(src) -I$(srctree)/kernel/sched -I$(srctree)/kernel/time
ccflags-y += -Wno-missing-prototypes -Wno-missing-declarations

obj-$(CONFIG_HMBIRD_SCHED_BPF) += \
	main.o \
	hmbird_common_sysctl.o \
	hmbird_dfx.o \
	hmbird_kfunc.o \
	hmbird_minidump.o \
	hmbird_II/hmbird_II.o \
	hmbird_II/hmbird_II_freqgov.o \
	hmbird_II/hmbird_II_shadow_tick.o \
	hmbird_II/hmbird_II_sysctl.o \
	hmbird_CameraScene/hmbird_CameraBoost.o \
	hmbird_CameraScene/hmbird_CameraScene.o \
	hmbird_CameraScene/hmbird_CameraScene_sysctl.o \
	hmbird_CameraScene/wake_boost.o
