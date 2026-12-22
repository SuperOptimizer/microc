#!/bin/sh
# scripts/firmware.sh DIR: the firmware of NVIDIA's GB20x cards (64 MB; NVIDIA's licence: LICENCE.nvidia there) from
# linux-firmware into DIR, for nvgsp. What is there already and whole stays.
[ $# = 1 ] || { echo "usage: $0 DIR" >&2; exit 2; }
mkdir -p "$1" || exit 1
from=https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/nvidia
while read -r sum path; do
    f=$1/${path##*/}
    if ! echo "$sum  $f" | sha256sum -c --status 2>/dev/null; then
        curl -fsSL --retry 6 -o "$f.part" "$from/$path" && echo "$sum  $f.part" | sha256sum -c --status && mv "$f.part" "$f" ||
            { rm -f "$f.part"; echo "$0: $path: not there, or not what it was" >&2; exit 1; }
    fi
    echo "$f"
done <<END
a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f ga102/gsp/gsp-570.144.bin
cb59a35c1d4bd1274d7267fd10243c29f843ff41c851b9cbd59f5af2ddd7fece gb202/gsp/fmc-570.144.bin
d40b48e431d1707dc77af3605db358ed7a32ebfc2830eb74de2eddb4d3025071 gb202/gsp/bootloader-570.144.bin
END
