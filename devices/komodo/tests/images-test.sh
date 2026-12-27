#!/usr/bin/env bash
# Starts the images build-images wrote, in an emulator and the way the phone's
# bootloader does: kernel from boot, command line from vendor_boot, and the
# ramdisks of vendor_boot, vendor_kernel_boot and init_boot in that order. The
# disk holds the images themselves, partitions that must not change, and a
# small system. It never talks to a phone.
#
#   images-test.sh IMAGES SOURCE_TREE
#
# The memory guard (pKVM) is on, as Google's kernel asks for. The phone's own
# drivers run here without the phone's hardware, so those that need the chip's
# clock table fail: exynos-pd, one of the guard's two drivers, is among them.
# Storage is a USB disk.
set -euo pipefail
images=$(realpath "${1:?usage: images-test.sh IMAGES SOURCE_TREE}")
tree=$(realpath "${2:?usage: images-test.sh IMAGES SOURCE_TREE}")
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
(cd "$images" && sha256sum -c --quiet SHA256SUMS)

for name in boot init_boot vendor_boot vendor_kernel_boot; do
  python3 "$tree/tools/mkbootimg/unpack_bootimg.py" --boot_img "$images/$name.img" --out "$name" > "$name.txt"
done
lz4 -dq boot/kernel Image
python3 - "$images/boot.img" <<'P'
import struct
d = open(__import__('sys').argv[1], 'rb').read()
size = struct.unpack_from('<I', d, 8)[0]
open('tail.erofs', 'wb').write(d[4096 + -(-size // 4096) * 4096:])
P
fsck.erofs --extract=drivers tail.erofs > /dev/null
cat vendor_boot/vendor_ramdisk00 vendor_kernel_boot/vendor_ramdisk00 init_boot/ramdisk > initrd
cmdline=$(sed -n 's/^vendor command line args: //p' vendor_boot.txt)

aarch64-linux-gnu-gcc -static -O1 -Wall -Wextra -o system "$here/system.c"
mkdir -p root/{dev,proc,sys,run,usr/lib/{modules,systemd,phonewave-system}}
touch root/usr/lib/phonewave-system/root
install -m 755 system root/usr/lib/systemd/systemd
mke2fs -q -t ext4 -d root system.img 64M
for name in devinfo efs persist; do head -c 1M /dev/urandom > $name.bin; done
parts=(bootloader_a=persist.bin devinfo=devinfo.bin efs=efs.bin persist=persist.bin
       "boot_a=$images/boot.img" "boot_b=$images/boot.img" "init_boot_b=$images/init_boot.img")
"$here/make-disk" disk "${parts[@]}" userdata=system.img
cp disk before

timeout 300 qemu-system-aarch64 -machine virt,gic-version=3,virtualization=on -cpu max,pauth-impdef=on \
  -smp 2 -m 3072 -nic none -display none -monitor none -serial "file:$work/log" -no-reboot \
  -kernel Image -initrd initrd -device qemu-xhci -device usb-uas,id=uas \
  -drive if=none,id=ufs,format=raw,file=disk \
  -device scsi-hd,bus=uas.0,drive=ufs,logical_block_size=4096,physical_block_size=4096 \
  -append "${cmdline/earlycon=exynos4210,0x10870000 console=ttySAC0,115200/console=ttyAMA0} panic=-1 kvm-arm.protected_modules=pkvm_s2mpu-v9,exynos-pd" || true
tr -d '\r' < log | sed 's/^\[ *[0-9.]*\]\[ *[TC][0-9]*\] //' > text
grep -E '^(komodo-init|phone-init|startup-test):' text | grep -v 'FAILED' || true

ok=0
expect() {
  if grep -qE "$2" text; then echo "PASS $1"; else echo "FAIL $1"; ok=1; fi
}
# The GPU's driver is for this kernel, is found by the hardware's name, and its
# firmware is where it looks.
gpu=$(find drivers -name panthor.ko)
base=$(dirname "$gpu")
if [ -n "$gpu" ] && [ "$(modinfo -F vermagic "$gpu" | cut -d' ' -f1)" = "$(basename "$base")" ] &&
   grep -q 'Carm,malit6xx panthor$' "$base/modules.alias" &&
   ! grep -q 'mali_kbase' "$base/modules.dep" &&
   [ "$(head -c 4 "$base/firmware/arm/mali/arch11.8/mali_csffw.bin" | od -An -tx1 | tr -d ' ')" = 6e3af1c3 ]; then
  echo 'PASS the GPU has its driver and firmware'
else
  echo 'FAIL the GPU has its driver and firmware'
  ok=1
fi
check() { if "${@:2}"; then echo "PASS $1"; else echo "FAIL $1"; ok=1; fi; }
# Wi-Fi's driver looks for files by the version of the chip it finds.
wifi_files() {
  local version
  [ -f "$base/bcmdhd4390.ko" ] || return 1
  for version in a0 b0 b1; do
    for name in fw_bcmdhd.bin bcmdhd.cal bcmdhd_clm.blob bcmdhd_txcap.blob; do
      [ -s "$base/firmware/${name}_4390_$version" ] || { echo "     no ${name}_4390_$version"; return 1; }
    done
  done
}
check 'Wi-Fi has its driver and firmware' wifi_files
bluetooth_files() {
  [ -s "$base/firmware/brcm/BCM_200.hcd" ] && [ -x "$base/libexec/komodo-bluetooth" ] &&
    grep -q ' nitrous$' "$base/modules.alias" && grep -q 'tty-ldisc-15 hci_uart$' "$base/modules.alias"
}
check 'Bluetooth has its drivers, firmware and program' bluetooth_files
sound_files() {
  local name
  for name in aoc.bin cs35l41-dsp1-spk-prot.wmfw cs35l41-dsp1-spk-prot.bin R-cs35l41-dsp1-spk-prot.bin; do
    [ -s "$base/firmware/$name" ] || { echo "     no $name"; return 1; }
  done
  # The driver that keeps the speakers off without their protection.
  grep -aq 'no speaker protection: the amplifier stays off' "$base/snd-soc-cs35l41.ko" &&
    [ -f "$base/aoc_alsa_dev.ko" ] && [ -x "$base/libexec/komodo-sound" ] &&
    [ -f "$base/ucm2/conf.d/aoc-snd-card/aoc-snd-card.conf" ] && bash -n "$base/cs35l41-protection.conf"
}
check 'sound has its drivers, firmware and settings, and the speakers their lock' sound_files
# A setting whose name no driver knows would stop a call's sound from starting.
sound_names() {
  local file
  for file in HANDSET HANDSFREE; do
    [ "$(head -c 6 "$base/firmware/google/komodo-aoc/$file.dat")" = FV_SAM ] || { echo "     no tuning $file.dat"; return 1; }
  done
  python3 - "$base" <<'P'
import re, sys
from pathlib import Path
base = Path(sys.argv[1])
known = {s.decode() for k in [*base.rglob('aoc_alsa*.ko'), *base.rglob('snd-soc-*.ko')]
         for s in re.findall(rb'[ -~]{2,}', k.read_bytes())}
missing, count = set(), 0
for conf in (base / 'ucm2/komodo').glob('*.conf'):
    for name, value in re.findall(r'"name=\'([^\']+)\' ?([^"]*)"', conf.read_text()):
        count += 1
        name = name.removeprefix('R ')
        # Some names are put together from those of a part and its switch.
        words = name.split(' ')
        halves = any({' '.join(words[:n]), ' '.join(words[n:])} <= known for n in range(1, len(words)))
        if name not in known and not halves:
            missing.add(name)
        if not re.fullmatch(r'[-\d,]*', value) and value not in known:
            missing.add(f'{value}, for {name}')
for m in sorted(missing):
    print(f'     no driver knows {m}')
sys.exit(bool(missing) or count < 60)
P
}
check 'the drivers know every setting of the sound, and calls have their tuning' sound_names
modem_files() {
  local version
  version=$(basename "$base")
  [ -f "$base/google-modem-wwan.ko" ] && [ -f "$base/wwan.ko" ] && [ -x "$base/libexec/komodo-modem" ] &&
    [ -x "$base/libexec/modem-setup" ] && [ -s "$base/modem/carrierconfig/cfg.db" ] &&
    grep -qx "images=/usr/lib/modules/$version/modem" "$base/rfsd.conf" &&
    grep -q "\"/usr/lib/modules/$version/modem/carrierconfig/cfg.db\"" "$base/dmail/device.toml" &&
    # The modem's program and its calibration stay on the phone.
    ! find "$base" -name 'modem.bin*' -o -name 'nv_*' -o -name 'RF_CFG*' | grep .
}
check 'the modem has its drivers, programs and network settings' modem_files
# The services: systemd reads them, and what they name is there.
services() {
  local wants name file missing=0
  mkdir -p unit-root/usr/{bin,lib/systemd,lib/modules}
  cp -a "$base/systemd/system" unit-root/usr/lib/systemd/system
  cp -a "$base" "unit-root/usr/lib/modules/$(uname -r)"
  printf '#!/bin/sh\n' > unit-root/usr/bin/modprobe
  chmod +x unit-root/usr/bin/modprobe
  for wants in "$base"/systemd/system/*.wants/*; do
    name=${wants##*/}
    [ -L "$wants" ] && [ -e "$wants" ] || { echo "     $name is no link to a service"; missing=1; }
    case $name in
      komodo-driver@*) file=${name#*@}; [ -f "$base/${file%.service}.ko" ] || { echo "     no driver for $name"; missing=1; } ;;
    esac
    ! systemd-analyze verify --man=no --root=unit-root "$name" 2>&1 | grep -F komodo- || missing=1
  done
  # dmail starts this one.
  ! systemd-analyze verify --man=no --root=unit-root komodo-modem.service 2>&1 | grep -E 'komodo-|run-modem' || missing=1
  return $missing
}
check 'systemd can start touch, Wi-Fi, Bluetooth, sound and the modem' services
if [ -e "$base/synaptics.img" ] || find "$base/firmware" -name 'synaptics*' | grep -q .; then
  echo 'FAIL no firmware for the touch chip is in the images'
  ok=1
else
  echo 'PASS no firmware for the touch chip is in the images'
fi
expect 'komodo-init ran from the images' '^komodo-init: started on '
expect 'the memory guard is on' '^komodo-init: guard: .*Protected .* mode initialized successfully$'
if grep -qE 'Failed to load pkvm module pkvm_s2mpu|Failed to load s2mpu el2|FAILED (pkvm-s2mpu-v9|samsung_iommu_v9)' text; then
  echo 'FAIL its driver came in time, and the screen can use it'
  ok=1
else
  expect 'its driver came in time, and the screen can use it' '^komodo-init: drivers: [1-9][0-9]* early'
fi
expect 'write protection is complete' '^komodo-init: write protection: [1-9][0-9]* on, 0 failed, /dev/sda hidden$'
expect 'system started and all its checks passed' '^startup-test: end, 0 failed$'
# All partitions before userdata, the first one the test system may change.
start=$(python3 - "$@" <<'P'
import struct
d = open('disk', 'rb').read(6 * 4096)
for i in range(128):
    e = d[2 * 4096 + i * 128:][:128]
    if e[56:].decode('utf-16-le').strip('\0') == 'userdata':
        print(struct.unpack_from('<Q', e, 32)[0] * 4096)
P
)
if cmp -s -n "$start" before disk; then
  echo 'PASS not one byte before userdata changed'
else
  echo 'FAIL a protected partition changed'
  ok=1
fi
if grep -qE 'Kernel panic|Internal error|Unable to handle' text; then
  grep -E 'Kernel panic|Internal error|Unable to handle' text | head
  echo 'FAIL the kernel crashed'
  ok=1
fi
[ $ok = 0 ] || tail -n 40 text >&2
exit $ok
