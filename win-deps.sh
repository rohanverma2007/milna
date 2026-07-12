#!/bin/sh
set -e
ARCH=${1:-x86_64}
case "$ARCH" in
	x86_64) HOST=x86_64-w64-mingw32; PROC=x86_64 ;;
	arm64)  HOST=aarch64-w64-mingw32; PROC=aarch64 ;;
	*) echo "arch: x86_64 | arm64"; exit 1 ;;
esac
command -v $HOST-clang >/dev/null 2>&1 || command -v $HOST-gcc >/dev/null 2>&1 || {
	echo "no $HOST toolchain. on macos:  brew install llvm-mingw"
	exit 1
}
command -v cmake >/dev/null 2>&1 || {
	echo "cmake needed for fltk. on macos:  brew install cmake"
	exit 1
}
PFX="$(pwd)/deps-win-$ARCH"
BLD="$(pwd)/.win-deps-build"
mkdir -p "$BLD" && cd "$BLD"

fetch() {  # fetch <url> <dir>
	[ -d "$2" ] && return 0
	curl -sL "$1" | tar xz
}
fetch https://codeload.github.com/xiph/opus/tar.gz/refs/tags/v1.5.2 opus-1.5.2
fetch https://codeload.github.com/xiph/speexdsp/tar.gz/refs/tags/SpeexDSP-1.2.1 speexdsp-SpeexDSP-1.2.1
fetch https://codeload.github.com/jedisct1/libsodium/tar.gz/refs/tags/1.0.20-RELEASE libsodium-1.0.20-RELEASE

build() {  
	d="$1"; shift
	( cd "$d"
	  [ -x configure ] || autoreconf -fi >/dev/null 2>&1 || ./autogen.sh -s >/dev/null 2>&1
	  ./configure --host=$HOST --prefix="$PFX" \
	      --disable-shared --enable-static "$@" >/dev/null
	  make -j8 >/dev/null && make install >/dev/null )
	echo "$d -> ok"
}
build opus-1.5.2 --disable-doc --disable-extra-programs
build speexdsp-SpeexDSP-1.2.1 --disable-examples
build libsodium-1.0.20-RELEASE

if [ ! -f "$PFX/lib/libfltk.a" ]; then
	fetch https://github.com/fltk/fltk/releases/download/release-1.4.5/fltk-1.4.5-source.tar.gz fltk-1.4.5
	CCBIN=$(command -v $HOST-clang || command -v $HOST-gcc)
	CXXBIN=$(command -v $HOST-clang++ || command -v $HOST-g++)
	RCFLAG=""
	command -v $HOST-windres >/dev/null 2>&1 && RCFLAG="-DCMAKE_RC_COMPILER=$HOST-windres"
	cmake -S fltk-1.4.5 -B fltk-build \
		-DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=$PROC \
		-DCMAKE_C_COMPILER="$CCBIN" -DCMAKE_CXX_COMPILER="$CXXBIN" $RCFLAG \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
		-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
		-DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_INSTALL_PREFIX="$PFX" \
		-DFLTK_BUILD_TEST=OFF -DFLTK_BUILD_EXAMPLES=OFF -DFLTK_BUILD_FLUID=OFF \
		-DFLTK_BUILD_GL=OFF -DFLTK_BUILD_FORMS=OFF \
		-DFLTK_USE_SYSTEM_ZLIB=OFF -DFLTK_USE_SYSTEM_LIBPNG=OFF \
		-DFLTK_USE_SYSTEM_LIBJPEG=OFF >/dev/null
	cmake --build fltk-build -j8 >/dev/null
	cmake --install fltk-build >/dev/null
	echo "fltk-1.4.5 -> ok"
fi

echo "deps in $PFX"
echo "build:  WINARCH=$ARCH ./build.sh win"
