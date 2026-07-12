#!/bin/sh
set -e
INC="-Ilib -Isrc"
CORE="src/audio.c src/aproc.c src/net.c src/update.c"
CFLAGS="-Os -Wall"
GC="-ffunction-sections -fdata-sections"

if [ "$1" = "clean" ]; then
	rm -rf milna milna.exe milna.new milna.old milna.new.zip milna.app \
		milna-macos-app.zip milna-macos.sig milna-macos-app.zip.sig \
		milna-windows.exe.sig /tmp/milna_ui.o /tmp/milna_ui_win.o \
		/tmp/milna_res.o /tmp/milna.rc /tmp/milna.ico /tmp/milna.iconset
	echo "cleaned"
	exit 0
fi

SIGNDIR="${SIGNDIR:-$HOME/.signify}"
SIGNKEYNAME="${SIGNKEYNAME:-rverma-2026}"
SIGNKEY="${SIGNKEY:-$SIGNDIR/$SIGNKEYNAME.sec}"
SIGNPUB="${SIGNPUB:-$SIGNDIR/$SIGNKEYNAME.pub}"
SIGNIFY=signify
command -v "$SIGNIFY" >/dev/null 2>&1 || SIGNIFY=signify-openbsd

if [ "$1" = "release" ]; then
	[ -f "$SIGNPUB" ] || { echo "no pubkey at $SIGNPUB"; exit 1; }
	[ -f "$SIGNKEY" ] || { echo "no seckey at $SIGNKEY"; exit 1; }
	echo ">> mac build + sign"
	"$0"
	echo ">> windows build + sign"
	"$0" win
	cat <<'NOTE'

>> upload to VPS /var/www/mi/ (rename binaries; .sig names already match):
     milna              -> milna-macos        (+ milna-macos.sig)
     milna.exe          -> milna-windows.exe  (+ milna-windows.exe.sig)
     milna-macos-app.zip                      (+ milna-macos-app.zip.sig)
   then bump version LAST:
     echo "X.Y" | ssh USER@mi.rsap.sh 'doas tee /var/www/mi/version'
NOTE
	exit 0
fi

PUBDEF=""
if [ -f "$SIGNPUB" ]; then
	bytes=$(sed -n 2p "$SIGNPUB" | base64 -d 2>/dev/null | \
	        dd bs=1 skip=10 count=32 2>/dev/null | od -An -tu1 | \
	        tr -s ' \n' ',' | sed 's/^,//;s/,$//')
	if [ -n "$bytes" ]; then
		PUBDEF="-DMILNA_PUBKEY=$bytes"
		echo "pubkey: baked in from $SIGNPUB"
	fi
fi
CFLAGS="$CFLAGS $PUBDEF"
CXXFLAGS="$CFLAGS -std=c++11 -fno-exceptions -fno-rtti -D_THREAD_SAFE -D_REENTRANT"

sign_artifact() {
	[ -f "$SIGNKEY" ] || return 0
	signame="${2:-$1}"
	command -v "$SIGNIFY" >/dev/null 2>&1 || {
		echo "  (signify not found — '$1' UNSIGNED; brew install signify-osx)"
		return 0; }
	"$SIGNIFY" -S -c '' -s "$SIGNKEY" -m "$1" -x "$signame.sig" 2>/dev/null && \
		echo "  signed $1 -> $signame.sig" || \
		echo "  (signing failed for $1)"
}

