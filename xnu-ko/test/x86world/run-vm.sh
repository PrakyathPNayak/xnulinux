#!/bin/bash
# SPDX-License-Identifier: APSL-2.0
# Build the world-switch test against the host's kernel and run it in a throwaway QEMU/KVM guest of that same kernel, so
# a bug in the switch costs nothing. Needs qemu-system-x86_64, busybox-static, gdisk and hfsprogs, and sudo (for /dev/kvm
# and the kernel image, both root-only on Ubuntu, and to put the init on the test disk's HFS+ volume through a loop
# device on a temp file). Usage: bash run-vm.sh [workdir] [x86_64-kernel]   (workdir default: a fresh directory
# under $TMPDIR). The kernel is a kernel collection (kc-x86.bin, scripts/x86-kc-build.sh), which XNU boots through
# kernel_bootstrap_thread and bsd_init, to the mounted root (a GUID-partitioned HFS+ disk the script makes, XnuDisk's, the
# root XNU takes by rd=disk0s1), and from there into Ring 3: the disk's /sbin/launchd is a static x86_64 Mach-O (mini-init.py,
# there is no Darwin userland for x86 yet) that opens /dev/console, writes one line through XNU's write(2) and exits 0, so
# XNU panics "initproc failed to start" and the run ends. A lone kernel.development stops where XNU first wants the
# corecrypto kext; the image's Mach-O file type (MH_FILESET or not) says which end is checked. With either
# (docs/x86_64-port.md) the guest also loads the real
# xnu.ko, maps the kernel at its link address in the top window (mode=3), has XNU's own strlen and crc32 run there, and
# runs its x86 LINUX64 entry through the world switch: XNU's per-CPU accessors read the boot CPU's data found by CPU number
# (not %gs), then the end of the run (the abort exit).
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$D/../../.." && pwd)
W=${1:-$(mktemp -d)}
XK=${2:-}
K=$(uname -r)
B=/lib/modules/$K/build
# guest size and the module arguments: for a run whose DRAM comes from above 4 GiB, GUEST_MB=6144 KARGS=mem=3072M
# FKI_ARGS="carve_base=0x100000000 carve_mb=2048" XNU_RAM_MB=1024
GUEST_MB=${GUEST_MB:-2048}
KARGS=${KARGS:-}
FKI_ARGS=${FKI_ARGS:-}
XNU_RAM_MB=${XNU_RAM_MB:-64}
# DISK: a system disk of your own (a GPT image with an HFS+ partition, e.g. scripts/mk-puredarwin-disk.sh's) instead of
# the 48 MiB one the script makes with its stub init. What the run then does in Ring 3 is whatever that disk's /sbin/launchd
# does; the stub's checks below do not apply to it.
DISK=${DISK:-}
# A real system never returns from insmod, so a run with DISK is stopped by the timeout and judged by what it did --
# RUN_SECONDS bounds it.
RUN_SECONDS=${RUN_SECONDS:-180}
# fki.ko and the test, built in a scratch copy where the headers sit at the same relative places as in the repository:
# nothing is built in place, so a signed fki.ko or xnu.ko in the tree is never replaced
S=$W/src
rm -rf "$S"; mkdir -p "$S/xnu-ko/test/x86world" "$S/fki-ko"
git -C "$R" ls-files -z --cached --others --exclude-standard fki-ko | grep -zv '/test/' | (cd "$R" && xargs -0 cp --parents -t "$S")
make -C "$B" M="$S/fki-ko" modules >/dev/null
cp "$R/xnu-ko/world.h" "$S/xnu-ko/"
cp "$D/main.c" "$D/Makefile" "$R/xnu-ko/world_x86_64.S" "$S/xnu-ko/test/x86world/"
make -C "$B" M="$S/xnu-ko/test/x86world" KBUILD_EXTRA_SYMBOLS="$S/fki-ko/Module.symvers" modules >/dev/null
if [ -n "$XK" ]; then
	mkdir -p "$S/xnu-patches"
	git -C "$R" ls-files -z --cached --others --exclude-standard xnu-ko xnu-patches/include | grep -zv -E '/test/|\.ko$|\.o$' | (cd "$R" && xargs -0 cp --parents -t "$S")
	make -C "$B" M="$S/xnu-ko" KBUILD_EXTRA_SYMBOLS="$S/fki-ko/Module.symvers" modules >/dev/null
