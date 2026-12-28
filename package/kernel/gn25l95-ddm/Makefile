include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=gn25l95-ddm
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/gn25l95-ddm
  SUBMENU:=Hardware Monitoring Support
  TITLE:=Read-only Semtech GN25L95 BOSA DDM monitor
  DEPENDS:=@TARGET_sanechips +kmod-i2c-core +kmod-i2c-zx279128s +kmod-hwmon-core
  FILES:=$(PKG_BUILD_DIR)/gn25l95-ddm.ko
  AUTOLOAD:=$(call AutoProbe,gn25l95-ddm)
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,gn25l95-ddm))
