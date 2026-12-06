# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

# EVA (AVM bootloader) raw RAM image: zImage + appended DTB, loaded and started at 0x2800000.
# EVA RAM boot fails above 4 MiB payload (mkeva-raw.py refuses those).
define Build/eva-raw
	python3 $(TOPDIR)/target/linux/$(BOARD)/image/mkeva-raw.py $@.new 0x2800000 0x2800000 $@
	mv $@.new $@
endef

define Device/Default
  PROFILES := Default
  KERNEL_DEPENDS = $$(wildcard $(DTS_DIR)/broadcom/$$(DEVICE_DTS).dts)
  KERNEL_NAME := zImage
  KERNEL_INSTALL := 1
  KERNEL_INITRAMFS :=
  IMAGES :=
  DEVICE_DTS_DIR := $(DTS_DIR)/broadcom
endef

define Device/avm_fritzbox-7582
  DEVICE_VENDOR := AVM
  DEVICE_MODEL := FRITZ!Box 7582
  DEVICE_DTS := bcm63138-avm-fritzbox-7582
  # kernel slot format = FRITZ!OS kernel slot (checked against the stock slot, 2026-12-05): lzma2eva record
  # (magic 0xfeed1281, LZMA lc3/lp0/pb2 with 8 MiB dictionary like stock, data CRC32, record checksum, entry).
  # Payload: zImage + DTB, unpacked by EVA to 0x2800000 and started there (same address as the RAM boots).
  # Kernel slots and EVA RAM boot are both limited to 4 MiB.
  KERNEL_LOADADDR := 0x2800000
  KERNEL_SIZE := 4096k
  KERNEL := kernel-bin | append-dtb | lzma-no-dict -lc3 -lp0 -pb2 -d23 | eva-image | check-size 4096k
  DEVICE_PACKAGES := kmod-bcm63138-dsl
endef
TARGET_DEVICES += avm_fritzbox-7582

$(eval $(call BuildImage))