fi
# initramfs: busybox, the two modules, an init that loads them and powers off
I=$W/initramfs
rm -rf "$I"; mkdir -p "$I"/{bin,dev,proc,sys,mod,lib/firmware}
cp "$(command -v busybox)" "$I/bin/busybox"
for c in sh mount insmod rmmod dmesg poweroff sleep; do ln -s busybox "$I/bin/$c"; done
cp "$S/fki-ko/fki.ko" "$S/xnu-ko/test/x86world/x86world.ko" "$I/mod/"
COLLECTION=0; [ -z "$XK" ] || [ "$(od -An -tu4 -j12 -N4 "$XK" | tr -d ' ')" != 12 ] || COLLECTION=1
if [ -n "$XK" ]; then
	cp "$S/xnu-ko/xnu.ko" "$I/mod/"
	cp "$XK" "$I/lib/firmware/xnu86.macho"
fi
if [ $COLLECTION = 1 ] && [ -n "$DISK" ]; then
	cp "$DISK" "$I/disk.img"
elif [ $COLLECTION = 1 ]; then
	# the system disk, in user space only (nothing is mounted or attached on the host): a GUID partition table over one
	# HFS+ partition, the file system made as a file of its own and copied into the partition's place. It lives in the
	# guest's RAM and is XnuDisk's disk (xnu.ko's disk=), the root XNU is told to mount.
	rm -f "$W/hfs.img" "$W/disk.img"
	truncate -s 48M "$W/hfs.img"; mkfs.hfsplus -v xnulinux "$W/hfs.img" >/dev/null
	# /sbin/launchd: a static x86_64 Mach-O that writes a line and exits (no Darwin userland for x86 yet). Written into
	# the volume through a loop device on this temp file, as scripts/mk-puredarwin-disk.sh writes its root: nothing of
	# the host's is attached or mounted.
	python3 "$D/mini-init.py" "$W/launchd"
	M=$(mktemp -d)
	${SUDO:-sudo} modprobe hfsplus
	L=$(${SUDO:-sudo} losetup --show -f "$W/hfs.img")
	${SUDO:-sudo} mount -t hfsplus -o rw "$L" "$M"
	# /dev must exist before bsd_init mounts devfs on it (devfs_kernel_mount looks the mount point up in the root);
	# /cores is where a coredump goes
	${SUDO:-sudo} mkdir -p "$M/sbin" "$M/dev" "$M/cores" "$M/tmp"
	${SUDO:-sudo} cp "$W/launchd" "$M/sbin/launchd"
	${SUDO:-sudo} chmod 755 "$M/sbin/launchd"
	sync; ${SUDO:-sudo} umount "$M"; ${SUDO:-sudo} losetup -d "$L"; rmdir "$M"
	truncate -s 50M "$W/disk.img"
	sgdisk -o -n 1:2048:0 -t 1:AF00 -c 1:xnulinux "$W/disk.img" >/dev/null
	dd if="$W/hfs.img" of="$W/disk.img" bs=512 seek=2048 conv=notrunc status=none
	cp "$W/disk.img" "$I/disk.img"
