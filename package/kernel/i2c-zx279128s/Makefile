include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=i2c-zx279128s
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/i2c-zx279128s
  SUBMENU:=I2C support
  TITLE:=Sanechips/ZTE ZX279128S I2C bus driver
  DEPENDS:=@TARGET_sanechips +kmod-i2c-core
  FILES:=$(PKG_BUILD_DIR)/i2c-zx279128s.ko
  AUTOLOAD:=$(call AutoProbe,i2c-zx279128s)
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,i2c-zx279128s))
