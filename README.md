# OpenWrt 24.10.8 for the Zyxel WSQ50 (Multy X)

**Experimental. Not tested on hardware yet. Use at your own risk.**

An unofficial build of OpenWrt 24.10.8 (kernel 6.6) with WSQ50 support added.

Why: other IPQ4019 devices are reported to reboot at random on 25.12.x but not on 24.10
([#22793](https://github.com/openwrt/openwrt/issues/22793), [#27032](https://github.com/openwrt/openwrt/issues/27032)).

- `patches/0001`: WSQ50 support by Jason Gaunt, from [openwrt PR #14028](https://github.com/openwrt/openwrt/pull/14028), unchanged.
- `patches/0002`: switches to the device description and upgrade script from the
  [WSQ50 support merged upstream](https://github.com/openwrt/openwrt/commit/2f3c6d41d48349e6519d2ac4762296c0ff3ba996),
  adapted to kernel 6.6. Settings live in the large eMMC partition, which the device tree names `rootfs_data`,
  so upgrades from current snapshots can carry settings over (the 5 GHz backhaul radio path must be changed, see below).
- `files/`: with no saved settings, the unit acts as a plain access point (DHCP client, no DHCP server).

Images are built by GitHub Actions; see the artifacts of the latest run. OpenWrt is licensed under GPL-2.0.

Settings from a kernel 6.18 snapshot: change `soc/40000000.pcie/` to `soc/40000000.pci/` in `/etc/config/wireless`.