fi
# the root XNU is told to mount: the disk's one partition (BSD name disk0s1) for a collection, a memory disk that is not
# there for a lone kernel
XNU_ARGS=boot_args=rd=md0; [ $COLLECTION = 0 ] || XNU_ARGS="disk=/disk.img boot_args=${ROOT_ARG:-rd=disk0s1}"
cat > "$I/init" <<INIT
#!/bin/sh
mount -t proc none /proc; mount -t sysfs none /sys; mount -t devtmpfs none /dev
echo "== guest: \$(uname -r) =="
insmod /mod/fki.ko $FKI_ARGS && insmod /mod/x86world.ko
dmesg | grep -E 'x86world|fki:'
$([ -n "$XK" ] && echo 'insmod /mod/xnu.ko image=xnu86.macho mode=3 ram_mb='"$XNU_RAM_MB"' '"$XNU_ARGS"'; echo "xnu insmod rc=$?"
dmesg | grep -E "fki:|Darwin Kernel|linux64:"
rmmod xnu; echo "xnu rmmod rc=$?"')
echo "== guest done =="
poweroff -f
INIT
chmod +x "$I/init"
(cd "$I" && find . | cpio -o -H newc --quiet | gzip) > "$W/initramfs.gz"
${SUDO:-sudo} cp "/boot/vmlinuz-$K" "$W/vmlinuz" && ${SUDO:-sudo} chmod a+r "$W/vmlinuz"
# stdin from /dev/null: the guest needs no input, and with -nographic on a terminal QEMU puts that terminal in raw
# mode, a write job control answers with SIGTTOU when the run is not its foreground job -- the guest then sits stopped
# without writing a line. Off the terminal, the serial log is all there is, which is all the run reads.
if ! ${SUDO:-sudo} timeout "$RUN_SECONDS" qemu-system-x86_64 -enable-kvm -cpu host -smp 2 -m "$GUEST_MB" -nographic -no-reboot \
	-kernel "$W/vmlinuz" -initrd "$W/initramfs.gz" -append "console=ttyS0 panic=-1 loglevel=7 $KARGS" \
	</dev/null | tee "$W/guest.log"; then
	# with DISK the timeout is how the run ends: the hosted system does not return from insmod
	[ -n "$DISK" ] || exit 1
fi
grep -q 'x86world: all ok' "$W/guest.log"
if [ -n "$DISK" ]; then
	# a system disk of its own: the kernel reaches its own userland, and that userland starts
	grep -q 'hfs: mounted .* on device' "$W/guest.log" && grep -q 'XNU enters user space (Ring 3)' "$W/guest.log" && \
		grep -q 'com.apple.launchd.*has started up' "$W/guest.log" && ! grep -q 'XNU panic' "$W/guest.log"
elif [ -n "$XK" ]; then { grep -q 'xnu insmod rc=0' "$W/guest.log" && grep -q 'XNU code ran inside Linux' "$W/guest.log" && grep -q 'linux64: XNU x86_64 entered by xnu.ko' "$W/guest.log" && grep -q 'per-CPU data without %gs: cpu number 0x0000000000000000' "$W/guest.log" && grep -q 'cpu_this is this CPU.s data 0x0000000000000001' "$W/guest.log" && grep -q 'preemption level, disabled 0x0000000000000001' "$W/guest.log" && grep -q 'preemption level, enabled again 0x0000000000000000' "$W/guest.log" && grep -q 'current_thread() after setting it 0x0000000001234000' "$W/guest.log" && grep -q 'device tree accepted: /chosen found (kSuccess = 1) 0x0000000000000001' "$W/guest.log" && grep -q "kprintf: XNU's own, 42 ok 0x1122334455667788" "$W/guest.log" && grep -q "cpu_data_alloc(TRUE) returned the boot CPU's data 0x0000000000000001" "$W/guest.log" && grep -q 'mach_absolute_time counts up (1 = yes) 0x0000000000000001' "$W/guest.log" && grep -q 'kernel_startup_bootstrap returned' "$W/guest.log" && grep -q 'XNU PDPT entries installed 0x0000000000000005' "$W/guest.log" && grep -q "the same word, through the physical map 0x0123456789abcdef" "$W/guest.log" && grep -q 'written through the physical map, read through the wi.* 0xfedcba9876543210' "$W/guest.log" && grep -q 'Kernel virtual space from 0xffffff8000000000 to 0xffffffbffffff000' "$W/guest.log" && grep -q 'linux64: i386_vm_init returned' "$W/guest.log" && grep -q 'kprintf initialized: PE_kputc is' "$W/guest.log" && grep -q 'xnu\] version = Darwin Kernel Version' "$W/guest.log"  && grep -q 'linux64: processor_bootstrap returned' "$W/guest.log" && grep -q 'Scheduler: Default of dualq' "$W/guest.log" && grep -q 'IPC_PTHREAD_PRIORITY subsystem is initialized' "$W/guest.log" && grep -q 'Reallocated master cpu data' "$W/guest.log" && grep -q 'xnu\] CPU identification:' "$W/guest.log" && grep -q 'xnu\] fpu_state: AVX' "$W/guest.log" && grep -q 'xnu\] Kernel boot args:' "$W/guest.log" && if [ "$(od -An -tu4 -j12 -N4 "$XK" | tr -d ' ')" = 12 ]; then grep -q "kernel collection's chained fixups applied" "$W/guest.log" && grep -q "corecrypto: xnulinux's (Mbed TLS), self tests passed" "$W/guest.log" && grep -q 'ulock_initialize>thread_max' "$W/guest.log" && { [ -n "$DISK" ] || grep -q 'XnuDisk: 102400 blocks of 512 bytes' "$W/guest.log"; } && grep -q 'IOMediaBSDClient: media=.* -> disk0s1' "$W/guest.log" && grep -q 'BSD root: disk0s1' "$W/guest.log" && 		grep -q 'hfs: mounted .* on device' "$W/guest.log" && grep -q 'XNU enters user space (Ring 3)' "$W/guest.log" && { [ -n "$DISK" ] || { grep -q 'linux64: ring 3 ran /sbin/launchd and made a system call' "$W/guest.log" && grep -q 'initproc failed to start' "$W/guest.log"; }; } && ! grep -q 'Spurious APIC interrupt' "$W/guest.log"; else grep -q 'a kernel of its own (MH_EXECUTE)' "$W/guest.log" && grep -q 'no crypto provider by EARLY_BOOT' "$W/guest.log"; fi && grep -q 'run ended by stage hook, r = 0x0000000000000001' "$W/guest.log" && grep -q 'xnu rmmod rc=0' "$W/guest.log"; }; fi
