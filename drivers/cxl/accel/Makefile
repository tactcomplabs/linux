# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_CXL_ACCEL_CORE) += cxl_accel_core.o
obj-$(CONFIG_CXL_ACCEL_NATIVE_PCI) += cxl_accel_native_pci.o

ccflags-y += -I$(srctree)/drivers/cxl

cxl_accel_core-y := core.o
cxl_accel_native_pci-y := native.o
