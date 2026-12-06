# SPDX-License-Identifier: GPL-2.0-only
#
# Broadcom BCM63138 (BCMBCA, ARMv7) with the open runner Ethernet/DSL drivers (local port, FRITZ!Box 7582)

include $(TOPDIR)/rules.mk

ARCH:=arm
BOARD:=bcm63138
BOARDNAME:=Broadcom BCM63138 (BCMBCA ARMv7)
FEATURES:=squashfs nand ubifs usb gpio ramdisk
# soft-float: on the 63138 only CPU0 has a VFP, the SMP kernel disables it
CPU_TYPE:=cortex-a9
SUBTARGETS:=generic

KERNEL_PATCHVER:=6.18

define Target/Description
	Build firmware images for Broadcom BCM63138 based devices (AVM FRITZ!Box 7582).
endef

include $(INCLUDE_DIR)/target.mk

KERNELNAME:=zImage dtbs

DEFAULT_PACKAGES += kmod-bcm63138-runner kmod-gpio-button-hotplug kmod-leds-gpio

$(eval $(call BuildTarget))
