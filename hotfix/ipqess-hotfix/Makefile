include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=ipqess-hotfix
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/ipqess-hotfix
  SUBMENU:=Network Devices
  TITLE:=Runtime fix for the built-in IPQ4019 ethernet driver
  DEPENDS:=@TARGET_ipq40xx
  FILES:=$(PKG_BUILD_DIR)/ipqess-hotfix.ko
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,ipqess-hotfix))
