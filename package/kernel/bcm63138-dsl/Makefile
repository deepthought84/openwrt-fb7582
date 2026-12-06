# SPDX-License-Identifier: GPL-2.0-only
#
# Open BCM63138 DSL PHY driver (mainline backend). The PHY firmware (adsl_phy_anxa.bin) is not included:
# it comes from the user's own FRITZ!OS. Not loaded at boot (DSL PHY access stays out of the boot path).
# Sources in ./src.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63138-dsl
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_SRC_DIR:=$(CURDIR)/src

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63138-dsl
  SUBMENU:=Network Devices
  TITLE:=BCM63138 DSL PHY driver
  DEPENDS:=@TARGET_bcm63138 +kmod-bcm63138-runner
  FILES:=$(PKG_BUILD_DIR)/bcm63138_dsl.ko
endef

define KernelPackage/bcm63138-dsl/description
  Open driver for the BCM63138 DSL PHY (G.fast/VDSL/ADSL). Reports Showtime to the runner's ptm0.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	rsync -a --exclude='*.o' --exclude='*.ko' --exclude='*.mod' --exclude='*.mod.c' --exclude='.*.cmd' \
		--exclude='Module.symvers' --exclude='modules.order' --exclude='out' --exclude='test' \
		--exclude='*.pre-*' $(PKG_SRC_DIR)/ $(PKG_BUILD_DIR)/
endef

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) M="$(PKG_BUILD_DIR)" BACKEND=mainline modules
endef

$(eval $(call KernelPackage,bcm63138-dsl))
