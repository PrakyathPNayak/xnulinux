#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The x86_64 kernel collection: the kernel scripts/x86-xnu-build.sh built and the kexts XNU needs to get through
# kernel_bootstrap_thread and bsd_init, built from source for x86_64. Those are xnulinux's corecrypto (kexts/free/corecrypto:
# Mbed TLS; XNU wants a crypto provider by EARLY_BOOT) and XnuDisk, PureDarwin's pthread, and the root device's stack as
# scripts/free-kc/build.sh builds it for arm64: IOStorageFamily (with its partition schemes), HFSEncodings and hfs.
# scripts/kclink/kclink_x86.py links them into one MH_FILESET. Sources are fetched at pinned revisions into the work
# directory; nothing them is kept here.
#
#   bash scripts/x86-kc-build.sh [workdir]        (the x86-xnu-build.sh work directory, default $HOME/xnu-x86)
#
# Writes <workdir>/out/kc-x86.bin, which xnu.ko loads as it does a lone kernel (image=, mode=3).
set -euo pipefail
POC=$(cd "$(dirname "$0")/.." && pwd)
X=${1:-$HOME/xnu-x86}; X=$(cd "$X" && pwd)
KERNEL=$X/out/obj/DEVELOPMENT_X86_64/kernel.development
SDK=$X/dvm/toolchains/sdks/MacOSX26.1.sdk
for f in "$KERNEL" "$X/out/dst/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders" "$SDK/usr/include/TargetConditionals.h"; do
	[ -e "$f" ] || { echo "x86-kc-build: no $f: run scripts/x86-xnu-build.sh $X first" >&2; exit 1; }
done
# kcc.py compiles each kext source with the recipe of a kernel source next to it (the x86 object tree's compile records),
# against this kernel's headers; TargetConditionals.h, which the networking and filesystem headers want, is the SDK's
export FREE_KC_WORK=${FREE_KC_WORK:-$X/kc} DVM=$X/dvm NETINC=${NETINC:-$X/kc/netinc} KCC_TREE=$X/out/obj/DEVELOPMENT_X86_64 \
	KCC_XNU=$X/xnu KERNEL_FRAMEWORK=$X/out/dst/System/Library/Frameworks/Kernel.framework/Versions/A
. "$POC/scripts/free-kc/lib.sh"	# W, S, O, fetch (and its kcc --macos, which a macOS-target x86 build does not need)
kcc() { python3 "$POC/scripts/free-kc/kcc.py" "$@"; }
mkdir -p "$NETINC"; cp "$SDK/usr/include/TargetConditionals.h" "$NETINC/"
PD_URL=https://github.com/AFK-surf/PureDarwin PD_REV=b3b4b2812fdd1c5c251dc3089b5a1a9e00d29970
MBEDTLS_URL=https://github.com/Mbed-TLS/mbedtls MBEDTLS_REV=$(sed -n 's/^MBEDTLS_REV=//p' "$POC/kexts/free/corecrypto/mbedtls.rev")
E=src/Kernel/Extensions
# a checkout that predates the root device's or AMFI's kexts is fetched again (sparse: its paths are the ones below)
[ -d "$S/pd/$E/IOStorageFamily" ] && [ -d "$S/pd/$E/amfi" ] || rm -rf "$S/pd"
fetch "$PD_URL" "$PD_REV" "$S/pd" /$E/pthread/ /$E/IOStorageFamily/ /$E/HFSEncodings/ /$E/hfs/ /$E/amfi/ \
	/src/Kernel/xnu/EXTERNAL_HEADERS/ /src/Libraries/libSystem/pthread/include/ /src/Libraries/libSystem/pthread/private/
fetch "$MBEDTLS_URL" "$MBEDTLS_REV" "$S/mbedtls" /include/ /library/
E=$S/pd/src/Kernel/Extensions
F=$POC/kexts/free

# corecrypto, against xnulinux's corecrypto headers (the same ABI as the x86 kernel's: scripts/corecrypto-abi-check.sh)
C=$F/corecrypto
MBED=(); for f in $(sed -n 's/^MBEDTLS_SOURCES=//p' "$C/mbedtls.rev"); do MBED+=("$S/mbedtls/library/$f"); done
( cd "$C" && kcc "$O/corecrypto" -I "$C" -I "$POC/xnu-patches/corecrypto/include" \
	-I "$S/mbedtls/include" -I "$S/mbedtls/library" --after "$C/compat" -D 'MBEDTLS_CONFIG_FILE="mbedtls_config_xnulinux.h"' \
	cc_kext.c cc_digest.c cc_aes.c cc_des.c cc_chachapoly.c cc_rsa.c cc_platform.c cc_selftest.c "${MBED[@]}" )
