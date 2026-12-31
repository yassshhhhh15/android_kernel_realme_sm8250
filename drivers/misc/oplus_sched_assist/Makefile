# SPDX-License-Identifier: GPL-2.0-only

# Allow define_trace.h to include the local trace header again.
CFLAGS_sa_scene.o := -I$(src)
CFLAGS_sa_binder.o := -I$(srctree)/drivers/android
obj-y += sa_scene.o sa_task.o sa_ioctl.o sa_im.o sa_impt.o
obj-$(CONFIG_OPLUS_SCHED_ASSIST_KUNIT_TEST) += sa_scene_test.o sa_ux_test.o sa_im_test.o sa_eas_test.o sa_binder_test.o
obj-$(CONFIG_OPLUS_SCHED_ASSIST_EAS) += sa_eas.o
obj-$(CONFIG_OPLUS_SCHED_ASSIST_BINDER) += sa_binder.o
