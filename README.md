# Zyxel Multy X (WSQ50) crash-hunting image

OpenWrt main at `b1a5dd519a` (Linux 6.18) for the Zyxel WSQ50, with nothing changed except what is needed to record
why ipq40xx devices reboot silently (openwrt/openwrt#22793, openwrt/openwrt#27032).

- `patches/`: reserves 1 MiB of RAM so the last kernel messages survive a crash, and turns on allocation tracking at boot.
- `kernel/core.config`: the options every variant has.
- `kernel/extra.config`: more checks, if the kernel still fits the 4 MiB partition.
- `kernel/small.config`: builds the kernel for size to make room.

After a crash the log is in `/sys/fs/pstore`. Addresses are resolved with `kernel-debug.tar.zst` from the same build.
This is a test image. It contains no fix.
