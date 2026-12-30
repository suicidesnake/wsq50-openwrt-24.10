include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wsq50-crashlog
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/wsq50-crashlog
  SUBMENU:=Other modules
  TITLE:=Keep the last kernel log in RAM over a warm reset
  DEPENDS:=@TARGET_ipq40xx
  FILES:=$(PKG_BUILD_DIR)/wsq50-crashlog.ko
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,wsq50-crashlog))
