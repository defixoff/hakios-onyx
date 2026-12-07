#!/bin/bash
# Pull WCN7750 Wi-Fi firmware (WPSS MDT + segments + BDF + regdb) from an Android onyx device over adb
# into fw-wifi/ so userland/build.sh packages them into root.apfs (/fw).
#
# Usage: tools/pull-onyx-wifi-fw.sh [adb-serial]
set -e
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
DEST="$ROOT/fw-wifi/wcn7750"
ADB="adb"
[ -n "$1" ] && ADB="adb -s $1"

mkdir -p "$DEST"
echo "pull-onyx-wifi-fw: checking adb device..."
$ADB get-state >/dev/null

# Locate firmware directory on device
FW_DIR=""
for d in /vendor/firmware_mnt/image/wcn7750 /vendor/firmware_mnt/image /odm/firmware/o10u /vendor/firmware; do
	if $ADB shell "[ -f $d/wpss.mdt ] && echo yes" 2>/dev/null | grep -q yes; then
		FW_DIR="$d"
		break
	fi
done

if [ -z "$FW_DIR" ]; then
	echo "pull-onyx-wifi-fw: wpss.mdt not found in standard paths; searching /vendor/firmware_mnt and /odm/firmware..." >&2
	$ADB shell "find /vendor/firmware_mnt /odm/firmware /vendor/firmware -iname '*wpss*' -o -iname '*bdwlan*' -o -iname '*regdb*' 2>/dev/null" >&2
	exit 1
fi

echo "pull-onyx-wifi-fw: found wpss.mdt in $FW_DIR"
for f in $($ADB shell "ls $FW_DIR/wpss.mdt $FW_DIR/wpss.b* 2>/dev/null" | tr -d '\r'); do
	$ADB pull "$f" "$DEST/"
done

# Pull board data and regdb (check same dir, parent dir, and /odm/firmware/o10u)
for d in "$FW_DIR" "$(dirname "$FW_DIR")" /odm/firmware/o10u /vendor/firmware_mnt/image/wcn7750; do
	for pat in "bdwlan*.elf" "bdwlan*.b*" "board*.bin" "regdb*.bin"; do
		for f in $($ADB shell "ls $d/$pat 2>/dev/null" | tr -d '\r'); do
			[ -n "$f" ] && $ADB pull "$f" "$DEST/" || true
		done
	done
done

echo "pull-onyx-wifi-fw: pulled into $DEST:"
ls -lh "$DEST"
