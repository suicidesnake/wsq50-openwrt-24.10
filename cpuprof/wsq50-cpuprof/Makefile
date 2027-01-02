include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wsq50-cpuprof
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/wsq50-cpuprof
  SUBMENU:=Other modules
  TITLE:=Sample what every CPU is running
  DEPENDS:=@TARGET_ipq40xx
  FILES:=$(PKG_BUILD_DIR)/wsq50-cpuprof.ko
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,wsq50-cpuprof))
