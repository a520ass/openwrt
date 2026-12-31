# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

# cspboot only boots a kernel that starts with the 32-byte ZTE slot marker.
define Build/zte-slot-marker
	( printf '\063\063\063\063\314\314\314\314\210\210\210\210\335\335\335\335'; \
	  printf '\377\377\377\377\377\377\377\377\377\377\377\377\377\377\377\377'; \
	  cat $@ ) > $@.new
	mv $@.new $@
endef

# The initramfs image is started from U-Boot after a TFTP download.  U-Boot
# leaves its Ethernet running, with its packet buffers at 0x41000000 and its
# free-buffer list at 0x41800000.  A kernel unpacked at 0x40008000 lands on
# top of them, and a frame that arrives during early boot makes the buffer
# manager read kernel bytes as buffer numbers: it locks up (no RX, no TX)
# and the hardware writes packet data into the kernel.  Load the initramfs
# kernel at 0x48008000 instead (AUTO_ZRELADDR unpacks it there); the RAM
# below 0x48000000 is left unused by this RAM-only system.
define Build/uImage-ramboot
	$(if $(UIMAGE_TIME),SOURCE_DATE_EPOCH="$(UIMAGE_TIME)") \
	mkimage -A $(LINUX_KARCH) -O linux -T kernel -C none \
		-a 0x48008000 -e 0x48008000 \
		-n '$(call toupper,$(LINUX_KARCH)) $(VERSION_DIST) Linux-$(LINUX_VERSION)' \
		-d $@ $@.new
	mv $@.new $@
endef

# FIT/ramboot load address.  Keep the compressed zImage off its own
# decompression target (0x40008000, AUTO_ZRELADDR) so bootm can unpack it
# safely; the FIT configuration name is config-1 for U-Boot bootm <addr>#config-1.
FIT_RAMBOOT_ADDR := 0x42800040

define Build/fit-ramboot
	$(TOPDIR)/scripts/mkits.sh -D $(DEVICE_NAME) -o $@.its -k $@ \
		-C $(word 1,$(1)) \
		$(if $(word 2,$(1)),-d $(word 2,$(1))) \
		-a $(FIT_RAMBOOT_ADDR) -e $(FIT_RAMBOOT_ADDR) -c config-1 \
		-A $(LINUX_KARCH) -v $(LINUX_VERSION)
	$(call Build/fit-image,$(1))
endef

define Device/Default
  PROFILES := Default
  DEVICE_VENDOR := ZTE
  DEVICE_DTS_DIR := ../dts
  KERNEL_LOADADDR := 0x40008000
  KERNEL_ENTRY := 0x40008000
  KERNEL_NAME := zImage
  KERNEL_SIZE := 4096k
  KERNEL := kernel-bin | append-dtb | uImage none | zte-slot-marker | \
	check-size $$(KERNEL_SIZE)
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  UBINIZE_OPTS := -E 5
  KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage-ramboot
  KERNEL_INITRAMFS_SUFFIX := .uImage
endef

define Device/zte_zxhn-h3600
  DEVICE_MODEL := ZXHN H3600
  DEVICE_ALT0_VENDOR := ZTE
  DEVICE_ALT0_MODEL := ZXHN H1600
  DEVICE_DTS := zx279128s-zte-zxhn-h3600
  DEVICE_PACKAGES := kmod-mt7915e kmod-mt7915-firmware kmod-usb3 \
	kmod-usb-dwc3-generic-plat kmod-usb-ledtrig-usbport
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += zte_zxhn-h3600


# Slot 0 factory image (0x140 ZTE header + FIT + 128 KiB JFFS2 marker +
# SquashFS rootfs), written to mtd6 "kernel" @0x01a00000 by stock zxboot.
# Mirrors Carton-qin tools/pack_f673av9a.py from build-phase2.yml.
define Build/f673av9a-factory
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) \
	python3 $(TOPDIR)/tools/pack_f673av9a.py pack \
		--zimage $(IMAGE_KERNEL) \
		--dtb $(KDIR)/image-$(firstword $(DEVICE_DTS)).dtb \
		--rootfs $(IMAGE_ROOTFS) \
		--mkimage $(STAGING_DIR_HOST)/bin/mkimage \
		--mkfs-jffs2 $(STAGING_DIR_HOST)/bin/mkfs.jffs2 \
		--out $@
endef

define Device/zte_zxhn-f673av9a
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F673AV9a
  DEVICE_VARIANT := V9.0
  DEVICE_DTS := zx279128s-zte-f673av9a
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 5120k
  KERNEL := kernel-bin
  KERNEL_INITRAMFS := kernel-bin | fit-ramboot none $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  KERNEL_INITRAMFS_SUFFIX := .itb
  DEVICE_PACKAGES := kmod-mt7603 kmod-mt7615e kmod-mt7663-firmware-ap \
	ppp ppp-mod-pppoe kmod-nft-offload \
	kmod-usb3 kmod-usb-dwc2 kmod-usb-dwc3-generic-plat kmod-usb-storage kmod-usb-ledtrig-usbport \
	kmod-fs-vfat kmod-fs-ext4 kmod-nls-cp437 kmod-nls-iso8859-1 kmod-nls-utf8 \
	libustream-mbedtls luci luci-i18n-base-zh-cn luci-proto-ppp luci-app-firewall luci-app-ttyd \
	kmod-i2c-zx279128s kmod-gn25l95-ddm kmod-zx279128s-gpon-rx \
	iw pciutils nand-utils mtd dropbear ip-full
  IMAGES := factory.bin sysupgrade.bin
  IMAGE/factory.bin := f673av9a-factory
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += zte_zxhn-f673av9a

$(eval $(call BuildImage))