if [ "$1" = "win" ]; then
	WARCH=${WINARCH:-x86_64}
	case "$WARCH" in
		x86_64) TRIPLE=x86_64-w64-mingw32 ;;
		arm64)  TRIPLE=aarch64-w64-mingw32 ;;
		*) echo "WINARCH: x86_64 | arm64"; exit 1 ;;
	esac
	if [ -n "$WINCC" ]; then WCC=$WINCC
	elif command -v $TRIPLE-clang >/dev/null 2>&1; then WCC=$TRIPLE-clang
	elif command -v $TRIPLE-gcc-posix >/dev/null 2>&1; then WCC=$TRIPLE-gcc-posix
	elif command -v $TRIPLE-gcc >/dev/null 2>&1; then WCC=$TRIPLE-gcc
	else
		echo "no $TRIPLE toolchain found."
		echo "  macos:  brew install llvm-mingw"
		echo "  then:   ./win-deps.sh $WARCH   (one-time dep build)"
		exit 1
	fi
	PFX=${WINPFX:-./deps-win-$WARCH}
	[ -d "$PFX" ] || PFX=/tmp/w64
	[ -d "$PFX" ] || { echo "deps missing: run ./win-deps.sh $WARCH"; exit 1; }
	[ -f "$PFX/lib/libfltk.a" ] || { echo "fltk missing: run ./win-deps.sh $WARCH"; exit 1; }
	WCXX=${WINCXX:-$(echo "$WCC" | sed 's/clang$/clang++/; s/gcc-posix$/g++-posix/; s/gcc$/g++/')}
	command -v "$WCXX" >/dev/null 2>&1 || { echo "no c++ compiler for $TRIPLE ($WCXX)"; exit 1; }

	ICON_OBJ=""
	if [ -f assets/milna.png ]; then
		IM=""
		if command -v magick >/dev/null 2>&1; then IM="magick"
		elif command -v convert >/dev/null 2>&1; then IM="convert"; fi
		ICO=/tmp/milna.ico
		if [ -n "$IM" ]; then
			$IM assets/milna.png -define icon:auto-resize=16,32,48,64,128,256 \
			    "$ICO" 2>/dev/null || ICO=""
		else
			echo "icon: ImageMagick not found (brew install imagemagick) —"
			echo "      building without icon"
			ICO=""
		fi
		if [ -n "$ICO" ] && [ -f "$ICO" ]; then
			WINDRES=$TRIPLE-windres
			command -v "$WINDRES" >/dev/null 2>&1 || WINDRES=llvm-windres
			if command -v "$WINDRES" >/dev/null 2>&1; then
				printf 'IDI_ICON1 ICON "%s"\n' "$ICO" > /tmp/milna.rc
				if "$WINDRES" /tmp/milna.rc -O coff -o /tmp/milna_res.o 2>/dev/null; then
					ICON_OBJ=/tmp/milna_res.o
					echo "icon: built .ico from assets/milna.png + embedded via $WINDRES"
				else
					echo "icon: windres failed (building without icon)"
				fi
			else
				echo "icon: no windres found (building without icon)"
			fi
		fi
	else
		echo "icon: no assets/milna.png — exe has default icon"
	fi

	UIOBJ=/tmp/milna_ui_win.o
	$WCXX $CXXFLAGS $INC -I"$PFX/include" -D_WIN32_WINNT=0x0A00 \
		-c src/ui.cpp -o "$UIOBJ"
	$WCC $CFLAGS $INC -I"$PFX/include" -D_WIN32_WINNT=0x0A00 \
		src/vid_win.c src/cap_win.c src/cam_win.c $CORE "$UIOBJ" \
		$ICON_OBJ \
		-o milna.exe \
		"$PFX/lib/libfltk.a" \
		"$PFX/lib/libopus.a" "$PFX/lib/libspeexdsp.a" "$PFX/lib/libsodium.a" \
		-lws2_32 -lmfplat -lmfreadwrite -lmf -lmfuuid -lwmcodecdspuuid -lstrmiids -lole32 -loleaut32 \
		-lgdi32 -luser32 -lwinmm -lavrt \
		-lcomctl32 -lgdiplus -luuid -lwinspool -lstdc++ \
		-static -mwindows -Wl,--gc-sections
	$TRIPLE-strip milna.exe 2>/dev/null || true
	echo "built ./milna.exe ($(du -h milna.exe | cut -f1))"
	sign_artifact milna.exe milna-windows.exe
	exit 0
fi

