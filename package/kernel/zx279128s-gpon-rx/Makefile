include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zx279128s-gpon-rx
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zx279128s-gpon-rx
  SUBMENU:=Network Devices
  TITLE:=ZX279128S GPON MAC/SerDes RX monitor (Stage 3B, TX kill locked)
  DEPENDS:=@TARGET_sanechips +kmod-gn25l95-ddm
  FILES:=$(PKG_BUILD_DIR)/zx279128s-gpon-rx.ko
  AUTOLOAD:=$(call AutoProbe,zx279128s-gpon-rx)
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,zx279128s-gpon-rx))
