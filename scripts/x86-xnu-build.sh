#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build an x86_64 XNU kernel (xnu-12377.121.6, kernel.development) on an x86_64 Linux host, with host LLVM 21 and the
# DroidVM cross-tools, and apply xnu-patches/x86_64 to it. Nothing of Apple's or DroidVM's is kept in this repository:
# the XNU source, the toolchain, the macOS 26.1 SDK and the Kernel Debug Kit's headers (third-party mirrors, pinned by
# DroidVM's configs/env.lock.json) are fetched into the work directory, and DroidVM's Linux-host makefile hunks for XNU
# are extracted from its patch series there. docs/x86_64-port.md says what each step is for.
#
#   bash scripts/x86-xnu-build.sh [workdir]        (default: $HOME/xnu-x86; needs about 8 GB and 12 cores' worth of patience)
#
# Needs: build-essential autoconf automake libtool pkg-config git python3 python3-mako python3-yaml python3-packaging
# meson ninja-build cmake bison flex m4 unifdef tcsh pax libbsd-dev libmd-dev uuid-dev libssl-dev zlib1g-dev cpio xz-utils
# zstd ccache llvm-21 clang-21 lld-21 7zip. The kernel is <workdir>/out/obj/DEVELOPMENT_X86_64/kernel.development; its
# kernel collection, with the kexts it needs, is scripts/x86-kc-build.sh's.
set -euo pipefail
POC=$(cd "$(dirname "$0")/.." && pwd)
W=${1:-$HOME/xnu-x86}
JOBS=${JOBS:-$(nproc)}
DVM_COMMIT=524d27bf57ae92375aa39e3a81e11727c08973ff          # Droid-VM/macOS-DroidVM; the lock below is its env.lock.json
XNU_TAG=xnu-12377.121.6
LLVM=/usr/lib/llvm-21/bin
[ -x "$LLVM/clang" ] && [ -x "$LLVM/lld" ] || { echo "x86-xnu-build: LLVM 21 and lld-21 are not installed" >&2; exit 1; }
mkdir -p "$W"; cd "$W"
LOCK() { python3 -I -c "import json,sys; d=json.load(open('$W/dvm/configs/env.lock.json')); [d:=d[k] for k in sys.argv[1:]]; print(d)" "$@"; }

# 1. DroidVM's cross-tools (cctools-port's ld64 and ar, MIG), without its Darling/AppleClang part
if [ ! -d dvm/.git ]; then
	git init -q dvm && git -C dvm remote add origin https://github.com/Droid-VM/macOS-DroidVM
	git -C dvm fetch -q --depth 1 origin "$DVM_COMMIT" && git -C dvm checkout -q --detach FETCH_HEAD
	python3 -I - "$W/dvm/scripts/setup-env.py" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
a = s.find("    apple = linux / 'appleclang'"); b = s.find("    # bin26: the kernel's adapters")
assert a > 0 and b > a
open(p, 'w').write(s[:a] + "    # (xnulinux) no Darling/AppleClang: the kernel builds with host LLVM\n" + s[b:])
PY
fi
[ -e dvm/toolchains/linux/toolchain/bin/mig ] || (cd dvm && python3 scripts/setup-env.py toolchain --jobs "$JOBS")
TB=$W/dvm/toolchains/linux/toolchain/bin
SDK=$W/dvm/toolchains/sdks/MacOSX26.1.sdk
[ -d "$SDK" ] || { echo "x86-xnu-build: no macOS SDK in the toolchain step's output" >&2; exit 1; }

# 2. XNU, pristine, with DroidVM's Linux-host makefile hunks (XNU's make calls /usr/bin/xcrun, sw_vers and sysctl
#    otherwise), then this repository's x86_64 patches
if [ ! -d xnu/.git ]; then
	git clone -q --depth 1 --branch "$XNU_TAG" https://github.com/apple-oss-distributions/xnu xnu
	python3 -I - "$W/dvm/patches/xnu-12377/0002-merge-our-port-diff-on-top-of-their-21-patches.patch" "$W/linux-host.patch" <<'PY'
import re, sys
parts = re.split(r'(?m)^(?=diff --git )', open(sys.argv[1]).read())
want = ('Makefile', 'SETUP/', 'iokit/Makefile', 'libkern/libkern/Makefile', 'makedefs/')
skip = ('makedefs/MakeInc.def',)	# arm64 board flags
keep = []
for p in parts[1:]:
	f = re.match(r'diff --git a/(\S+) ', p).group(1)
	if f.startswith(want) and f not in skip and 'arm64' not in f:
		keep.append(p)
