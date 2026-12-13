#!/bin/sh
# Linux build script for kyl4win (mirrors build.cmd).
#   ./build.sh            configure + build into build-linux
#   ./build.sh --tests    also build and run the test binaries
#   KYL4_SKIP_DEPS=1      skip the third-party fetch (submodules already present)
set -e
cd "$(dirname "$0")"

BUILD=build-linux
JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

# --- third-party dependencies -------------------------------------------------
if [ -z "$KYL4_SKIP_DEPS" ]; then
	if [ -f .gitmodules ] && command -v git >/dev/null 2>&1; then
		git submodule update --init --force
	else
		mkdir -p third_party
		fetch() { # name tag owner commit
			if [ ! -d "third_party/$1" ]; then
				git clone --depth 1 --branch "$2" "https://github.com/$3/$1.git" "third_party/$1"
				( cd "third_party/$1" && git fetch --depth 1 origin "$4" && git checkout -q FETCH_HEAD )
			fi
		}
		fetch lz4 v1.11.1 lz4 aa4647f
		fetch zstd v1.5.7 facebook f8745da
		fetch miniz 3.1.2 richgel999 77d0dce
		fetch Packwright v1.5.3 itsmemac 216d0b1
		fetch ZArchive v1.5.3 Exzap 965b66c
	fi
fi

# Local zarchive deltas (kVersionKYL4, overflow fix, lz4 reader path, name fixes).
# The patch is CRLF; the submodule tree is LF, so strip CR before applying.
if [ -f third_party/zarchive/CMakeLists.txt ]; then
	( cd third_party/zarchive \
	  && sed -i 's/\r$//' include/zarchive/zarchivecommon.h include/zarchive/zarchivereader.h src/zarchivereader.cpp \
	  && { sed 's/\r$//' ../../patches/zarchive.patch > /tmp/zap.patch \
	       && { patch -p1 -R -s --dry-run < /tmp/zap.patch \
	            && patch -p1 -R -s < /tmp/zap.patch \
	            || patch -p1 -s < /tmp/zap.patch ; } ; } )
fi

# miniz.h includes miniz_export.h, which upstream miniz lacks; seed the stub.
if [ ! -f third_party/miniz/miniz_export.h ]; then
	cp patches/miniz_export.h third_party/miniz/miniz_export.h
fi

# --- configure + build --------------------------------------------------------
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" --parallel "$JOBS"

if [ "$1" = "--tests" ]; then
	for t in pfs_test pkg_crypto_test tui_live_test kraken_test pkg_inner_test exfat_test ufs2_test ffpfsc_test; do
		if [ -f "$BUILD/$t" ]; then
			echo "== $t"
			"$BUILD/$t" || true
		fi
	done
fi

echo "built: $BUILD/kyl4conv"