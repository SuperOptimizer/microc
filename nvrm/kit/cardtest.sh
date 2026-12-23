#!/bin/sh
# cardtest.sh: tries nvrm on a real card (GeForce RTX 50), without NVIDIA's driver, and writes down all that comes of it. As root, on Linux.
#   sh cardtest.sh                  the NVIDIA GPUs here, and what is in the way of a try; changes nothing
#   sh cardtest.sh CARD             tries CARD (0000:01:00.0), which is vfio-pci's already
#   sh cardtest.sh CARD --take      takes it from its driver first, with its sound and what else is on the board, and gives all back at the end
#     --force                       also if a screen hangs on it, or the computer started with it: that goes dark
#     --no-cuda  --no-vm            without the CUDA programs; without the second round, in a virtual machine with micros
# It refuses what it cannot do safely: a card that a program uses, or one that shares its IOMMU group with something else.
# The log is cardtest-DATE.log beside this file: no names of the computer or its users are in it, nor serial numbers.
here=$(cd "$(dirname "$0")" && pwd) || exit 1
if [ -z "$CARDTEST_LOG" ]; then
    log=$here/cardtest-$(date +%Y%m%d-%H%M%S).log; [ $# -gt 0 ] || log=/dev/null
    st=$(mktemp) || exit 1
    trap : INT TERM HUP # (the other one gives the card back first)
    { trap : INT TERM HUP; CARDTEST_LOG=$log sh "$0" "$@" 2>&1; echo $? > "$st"; } | (trap '' INT TERM HUP; exec tee "$log")
    s=$(cat "$st"); rm -f "$st"
    [ $# = 0 ] || echo "The log: $log"
    exit "${s:-1}"
fi
VENDOR=${CARDTEST_VENDOR:-0x10de} CLASS=${CARDTEST_CLASS:-0x03}   # (others to try this file itself)
P=/sys/bus/pci/devices
card= take= force= cuda=1 vm=1
for a; do
    case $a in
    --take) take=1;; --force) force=1;; --no-cuda) cuda=;; --no-vm) vm=;;
    [0-9a-f]*:*:*.*|fake) card=$a;; [0-9a-f]*:*.*) card=0000:$a;;
    *) sed -n '2,10s/^# \{0,1\}//p' "$0"; exit 2;;
    esac
done
say() { echo "cardtest: $*"; }
die() { say "$*"; exit 1; }
driver() { d=$(readlink "$P/$1/driver") && echo "${d##*/}"; }
functions() { for f in "$P/${1%.*}".*; do [ -e "$f" ] && echo "${f##*/}"; done; }

# ---- who uses it ----
nodes() { # the files in /dev that lead to the function $1
    m=$(sed -n 's/^Device Minor:[^0-9]*//p' "/proc/driver/nvidia/gpus/$1/information" 2>/dev/null)
    [ -z "$m" ] || echo "/dev/nvidia$m"
    for d in "$P/$1"/drm/card* "$P/$1"/drm/renderD*; do [ -e "$d" ] && echo "/dev/dri/${d##*/}"; done
    for d in "$P/$1"/sound/card*; do
        [ -e "$d" ] || continue
        for e in /dev/snd/*C"${d##*/card}" /dev/snd/*C"${d##*/card}"D*; do [ -e "$e" ] && echo "$e"; done
    done
}
users() { # "PID name file" of each that has one of the files on stdin open
    list=$(tr '\n' ' ')
    ls -l /proc/[0-9]*/fd 2>/dev/null | awk -v list="$list" '
        BEGIN { n = split(list, a, " "); for (i = 1; i <= n; i++) want[a[i]] = 1 }
        /^\/proc\// { split($1, b, "/"); pid = b[3] }
        ($NF in want) && !seen[pid, $NF]++ { print pid, $NF }' |
    while read -r pid file; do echo "$pid $(cat "/proc/$pid/comm" 2>/dev/null) $file"; done
}

