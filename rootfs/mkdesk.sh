#!/bin/sh
# rootfs/mkdesk.sh MCC DIR: build mdesk, the desktop for the Linux guest (rootfs/desk/), against mcc's Linux C library;
# it lands in DIR/linux/mdesk, a static arm64 Linux program.
set -e
MCC=$1; D=$2
$MCC --target=aarch64-linux-gnu ${FPFLAGS--ffast-math} -o $D/linux/mdesk rootfs/desk/desk.c   # (FPFLAGS: see libc/mklxlibc.sh)
