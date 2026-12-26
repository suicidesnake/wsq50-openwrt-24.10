#!/bin/sh
# Decompile a WSQ50 device tree and check the parts that decide whether settings survive.
set -e
dtc -q -I dtb -O dts "$1" > wsq50.decompiled.dts
python3 - <<'P'
import re
t = open('wsq50.decompiled.dts').read()
card = t[t.index('mmc-card'):]
parts = re.findall(r'partition@([0-9a-f]+) \{\s*label = "([^"]+)";\s*reg = <(\S+) (\S+)>;', card)[:10]
got = [(l, int(a, 16) // 512, int(s, 16) // 512) for _, l, a, s in parts]
want = [('reserved', 34, 8192), ('romd', 8226, 8192), ('header', 16418, 2048), ('kernel', 18466, 8192),
        ('rootfs', 26658, 131072), ('header_1', 157730, 2048), ('kernel_1', 159778, 8192),
        ('rootfs_1', 167970, 131072), ('bu1', 299042, 524288), ('rootfs_data', 823330, 6909884)]
for g, w in zip(got, want):
    print('ok ' if g == w else 'BAD', g, w)
assert got[:9] == want[:9] and got[9][:2] == want[9][:2], 'partition table mismatch'
assert 'fstools_ignore_partname' not in t
assert t.count('qcom,ath10k-calibration-variant = "Zyxel-WSQ50"') == 3
print('device tree ok, last partition sectors:', got[9][2])
P