# ---- what is in the way ----
# a line for each thing; "!" first: not even with --take, "f": only with --force, "t": --take does it
hurdles() {
    c=$1
    g=$(readlink "$P/$c/iommu_group") || echo "! there is no I/O MMU in use: turn it on in the firmware (AMD: IOMMU, SVM; Intel: VT-d), on Intel also intel_iommu=on on the kernel's command line"
    for d in ${g:+"$P/$c/iommu_group/devices"/*}; do
        d=${d##*/}
        case $d in "${c%.*}".*) continue;; esac
        case $(cat "$P/$d/class") in 0x0604*|0x0600*) continue;; esac
        echo "! $d (class $(cat "$P/$d/class"), $(driver "$d" || echo no driver)) is in the same IOMMU group and would have to go, too: another slot may help"
    done
    for d in "$P"/*; do # nvrmtool and CUDA programs take the first
        d=${d##*/}
        case $d in "${c%.*}".*) continue;; esac
        [ "$(cat "$P/$d/vendor")" = "$VENDOR" ] && case $(cat "$P/$d/class") in $CLASS*) [ "$(driver "$d")" = vfio-pci ] && echo "! $d is vfio-pci's, too: only one can be at a time";; esac
    done
    [ "$(cat "$P/$c/boot_vga" 2>/dev/null)" != 1 ] || [ "$(driver "$c")" = vfio-pci ] || echo "f the computer started with this card's picture"
    for d in "$P/$c"/drm/card*/card*-*/status; do [ "$(cat "$d" 2>/dev/null)" = connected ] && d=${d%/status} && echo "f a screen hangs on it (${d##*/})"; done
    for d in "$P/$c"/graphics/fb*; do [ -e "$d" ] && echo "f the console is on it (${d##*/})"; done
    for f in $(functions "$c"); do
        [ "$(driver "$f")" = vfio-pci ] || echo "t $f has the driver $(driver "$f" || echo "(none)"), not vfio-pci"
        nodes "$f" | users | while read -r pid name file; do echo "! $name (process $pid) has $file open: stop it$([ "$name" != nvidia-persiste ] || echo ": systemctl stop nvidia-persistenced")"; done
    done
    g=${g##*/}
    [ -z "$g" ] || [ ! -e "/dev/vfio/$g" ] || echo "/dev/vfio/$g" | users | while read -r pid name file; do echo "! $name (process $pid) has the card through VFIO"; done
}
about() { # a card, in a few lines
    c=$1
    echo "$c: $(cat "$P/$c/vendor"):$(cat "$P/$c/device") revision $(cat "$P/$c/revision" 2>/dev/null), driver $(driver "$c" || echo "(none)")"
    sed -n -e '/^Model/p' -e '/^Video BIOS/p' "/proc/driver/nvidia/gpus/$c/information" 2>/dev/null | sed 's/^/  /'
    echo "  link: $(cat "$P/$c/current_link_speed" 2>/dev/null) x$(cat "$P/$c/current_link_width" 2>/dev/null) now, $(cat "$P/$c/max_link_speed" 2>/dev/null) x$(cat "$P/$c/max_link_width" 2>/dev/null) at most; reset by: $(cat "$P/$c/reset_method" 2>/dev/null || echo "?"); power $(cat "$P/$c/power_state" 2>/dev/null)"
    i=0; while read -r a b _ && [ $i -lt 6 ]; do [ "$a" = 0x0000000000000000 ] || echo "  BAR$i: $(((b - a + 1) >> 20)) MB"; i=$((i + 1)); done < "$P/$c/resource"
    for f in $(functions "$c"); do [ "$f" = "$c" ] || echo "  $f: class $(cat "$P/$f/class"), driver $(driver "$f" || echo "(none)")"; done
}
machine() {
    echo "$(uname -srm); $(sed -n 's/^PRETTY_NAME="\{0,1\}\([^"]*\).*/\1/p' /etc/os-release 2>/dev/null)"
    echo "$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -1), $(grep -c ^processor /proc/cpuinfo) processors, $(($(sed -n 's/^MemTotal: *\([0-9]*\).*/\1/p' /proc/meminfo) >> 20)) GB"
    echo "board: $(cat /sys/class/dmi/id/board_vendor /sys/class/dmi/id/board_name /sys/class/dmi/id/bios_version 2>/dev/null | tr '\n' ' ')"
    echo "NVIDIA's driver: $(cat /sys/module/nvidia/version 2>/dev/null || echo "not loaded"); command line: $(tr ' ' '\n' < /proc/cmdline | grep -i -e iommu -e vfio -e nvidia -e nouveau -e pci | tr '\n' ' ')"
}
cards() {
    for d in "$P"/*; do [ "$(cat "$d/vendor")" = "$VENDOR" ] && case $(cat "$d/class") in $CLASS*) echo "${d##*/}";; esac; done
}

[ "$(id -u)" = 0 ] || die "this needs root"
cat "$here/versions" 2>/dev/null
machine
if [ -z "$card" ]; then
    [ -n "$(cards)" ] || die "there is no NVIDIA GPU here"
    for c in $(cards); do
        echo; about "$c"
        h=$(hurdles "$c")
        echo "$h" | sed -n -e 's/^! /  IN THE WAY: /p' -e 's/^f /  only with --force: /p' -e 's/^t /  --take changes that: /p'
        case "
$h" in *"
!"*) ;; *) echo "  to try it: sh $0 $c$([ -z "$h" ] || echo " --take")$(echo "$h" | grep -q '^f' && echo " --force")";; esac
    done
    exit 0
fi

# ---- taking it, and giving it back ----
taken=
bind() { # FUNCTION DRIVER: from whatever it has now to that ("": whichever wants it). A driver may wait for ever for its users: we do not
    if [ -e "$P/$1/driver" ]; then
        (echo "$1" > "$P/$1/driver/unbind") & w=$!; i=0
        while [ -e "$P/$1/driver" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i + 1)); done
        [ ! -e "$P/$1/driver" ] || { say "$1: $(driver "$1") does not let go of it. It may still be waiting (process $w): then only a new start of the computer helps"; return 1; }
        wait $w
    fi
    echo "$2" > "$P/$1/driver_override"
    echo "$1" > /sys/bus/pci/drivers_probe
    [ "$(driver "$1")" = "$2" ] || { [ -z "$2" ] && [ -e "$P/$1/driver" ]; } || return 1
}
give_back() {
    trap '' INT TERM HUP
    [ -z "$taken" ] || echo
    for t in $taken; do
        f=${t%=*} was=${t##*=}
        bind "$f" ""
        [ "$(driver "$f")" = "$was" ] && say "$f is $was's again" && continue
        [ -z "$was" ] && say "$f has no driver, as before" && continue
        echo "$f" > "/sys/bus/pci/drivers/$was/bind" 2>/dev/null
        [ "$(driver "$f")" = "$was" ] && say "$f is $was's again" || say "$f: $was does NOT have it again: try  echo $f > /sys/bus/pci/drivers/$was/bind  or start the computer again"
    done
    taken=
    [ -z "$vmdir" ] || rm -rf "$vmdir"
    news
}
lines=$(dmesg 2>/dev/null | wc -l)
news() { # what the kernel had to say meanwhile
    n=$(dmesg 2>/dev/null | tail -n +$((lines + 1)) | grep -i -e vfio -e nvidia -e NVRM -e DMAR -e AMD-Vi -e iommu -e AER -e pcieport -e "${card%.*}" | grep -v -i -e 'GPU-[0-9a-f]*-' | tail -100)
    [ -z "$n" ] || { echo; echo "==== the kernel's log ===="; echo "$n"; }
}
vmdir=
trap give_back EXIT
trap 'say "stopped"; exit 130' INT TERM HUP
arg=$card
if [ "$card" != fake ]; then
    [ -d "$P/$card" ] || die "$card: there is no such device"
    [ "$(cat "$P/$card/vendor")" = "$VENDOR" ] || die "$card is not NVIDIA's"
    case $(cat "$P/$card/class") in $CLASS*) ;; *) die "$card is not a GPU";; esac
    about "$card"
    h=$(hurdles "$card")
    [ -z "$h" ] || echo "$h" | sed 's/^. /  /'
    case "
