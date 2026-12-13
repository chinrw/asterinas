#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
work=$(mktemp -d)
root=$work/initrd
python3 tools/tty-sample/make_probes.py "$work/cases"
mkdir -p "$root"/{proc,sys,dev/pts,bin,tmp,vt,pty}
for kind in vt pty; do
    for f in "$work/cases/device/$kind/"sample_*.c; do
        gcc -Wall -Werror -O2 -static -pthread "$f" -o "$root/$kind/$(basename "$f" .c)"
    done
done
cp tools/tty-sample/run.sh "$root/run.sh"
# Only run the PTY checks natively. All real VT operations stay inside the VM.
(cd "$root"; echo 'ENV native'; KINDS=pty /bin/sh run.sh)
sudo apt-get -qq update
sudo apt-get install -y --no-install-recommends qemu-system-x86 busybox-static cpio
cp /bin/busybox "$root/bin/"
ln -s busybox "$root/bin/sh"
cat > "$root/init" <<'INIT'
#!/bin/sh
export PATH=/bin
/bin/busybox --install -s /bin
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t tmpfs tmpfs /tmp
exec </dev/ttyS0 >/dev/ttyS0 2>&1
echo 'ENV serial'
sh /run.sh
echo 'ENV redirected'
KINDS=vt sh /run.sh > /tmp/out 2>&1
cat /tmp/out
echo 'VM_FINISHED'
poweroff -f
INIT
chmod +x "$root/init"
(cd "$root"; find . -print0 | cpio --null -o -H newc --owner=0:0 | gzip -1 > "$work/t.cpio.gz")
cd "$work"
# Use the packaged Ubuntu kernel, not any runner device.
pkg=$(apt-cache depends linux-image-virtual | awk '/Depends: linux-image-[0-9].*-generic$/ {print $2;exit}')
apt-get download "$pkg"
dpkg-deb -x linux-image-*.deb kernel
sudo timeout 25m qemu-system-x86_64 -accel kvm -cpu host -smp 4 -m 1024 \
    -kernel kernel/boot/vmlinuz-* -initrd "$work/t.cpio.gz" -net none -display none \
    -monitor none -serial stdio -no-reboot -vga std \
    -append 'console=ttyS0 loglevel=3 panic=-1 rdinit=/init' |tee vm.log
grep -a 'VM_FINISHED' vm.log