CC=${CC:-cc}
OUT=milna
case "$(uname -s)" in
Darwin)
	OPUS=$(brew --prefix opus 2>/dev/null || echo /opt/homebrew/opt/opus)
	SPX=$(brew --prefix speexdsp 2>/dev/null || echo /opt/homebrew/opt/speexdsp)
	SODIUM=$(brew --prefix libsodium 2>/dev/null || echo /opt/homebrew/opt/libsodium)
	FLTK=$(brew --prefix fltk 2>/dev/null || echo /opt/homebrew/opt/fltk)
	[ -f "$FLTK/lib/libfltk.a" ] || { echo "fltk missing: brew install fltk"; exit 1; }
	CXX=${CXX:-c++}
	UIOBJ=/tmp/milna_ui.o
	$CXX $CXXFLAGS $INC -I"$FLTK/include" -c src/ui.cpp -o "$UIOBJ"
	$CC $CFLAGS $GC $INC -I"$OPUS/include" -I"$SPX/include" -I"$SODIUM/include" \
		src/vid_mac.m src/cap_mac.m src/cam_mac.m $CORE "$UIOBJ" -o $OUT \
		"$FLTK/lib/libfltk.a" \
		"$OPUS/lib/libopus.a" \
		"$SPX/lib/libspeexdsp.a" \
		"$SODIUM/lib/libsodium.a" \
		-lc++ \
		-framework Cocoa -framework CoreGraphics \
		-framework CoreAudio -framework AudioToolbox -framework AudioUnit \
		-framework VideoToolbox -framework CoreMedia -framework CoreVideo \
		-framework ScreenCaptureKit -framework AVFoundation \
		-weak_framework UniformTypeIdentifiers \
		-Wl,-dead_strip
	strip "$OUT" 2>/dev/null || true
	echo "built ./$OUT ($(du -h $OUT | cut -f1))"
	sign_artifact "$OUT" milna-macos

	APP=milna.app
	rm -rf "$APP"
	mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
	cp "$OUT" "$APP/Contents/MacOS/milna"

	ICON_PLIST=""
	if [ -f assets/milna.png ]; then
		ICONSET=/tmp/milna.iconset
		rm -rf "$ICONSET"; mkdir -p "$ICONSET"
		for s in 16 32 64 128 256 512; do
			sips -z $s $s assets/milna.png \
			     --out "$ICONSET/icon_${s}x${s}.png" >/dev/null 2>&1
			d=$((s*2))
			sips -z $d $d assets/milna.png \
			     --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null 2>&1
		done
		if iconutil -c icns "$ICONSET" \
		            -o "$APP/Contents/Resources/milna.icns" 2>/dev/null; then
			ICON_PLIST="	<key>CFBundleIconFile</key>        <string>milna</string>"
			echo "icon: built milna.icns from assets/milna.png"
		fi
		rm -rf "$ICONSET"
	else
		echo "icon: no assets/milna.png — bundle has no custom icon"
	fi

	cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN"
 "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key>            <string>milna</string>
	<key>CFBundleDisplayName</key>     <string>milna</string>
	<key>CFBundleIdentifier</key>      <string>sh.rsap.milna</string>
	<key>CFBundleVersion</key>         <string>1.0</string>
	<key>CFBundleShortVersionString</key> <string>1.0</string>
	<key>CFBundleExecutable</key>      <string>milna</string>
	<key>CFBundlePackageType</key>     <string>APPL</string>
$ICON_PLIST
	<key>LSMinimumSystemVersion</key>  <string>13.0</string>
	<key>NSHighResolutionCapable</key> <true/>
	<key>NSMicrophoneUsageDescription</key>
	<string>milna uses your microphone for voice calls.</string>
	<key>NSCameraUsageDescription</key>
	<string>milna uses your camera for video calls.</string>
</dict>
</plist>
PLIST
	codesign --force --deep --sign - "$APP" 2>/dev/null || true
	echo "bundled ./$APP"
	rm -f milna-macos-app.zip
	if command -v zip >/dev/null 2>&1; then
		zip -qry milna-macos-app.zip "$APP"
		echo "zipped ./milna-macos-app.zip (upload to /var/www/mi/)"
		sign_artifact milna-macos-app.zip
	else
		echo "note: 'zip' not found — install it to produce the update zip"
	fi
	exit 0
	;;
Linux)
	command -v fltk-config >/dev/null 2>&1 || { echo "fltk missing (need fltk-config)"; exit 1; }
	CXX=${CXX:-g++}
	UIOBJ=/tmp/milna_ui.o
	$CXX $CXXFLAGS $INC $(fltk-config --cxxflags) -c src/ui.cpp -o "$UIOBJ"
	$CC $CFLAGS $GC $INC $(pkg-config --cflags opus speexdsp vpx libsodium) \
		src/vid.c src/cap_stub.c src/cam_stub.c $CORE "$UIOBJ" -o $OUT \
		$(pkg-config --libs opus speexdsp vpx libsodium) \
		$(fltk-config --ldstaticflags) -lstdc++ \
		-lm -lpthread -ldl -Wl,--gc-sections
	;;
*)
	echo "unknown platform"; exit 1
	;;
esac
strip $OUT 2>/dev/null || true
echo "built ./$OUT ($(du -h $OUT | cut -f1))"