open(sys.argv[2], 'w').write(''.join(keep))
PY
	git -C xnu apply "$W/linux-host.patch"
	for p in "$POC"/xnu-patches/x86_64/*.patch; do git -C xnu apply "$p"; done
	mkdir -p xnu/EXTERNAL_HEADERS/linux64 && cp "$POC/xnu-patches/include/linux64_abi.h" xnu/EXTERNAL_HEADERS/linux64/
fi

# 3. what the macOS SDK does not have for a kernel build: AvailabilityVersions' availability.pl, libplatform's and
#    libdispatch's headers, libfirehose_kernel.a
mkdir -p refer
for n in AvailabilityVersions libplatform libdispatch; do
	if [ ! -d refer/$n/.git ]; then
		git init -q refer/$n && git -C refer/$n remote add origin https://github.com/apple-oss-distributions/$n.git
		git -C refer/$n fetch -q --depth 1 origin "$(LOCK git refer-$n commit)" && git -C refer/$n checkout -q --detach FETCH_HEAD
	fi
done
if [ ! -e "$SDK/usr/local/libexec/availability.pl" ]; then
	mkdir -p build-avail
	PATH=$LLVM:$PATH make -C refer/AvailabilityVersions install -j"$JOBS" OBJROOT="$W/build-avail" SYMROOT="$W/build-avail" \
		DSTROOT="$W/fakeroot" CMAKE=/usr/bin/cmake NINJA=/usr/bin/ninja >/dev/null
	for f in usr/local/libexec/availability.pl usr/include/AvailabilityVersions.h; do
		mkdir -p "$(dirname "$SDK/$f")"; cp -p "fakeroot/$f" "$SDK/$f"
	done
	cp -a refer/libplatform/include/. "$SDK/usr/local/include/"
	cp -a refer/libplatform/private/. "$SDK/usr/local/include/"
	F=$SDK/System/Library/Frameworks/Kernel.framework/Versions/A
	mkdir -p "$F/PrivateHeaders/platform" "$SDK/usr/local/include/os" "$SDK/usr/local/include/kernel/os"
	cp -a refer/libplatform/private/platform/. "$F/PrivateHeaders/platform/"
	for h in refer/libdispatch/os/*.h; do
		unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI "$h" > "$SDK/usr/local/include/os/$(basename "$h")" || true
	done
	for h in firehose_buffer_private.h firehose_server_private.h; do
		unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI "refer/libdispatch/os/$h" > "$SDK/usr/local/include/kernel/os/$h" || true
	done
	mkdir -p build-firehose "$SDK/usr/local/lib/kernel"
	"$LLVM/clang" -target x86_64-apple-macos26.0 -isysroot "$SDK" -ffreestanding -nostdinc -fno-stack-protector -fblocks -O2 -std=gnu11 \
		-mno-red-zone -mno-sse -mno-mmx -DKERNEL=1 -DKERNEL_PRIVATE=1 -DDISPATCH_USE_DTRACE=0 -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 \
		-DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 -Wno-packed -Wno-deprecated-declarations -I refer/libdispatch -I "$F/PrivateHeaders" -I "$F/Headers" \
		-I "$SDK/usr/local/include/os" -I xnu/libkern -I xnu/libkern/firehose -I xnu/osfmk -I xnu/bsd -I xnu/EXTERNAL_HEADERS -I "$SDK/usr/include" \
		-I "$("$LLVM/clang" -print-resource-dir)/include" -c refer/libdispatch/src/firehose/firehose_buffer.c -o build-firehose/firehose_buffer.o
	rm -f "$SDK/usr/local/lib/kernel/libfirehose_kernel.a"
	"$TB/aarch64-apple-darwin-ar" rcs "$SDK/usr/local/lib/kernel/libfirehose_kernel.a" build-firehose/firehose_buffer.o
fi

# 4. the KDK's CoreEntitlements, TrustCache and CodeSignature headers (script and disk image pinned by SHA-256)
if [ ! -d kdk ]; then
	mkdir -p kdk-dl tmp
	curl -sSL -o kdk-dl/kdk-headers.py "$(LOCK downloads kdk-headers.py url)"
	[ "$(sha256sum kdk-dl/kdk-headers.py | cut -d' ' -f1)" = "$(LOCK downloads kdk-headers.py sha256)" ] || { echo "x86-xnu-build: kdk-headers.py differs from the lock" >&2; exit 1; }
	TMPDIR=$W/tmp python3 -I kdk-dl/kdk-headers.py --url "$(LOCK downloads kdk url)" --sha256 "$(LOCK downloads kdk sha256)" --cache kdk-dl/cache kdk
fi

# 5. tool adapters for the macOS SDK and x86_64, and XNU's tool-selection makefile
if [ ! -e bin-x86/linux-toolchain.json ]; then
	mkdir -p bin-x86
	for n in xcrun target-clang target-clang++ target-iig plutil ditto; do ln -sf "$W/dvm/compat/xnu-linux/linux/darwin-tool.py" bin-x86/$n; done
	python3 -I - "$W" <<'PY'
import hashlib, json, os, sys
w = sys.argv[1]; d = w + '/dvm'; tc = d + '/toolchains/linux'; tb = tc + '/toolchain/bin'; sdk = d + '/toolchains/sdks/MacOSX26.1.sdk'
c = json.load(open(tc + '/bin26/linux-toolchain.json'))
c['sdk'] = sdk; c['sdk_version'] = '26.1'
c['sdk_settings_sha256'] = hashlib.sha256(open(sdk + '/SDKSettings.json', 'rb').read()).hexdigest()
json.dump(c, open(w + '/bin-x86/linux-toolchain.json', 'w'), indent=2)
mem = os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES'); n = os.cpu_count(); b = w + '/bin-x86'
t = f'''# Linux host / macOS x86_64 target tool selection (after DroidVM's generated gunyah-linux.mk).
override XCRUN := {b}/xcrun
override SDKROOT_RESOLVED := {sdk}
override HOST_SDKROOT_RESOLVED := /
override SDKVERSION := 26.1
override PLATFORM := MacOSX
override HOST_PLATFORM := Linux
override HOST_OS_VERSION :=
override HOST_CC := /usr/lib/llvm-21/bin/clang
override HOST_FLEX := /usr/bin/flex
override HOST_BISON := /usr/bin/bison
override HOST_GM4 := /usr/bin/m4
override CC := {b}/target-clang
override CXX := {b}/target-clang++
override PLUTIL := {b}/plutil
override PAX := /usr/bin/pax
override LINUX_HOST_CFLAGS := -I{d}/compat/xnu-linux/linux -I{tc}/cctools-work/cctools/include -idirafter {tc}/cctools-work/cctools/include/foreign -include bsd/stdlib.h -include bsd/unistd.h -D__private_extern__=extern
override LINUX_HOST_LIBS := {tc}/cctools-work/cctools/libmacho/.libs/libmacho.a {tc}/cctools-work/cctools/libstuff/.libs/libstuff.a -lbsd -lmd -luuid
override MEMORY_SIZE := {mem}
override SYSCTL_HW_PHYSICALCPU := {n}
override SYSCTL_HW_LOGICALCPU := {n}
override DO_CTFMERGE := 0
override IIG := {b}/target-iig
override SCAN_BUILD :=
override CTFINSERT :=
override CTFCONVERT :=
override CTFMERGE :=
override CTFDUMP :=
override DOCC :=
override HOST_CODESIGN_ALLOCATE :=
override LD_KERNEL_LIBS :=
override MIG := {tb}/mig
override MIGCOM := {tb}/migcom
override STRIP := {tb}/aarch64-apple-darwin-strip
override LIPO := {tb}/aarch64-apple-darwin-lipo
override LIBTOOL := {tb}/aarch64-apple-darwin-libtool
override OTOOL := {tb}/aarch64-apple-darwin-otool
override NM := {tb}/aarch64-apple-darwin-nm
override UNIFDEF := /usr/bin/unifdef
override DSYMUTIL := /usr/lib/llvm-21/bin/dsymutil
override NMEDIT := {tb}/aarch64-apple-darwin-nmedit
override GIT := /usr/bin/git
override PYTHON := /usr/bin/python3
'''
open(w + '/gunyah-x86.mk', 'w').write(t)
PY
fi

# 6. the build. Apple's iig is not public: DroidVM ships the DriverKit headers' iig outputs, put where make keeps them.
export TMPDIR=$W/tmp XDG_CACHE_HOME=$W/cache PYTHONPATH=$W/dvm/toolchains/linux/python-deps
mkdir -p "$TMPDIR" "$XDG_CACHE_HOME" out/obj/DEVELOPMENT_X86_64
cp -r dvm/k27/iig/DEVELOPMENT_ARM64_BCM2837/. out/obj/DEVELOPMENT_X86_64/
find out/obj/DEVELOPMENT_X86_64/iokit -type f -exec touch {} +
export GUNYAH_LINUX=1 GUNYAH_LINUX_MAKEFILE=$W/gunyah-x86.mk GUNYAH_LINUX_CC=$W/bin-x86/target-clang GUNYAH_LINUX_CXX=$W/bin-x86/target-clang++ \
	GUNYAH_LINUX_C_SUPPORT=0 GUNYAH_APPLE_TARGET=x86_64-apple-macos26.0 GUNYAH_LINUX_BIN=$W/bin-x86
export PATH=$W/bin-x86:$LLVM:$PATH
MK=(SDKROOT="$SDK" ARCH_CONFIGS=X86_64 KERNEL_CONFIGS=DEVELOPMENT RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6
	KDKROOT="$W/kdk" RC_NONARCH_CFLAGS=-DLINUX64=1 CFLAGS_EXTRA="-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding"
	BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j"$JOBS" OBJROOT="$W/out/obj" SYMROOT="$W/out/sym" DSTROOT="$W/out/dst")
make -C xnu build "${MK[@]}"
# the kernel's headers (out/dst/.../Kernel.framework): what scripts/x86-kc-build.sh compiles kexts against
make -C xnu installhdrs "${MK[@]}"
ls -l "$W/out/obj/DEVELOPMENT_X86_64/kernel.development"
