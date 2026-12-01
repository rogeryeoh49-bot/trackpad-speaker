#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
build=${BUILD_DIR:-"$PWD/build"}
mkdir -p "$build"
build=$(cd "$build" && pwd)
driver="$build/Trackpad Speaker.driver"
mkdir -p "$driver/Contents/MacOS" "$driver/Contents/Resources"
cp src/Info.plist "$driver/Contents/Info.plist"
cp licenses/Apple-NullAudio.txt "$driver/Contents/Resources/LICENSE.txt"
flags=(-std=gnu17 -O2 -fblocks -Wall -Wextra -Wno-unused-parameter -Werror -mmacosx-version-min=13.0)
if [[ ${UNIVERSAL:-0} == 1 ]]; then flags+=(-arch arm64 -arch x86_64); fi
xcrun clang "${flags[@]}" -bundle src/Driver.c src/Transport.c \
    -framework CoreFoundation -framework CoreAudio -o "$driver/Contents/MacOS/TrackpadSpeaker"
xcrun clang "${flags[@]}" src/{Helper,Transport,Mapper,Motor}.c \
    -framework CoreAudio -framework AudioToolbox -framework CoreFoundation -framework Accelerate \
    -o "$build/trackpad-speaker"
codesign --force --sign - "$driver"
codesign --force --sign - "$build/trackpad-speaker"
codesign --verify --strict "$driver"
codesign --verify --strict "$build/trackpad-speaker"
plutil -lint "$driver/Contents/Info.plist"
if [[ ${TRACKPAD_TEST_BUILD:-0} == 1 ]]; then
    xcrun clang "${flags[@]}" -DTRACKPAD_TEST src/{Helper,Transport,Mapper,Motor}.c \
        -framework CoreAudio -framework AudioToolbox -framework CoreFoundation -framework Accelerate \
        -o "$build/trackpad-speaker-test"
fi
