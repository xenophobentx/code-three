#!/bin/sh
# make-dist.sh - builds the player zip: build/code-three-<release>-<date>-<commit>.zip (run by `make dist`).
#
# Contents (in a folder of the same name): dinput8.dll, hp.conf.example (the release defaults, a comment for each key),
# README.md, LICENSE, THIRD_PARTY_NOTICES.md, install.bat + install.ps1 + uninstall.bat (Windows), install.sh +
# uninstall.sh (Linux / Steam Deck). Nothing from the game.
set -eu
cd "$(dirname "$0")/../.."

rm -f build/dinput8.dll   # rebuilt, so the commit in the DLL is the one in the zip name
make build/dinput8.dll

RELEASE=$(sed -n 's/^RELEASE = //p' Makefile)   # the Makefile's release number, in the zip name
VER="$(date +%Y%m%d)-$(git rev-parse --short HEAD)"
git diff --quiet HEAD -- src third_party Makefile hp.conf.example README.md LICENSE THIRD_PARTY_NOTICES.md tools/dist 2>/dev/null || VER="$VER-dirty"
NAME="code-three-$RELEASE-$VER"
STAGE="build/dist/$NAME"
rm -rf "$STAGE" "build/$NAME.zip"
mkdir -p "$STAGE"

cp build/dinput8.dll hp.conf.example README.md LICENSE THIRD_PARTY_NOTICES.md "$STAGE/"
cp tools/dist/install.ps1 tools/dist/install.bat tools/dist/uninstall.bat tools/dist/install.sh tools/dist/uninstall.sh "$STAGE/"
chmod 644 "$STAGE"/*
chmod 755 "$STAGE/install.sh" "$STAGE/uninstall.sh"

(cd build/dist && zip -q -r -X "../$NAME.zip" "$NAME")
echo "build/$NAME.zip"
unzip -l "build/$NAME.zip"
