#!/usr/bin/env bash
# Runs the phone's sleep-test program on the real kernel in an emulator, which
# has a clock that can wake it. The phone's own drivers are not there, and only
# they decide whether it works on the phone. It never talks to a phone.
#
#   sleep-test.sh SOURCE_TREE TOOLS
#
# SOURCE_TREE is komodo-kernel's synced and built tree. TOOLS is made by
# komodo-kernel's tests/get-tools.sh. Needs qemu-system-aarch64, cpio and lz4.
set -euo pipefail
usage='usage: sleep-test.sh SOURCE_TREE TOOLS'
dist=$(cd "${1:?$usage}/out/caimito/dist" && pwd)
tools=$(cd "${2:?$usage}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cp -a "$tools" "$work/root"
mkdir -p "$work"/root/{dev,proc,sys,run,tmp,var/log}
install -m 755 "$here/../boot/tail/libexec/sleep-test" "$work/root/sleep-test"
cat > "$work/root/init" <<'I'
#!/bin/bash
export PATH=/usr/sbin:/usr/bin
mount -t proc p /proc; mount -t sysfs s /sys; mount -t devtmpfs d /dev
exec 2>&1
echo 'SLEEP-TEST start'
failed=0
result() { if "${@:2}"; then echo "PASS $1"; else echo "FAIL $1"; failed=$((failed + 1)); sed 's/^/     /' /said; fi; }
log=/var/log/komodo-sleep-test

/sleep-test > /said 2>&1
result 'all rehearsals and 20 seconds of sleep work' [ $? = 0 ]
result 'every step was written down first' [ "$(grep -c '^trying' $log)" = 4 ]
result 'and the kernel counted them' [ "$(cat /sys/power/suspend_stats/success)" -ge 1 ]
result 'nothing is left in rehearsal' grep -q '\[none\]' /sys/power/pm_test
grep -E '^(It slept|rehearsal)' /said | sed 's/^/     /'

echo 'trying devices' >> $log
/sleep-test > /said 2>&1
result 'after a freeze it names the step and does not go on' grep -q 'did not come back from this step: devices' /said
result 'without another try' [ "$(tail -n 1 $log)" = 'trying devices' ]

rm $log
/usr/bin/mount --bind /dev/null /sys/power/state
/sleep-test > /said 2>&1
result 'a sleep that did not happen is not called one' grep -q 'instead of 20' /said
umount /sys/power/state
for c in /sys/class/rtc/rtc*; do mount -t tmpfs t "$(readlink -f "$c")"; done
/sleep-test > /said 2>&1
result 'without a clock to wake it, it does not start' grep -q 'No clock can wake' /said
echo "SLEEP-TEST end: $failed failed"
echo o > /proc/sysrq-trigger
sleep 60
I
chmod +x "$work/root/init"
(cd "$work/root" && find . | cpio -o -H newc --quiet | lz4 -q -l) > "$work/initramfs"
timeout 400 qemu-system-aarch64 -machine virt,gic-version=3 -cpu max,pauth-impdef=on -smp 2 -m 2048 \
  -nic none -display none -monitor none -serial "file:$work/log" -no-reboot \
  -kernel "$dist/Image" -initrd "$work/initramfs" -append 'console=ttyAMA0 panic=-1 rdinit=/init' || true
tr -d '\r' < "$work/log" > "$work/text"
[ -z "${KEEP_LOG:-}" ] || cp "$work/text" "$KEEP_LOG"
grep -aE '^(PASS|FAIL|SLEEP-TEST|     )' "$work/text" || { tail -n 30 "$work/text"; exit 1; }
if grep -aE 'BUG:|WARNING:|Oops|Unable to handle' "$work/text"; then exit 1; fi
grep -aq 'SLEEP-TEST end: 0 failed' "$work/text"
