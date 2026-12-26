#!/usr/bin/env bash
# Starts the phone's whole startup path in an emulator: komodo-init, Denial's
# early userspace and the hand-over to the installed system, from a disk with
# the phone's partition names and sector size. It never talks to a phone.
#
#   startup-test.sh SOURCE_TREE BUSYBOX
#
# SOURCE_TREE is komodo-kernel's synced and built tree; BUSYBOX a static
# arm64 busybox. Needs qemu-system-aarch64, aarch64-linux-gnu-gcc, cpio, lz4,
# mkfs.erofs, mke2fs and depmod.
#
# The emulator is a generic ARM machine. Generic drivers from Google's build
# stand in for the phone's own, which have no hardware to drive there.
set -euo pipefail
tree=$(realpath "${1:?usage: startup-test.sh SOURCE_TREE BUSYBOX}")
busybox=$(realpath "${2:?usage: startup-test.sh SOURCE_TREE BUSYBOX}")
here=$(cd "$(dirname "$0")" && pwd)
startup=$here/../boot/startup
image=$here/../../../image
dist=$tree/out/caimito/dist
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

release=$(strings -n 12 "$dist/Image" | sed -n 's/^Linux version \([^ ]*\) .*/\1/p' | head -n 1)
[ -n "$release" ] || { echo "no kernel release in $dist/Image" >&2; exit 1; }
pack() { (cd "$1" && find . | LC_ALL=C sort | cpio -o -H newc -R 0:0 --quiet) | lz4 -q -l -9 > "$2"; }

# The vendor_kernel_boot ramdisk: our startup script, its list and drivers.
mkdir -p vendor/lib/modules staging
tar xzf "$dist/system_dlkm_staging_archive.tar.gz" -C staging
mv "$(dirname "$(find staging -name modules.dep | head -n 1)")" "vendor/lib/modules/$release"
: > "vendor/lib/modules/$release/modules.options"
(cd "vendor/lib/modules/$release" && find . -name '*.ko' | sed 's|^\./||' | sort -r > modules.load)
depmod -b vendor "$release" 2>/dev/null
"$startup/order-modules" "vendor/lib/modules/$release" > vendor/komodo-modules
install -m 755 "$startup/komodo-init" vendor/komodo-init
pack vendor vendor.lz4

# Denial's init_boot ramdisk, packed by its own builder. SSH is not tested.
mkdir -p vault/image/initramfs-bin
install -m 755 "$busybox" vault/image/initramfs-bin/busybox
printf '#!/bin/sh\nexit 1\n' > vault/image/initramfs-bin/dropbearmulti
PHONEWAVE_VAULT=$work/vault PHONEWAVE_KERNEL=$tree/aosp "$image/init-boot" init_boot.lz4 --ramdisk > /dev/null
# The bootloader passes both, one after the other.
cat vendor.lz4 init_boot.lz4 > initrd

# boot: header, kernel, then the EROFS image on the next page.
mkdir -p "tail/$release/systemd/system"
touch "tail/$release/phone.conf" "tail/$release/systemd/system/komodo-test.service"
mkfs.erofs --quiet tail.erofs tail > /dev/null
lz4 -q -l -9 "$dist/Image" kernel.lz4
python3 "$tree/tools/mkbootimg/mkbootimg.py" --header_version 4 --kernel kernel.lz4 --output boot.img
truncate -s %4096 boot.img
cat tail.erofs >> boot.img
# The other slot holds a boot image without one, as Android's does.
python3 "$tree/tools/mkbootimg/mkbootimg.py" --header_version 4 --kernel kernel.lz4 --output boot_a.img
truncate -s +1M boot_a.img

aarch64-linux-gnu-gcc -static -O1 -Wall -Wextra -o system "$here/system.c"
mkdir -p root/{dev,proc,sys,run,usr/lib/{modules,systemd,phonewave-system}}
touch root/usr/lib/phonewave-system/root
install -m 755 system root/usr/lib/systemd/systemd
mke2fs -q -t ext4 -d root system.img 64M
truncate -s 16M empty.img
head -c 4096 /dev/urandom > devinfo.img

start() {
  "$here/make-disk" disk boot_a=boot_a.img boot_b=boot.img devinfo=devinfo.img "userdata=$1"
  timeout "$2" qemu-system-aarch64 -machine virt,gic-version=3 -cpu max,pauth-impdef=on \
    -smp 2 -m 2048 -nic none -display none -monitor none -serial "file:$work/log" -no-reboot \
    -kernel "$dist/Image" -initrd initrd \
    -device qemu-xhci -drive if=none,id=ufs,format=raw,file=disk \
    -device usb-uas,id=uas \
    -device scsi-hd,bus=uas.0,drive=ufs,logical_block_size=4096,physical_block_size=4096 \
    -append 'console=ttyAMA0 printk.devkmsg=on rdinit=/komodo-init panic=-1' || true
  tr -d '\r' < log | sed 's/^\[ *[0-9.]*\]\[ *[TC][0-9]*\] //' > text
}

ok=0
expect() {
  if grep -qE "$2" text; then echo "PASS $1"; else echo "FAIL $1"; ok=1; fi
}
echo '== a phone with Denial installed'
start system.img 240
grep -E '^(komodo-init|phone-init|startup-test):' text || true
expect 'all drivers loaded' '^komodo-init: drivers: 0 early, [1-9][0-9]* loaded, 0 failed$'
expect 'partitions found' '^komodo-init: storage: 1 disks, 4 partitions$'
expect 'everything but userdata protected' '^komodo-init: write protection: 3 on, 0 failed, /dev/sda hidden$'
expect 'system started and all its checks passed' '^startup-test: end, 0 failed$'
[ $ok = 0 ] || tail -n 40 text >&2

echo '== a phone without a system yet'
start empty.img 90
grep -E '^phone-init:' text || true
expect 'installer stops at its install screen' '^phone-init: rescue: No system installed$'
if grep -qE '^(fastboot:|phone-init: rescue: no fastboot)' text; then
  echo 'FAIL the kernel accepts its fastboot'
  grep -E '^fastboot:' text || true
  ok=1
else
  echo 'PASS the kernel accepts its fastboot'
fi
exit $ok
