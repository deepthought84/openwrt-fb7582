# SPDX-License-Identifier: GPL-2.0-only
#
# BCM63138 runner (RDP) Ethernet + DSL (PTM/SAR) data path: Broadcom GPL RDP sources + mainline glue.
# Sources in ./src.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63138-runner
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_SRC_DIR:=$(CURDIR)/src

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63138-runner
  SUBMENU:=Network Devices
  TITLE:=BCM63138 runner Ethernet/DSL data path
  DEPENDS:=@TARGET_bcm63138
  FILES:=$(PKG_BUILD_DIR)/bcm63138-runner.ko
  AUTOLOAD:=$(call AutoProbe,bcm63138-runner)
endef

define KernelPackage/bcm63138-runner/description
  Open driver for the BCM63138 runner (RDP): eth0 (switch conduit), eth1 (GbE WAN), ptm0 (DSL via SAR).
endef

# copy without the artifacts of out-of-tree test builds
define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	rsync -a --exclude='*.o' --exclude='*.ko' --exclude='*.mod' --exclude='*.mod.c' --exclude='.*.cmd' \
		--exclude='Module.symvers' --exclude='modules.order' --exclude='*.test*' --exclude='*.orig' \
		$(PKG_SRC_DIR)/ $(PKG_BUILD_DIR)/
endef

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,bcm63138-runner))
