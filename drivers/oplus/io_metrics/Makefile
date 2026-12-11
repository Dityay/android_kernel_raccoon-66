# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I$(srctree)/ -DSOC_PLATFORM_IS_QCOM -DCONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS=1
obj-$(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS) += oplus_bsp_storage_io_metrics.o
oplus_bsp_storage_io_metrics-y := procfs.o io_metrics_entry.o block_metrics.o f2fs_metrics.o ufs_metrics.o abnormal_io.o
