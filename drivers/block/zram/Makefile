# SPDX-License-Identifier: GPL-2.0-only

zram-y	:=	zcomp.o zram_drv.o

zram-$(CONFIG_ZRAM_BACKEND_LZO)		+= backend_lzorle.o backend_lzo.o
zram-$(CONFIG_ZRAM_BACKEND_LZ4)		+= backend_lz4.o
zram-$(CONFIG_ZRAM_BACKEND_LZ4HC)	+= backend_lz4hc.o
zram-$(CONFIG_ZRAM_BACKEND_ZSTD)	+= backend_zstd.o
zram-$(CONFIG_ZRAM_BACKEND_DEFLATE)	+= backend_deflate.o
zram-$(CONFIG_ZRAM_BACKEND_842)		+= backend_842.o
zram-$(CONFIG_ZRAM_ANDROID_IOCTL)	+= zram_ioctl.o

obj-$(CONFIG_ZRAM)	+=	zram.o

ccflags-$(CONFIG_HYBRIDSWAP) += -DCONFIG_HYBRIDSWAP_OPLUS_ZRAM
zram-$(CONFIG_HYBRIDSWAP) += hybridswap/hybridmain.o hybridswap/display.o
zram-$(CONFIG_HYBRIDSWAP_SWAPD) += hybridswap/hybridswapd.o
zram-$(CONFIG_HYBRIDSWAP_CORE) += hybridswap/hybridswap.o
zram-$(CONFIG_KCOMPRESSD) += kcompressd/kcompressd.o

ccflags-$(CONFIG_OPLUS_ZRAM_OPT) += -DCONFIG_DYNAMIC_TUNING_SWAPPINESS -DCONFIG_OPLUS_BALANCE_ANON_FILE_RECLAIM -DCONFIG_OPLUS_EXTRA_FREE_KBYTES
obj-$(CONFIG_OPLUS_ZRAM_OPT) += zram_opt.o
