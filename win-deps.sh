#!/bin/sh
set -e
ARCH=${1:-x86_64}
case "$ARCH" in
	x86_64) HOST=x86_64-w64-mingw32 ;;
	arm64)  HOST=aarch64-w64-mingw32 ;;
	*) echo "arch: x86_64 | arm64"; exit 1 ;;
esac
command -v $HOST-clang >/dev/null 2>&1 || command -v $HOST-gcc >/dev/null 2>&1 || {
	echo "no $HOST toolchain. on macos:  brew install llvm-mingw"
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

echo "deps in $PFX"
echo "build:  WINARCH=$ARCH ./build.sh win"