# PureDarwin's AMFI stub, as scripts/free-kc/build.sh builds it: XNU calls through `amfi` (IOCurrentTaskHasEntitlement,
# the vnode and trust-cache hooks) as soon as user space starts, and nothing else provides it. Its CoreEntitlements and
# TrustCache headers come after this kernel's own.
mkdir -p "$W/ce-inc"; ln -sfn "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/CoreEntitlements" "$W/ce-inc/CoreEntitlements"
( cd "$E/amfi" && kcc "$O/amfi" --kext-view -I "$F/compat/include" -I "$W/ce-inc" \
	--after "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS" -D XNU_KERNEL_PRIVATE -D MACH_KERNEL_PRIVATE -D PRIVATE=1 \
	--cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration amfi_kext_main.c amfi_entitlements.cpp )
# pthread, as scripts/free-kc/build.sh builds it, with the compat object it links
( cd "$E/pthread" && kcc "$O/pthread" --kext-view -I "$E/pthread/compat" -I "$E/pthread" \
	-I "$S/pd/src/Libraries/libSystem/pthread/include" -I "$S/pd/src/Libraries/libSystem/pthread/private" \
	-D __PTHREAD_EXPOSE_INTERNALS__ -D PRIVATE=1 -D XNU_KERNEL_PRIVATE -D MACH_KERNEL_PRIVATE -D PD_FORCE_LOCAL_STDATOMIC \
	--cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration --cflag=-Wno-incompatible-library-redeclaration \
	"--cflag=-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/stdatomic.h" \
	"--cflag=-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/pd_pthread_sched.h" kern_init.c kern_support.c kern_synch.c )
# IOStorageFamily (with the OSMalloc KPI this kernel no longer implements, kexts/free/compat/osmalloc.c), HFSEncodings and
# hfs, exactly as scripts/free-kc/build.sh builds them (its hfs kext-config.h comments say why). OSMalloc.h is the installed
# one: the source tree's keeps its XNU_KERNEL_PRIVATE _OSMallocTag_, which clashes with the public tag the family declares.
( cd "$E/IOStorageFamily" && kcc "$O/IOStorageFamily" -I "$E/IOStorageFamily/include" --after "$NETINC" \
	"--cflag=-include$KF/Headers/libkern/OSMalloc.h" "--cflag=-include$F/compat/devfs-ready.h" *.cpp )
( cd "$E/HFSEncodings" && kcc "$O/HFSEncodings" -I "$E/HFSEncodings" -I "$E/hfs/core" --after "$NETINC" *.c *.cpp )
sed -e '/^extern int tsleep(void \*chan/d; /^extern int proc_is_forcing_hfs_case_sensitivity/d' \
	-e 's|^#if (TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR) // iOS (real hardware)|#if 0 // xnulinux: macOS settings|' \
	"$E/hfs/core/kext-config.h" > "$W/hfs-kext-config.h"
( cd "$E/hfs" && kcc "$O/hfs" --kext-view --drop-def CONFIG_PROTECT -I "$E/hfs/shim" -I "$E/hfs/core" -I "$E/hfs/hfs_encodings" \
	-I "$E/IOStorageFamily/include" -I "$NETINC" "--cflag=-include$W/hfs-kext-config.h" core/*.c core/*.cpp )
# XnuDisk, the hosted system's block disk over IOResources (its linux64_disk_* calls are the x86 kernel's own), against
# the collection's IOStorageFamily headers: its vtable is that family's
( cd "$POC/kexts/XnuDisk" && kcc "$O/XnuDisk" -I "$E/IOStorageFamily/include" --after "$NETINC" XnuDisk.cpp )
# the compat objects these link (genspec.py names them)
for c in kmod-start osmalloc loadtag kalloc-type; do ( cd "$F/compat" && kcc "$O/compat/$c" --kext-view $c.c ); done

python3 "$POC/scripts/free-kc/genspec.py" "$S" "$O" "$O/specs" corecrypto amfi pthread IOStorageFamily HFSEncodings hfs
python3 - "$POC/kexts/XnuDisk/XnuDisk.json" "$O/XnuDisk/objects.json" "$O/specs/XnuDisk.json" <<'PY'
import json, sys
spec = json.load(open(sys.argv[1]))
spec['objects'] = sys.argv[2]
json.dump(spec, open(sys.argv[3], 'w'), indent=1)
PY
python3 "$POC/scripts/kclink/kclink_x86.py" "$KERNEL" "$X/xnu" "$X/out/kc-x86.bin" \
	--native "$O/specs/corecrypto.json" "$O/specs/amfi.json" "$O/specs/pthread.json" "$O/specs/IOStorageFamily.json" \
	"$O/specs/HFSEncodings.json" "$O/specs/hfs.json" "$O/specs/XnuDisk.json"