$h" in *"
!"*) die "so nothing was done";; esac
    ! echo "$h" | grep -q '^f' || [ -n "$force" ] || die "so nothing was done (--force: do it all the same)"
    ! echo "$h" | grep -q '^t' || [ -n "$take" ] || die "so nothing was done (--take: take it from its driver)"
    modprobe vfio-pci 2>/dev/null; modprobe vfio_iommu_type1 2>/dev/null
    [ -d /sys/bus/pci/drivers/vfio-pci ] || die "this kernel has no vfio-pci"
fi
if [ -e "$here/fake" ]; then arg='#0'
else sh "$here/firmware.sh" "$here/fw" > /dev/null || die "without the firmware there is nothing to try; its files can also be put into $here/fw by hand"; fi
if [ "$card" != fake ]; then
    for f in $(functions "$card"); do
        was=$(driver "$f")
        [ "$was" = vfio-pci ] && continue
        taken="$taken $f=$was"
        bind "$f" vfio-pci || die "$f: vfio-pci does not get it"
        say "$f is vfio-pci's"
    done
fi

# ---- the tries ----
bad=0
[ -n "$cuda" ] || export CARDRUN_SKIP=cuda
echo; echo "==== on Linux ===="
logs=$here/firmware-logs; mkdir -p "$logs"
NVRM_GSP_LOG=$logs "$here/cardrun" "$here" "$arg" || { bad=1; say "on Linux: something failed (status $?)"; }
rmdir "$logs" 2>/dev/null || say "the firmware's own logs are in $logs"

guest() {
    [ -d "$here/micros" ] || { say "micros is not in this kit"; return 0; }
    which qemu-system-x86_64 > /dev/null 2>&1 && which python3 > /dev/null 2>&1 || { say "left out: it needs qemu-system-x86_64 and python3"; return 0; }
    accel="-enable-kvm -cpu host"
    [ -w /dev/kvm ] || { [ "$card" = fake ] && accel="-cpu max"; } || { say "left out: there is no /dev/kvm"; return 0; }
    code=
    for f in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/edk2/x64/OVMF_CODE.4m.fd /usr/share/edk2-ovmf/x64/OVMF_CODE.4m.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/qemu/ovmf-x86_64-code.bin; do
        v=$(echo "$f" | sed 's/CODE/VARS/; s/-code/-vars/'); [ -f "$f" ] && [ -f "$v" ] && code=$f vars=$v && break
    done
    [ -n "$code" ] || { say "left out: there is no OVMF (Debian, Ubuntu: apt install ovmf)"; return 0; }
    free=$(($(sed -n 's/^MemAvailable: *\([0-9]*\).*/\1/p' /proc/meminfo) >> 20)); mem=8; [ $free -ge 12 ] || mem=4
    [ $free -ge 6 ] || { say "left out: too little memory is free"; return 0; }
    vmdir=$here/vm.$$; mkdir "$vmdir" && cp "$vars" "$vmdir/vars.fd" || return 1
    set -- "$here/cardrun" "$here/nvgsp" "$here/nvrmtool" "$here/vadd.cubin" "$here/fw"
    [ -z "$cuda" ] || set -- "$@" "$here/cuda"
    [ ! -e "$here/fake" ] || set -- "$@" "$here/fake"
    size=$(($(du -scLm "$@" | tail -1 | cut -f1) * 11 / 10 + 256))
    python3 "$here/micros/mfs.py" image "$vmdir/kit.img" $size --label kit > /dev/null && python3 "$here/micros/mfs.py" put "$vmdir/kit.img" "$@" / > /dev/null || { say "no volume for micros"; return 1; }
    dev=; [ "$card" = fake ] || dev="-device pcie-root-port,id=gpu,chassis=1 -device vfio-pci,host=$card,bus=gpu,rombar=0"
    # shellcheck disable=SC2086
    timeout -k 10 1800 qemu-system-x86_64 $accel -machine q35 -smp 4 -m ${mem}G -no-reboot -net none -vga none -display none -serial stdio \
        -drive if=pflash,format=raw,readonly=on,file="$code" -drive if=pflash,format=raw,file="$vmdir/vars.fd" -drive format=raw,file=fat:rw:"$here/micros/esp" \
        -drive file="$vmdir/kit.img",format=raw,if=none,id=kit -device nvme,serial=kit,drive=kit -device isa-debug-exit,iobase=0xf4,iosize=4 $dev \
        -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536 -fw_cfg name=opt/micros/cmdline,string="vfio init=/kit/cardrun exit " < /dev/null > "$vmdir/out" 2>&1
    s=$?
    tr -d '\r' < "$vmdir/out" | sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g' | sed -n '/^\[ *[0-9.]*\] micros$/,$p' > "$vmdir/log"
    if [ -s "$vmdir/log" ]; then cat "$vmdir/log"; else tail -20 "$vmdir/out"; fi
    [ $s = 1 ] || { say "in micros: something failed (QEMU's status $s; 1 is good)"; return 1; }
}
if [ -n "$vm" ]; then
    echo; echo "==== in a virtual machine, on micros ===="
    guest || bad=1
fi
echo
[ $bad = 0 ] && say "all is well" || say "something failed: see above"
exit $bad
