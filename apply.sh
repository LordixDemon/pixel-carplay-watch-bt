#!/usr/bin/env bash
#
# Safe patch & device-config installer for pixel-carplay-watch-bt (GrapheneOS 17 QPR2 / AOSP).
#
# Usage:
#   ./apply.sh [--check] <AOSP_ROOT>
#
# Options:
#   --check, --dry-run   Verify patches with `git apply --check` without modifying anything.
#   -h, --help           Show this help message.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BT_PATCH="$SCRIPT_DIR/patches/0001-packages-modules-Bluetooth-carplay-watch-hci-mux.patch"
FB_PATCH="$SCRIPT_DIR/patches/0002-frameworks-base-catplay-bluetooth-address.patch"
ADEV_PATCH="$SCRIPT_DIR/patches/0003-adevtool-tokay-carplay-hooks.patch"
DEV_CFG_SRC="$SCRIPT_DIR/device-config"

CHECK_ONLY=0
AOSP_ROOT=""

usage() {
  sed -n "2,10p" "$0" | sed "s/^# \{0,1\}//"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --check|--dry-run)
      CHECK_ONLY=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -*)
      echo "ERROR: Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      if [[ -n "$AOSP_ROOT" ]]; then
        echo "ERROR: Unexpected extra argument: $1" >&2
        usage >&2
        exit 2
      fi
      AOSP_ROOT="$1"
      shift
      ;;
  esac
done

if [[ -z "$AOSP_ROOT" ]]; then
  echo "ERROR: Missing <AOSP_ROOT> argument." >&2
  usage >&2
  exit 2
fi

if [[ ! -d "$AOSP_ROOT" ]]; then
  echo "ERROR: AOSP root directory does not exist: $AOSP_ROOT" >&2
  exit 1
fi

AOSP_ROOT="$(cd "$AOSP_ROOT" && pwd)"
BT_DIR="$AOSP_ROOT/packages/modules/Bluetooth"
FB_DIR="$AOSP_ROOT/frameworks/base"
ADEV_DIR="$AOSP_ROOT/vendor/adevtool"
VENDOR_DST="$AOSP_ROOT/vendor/pixel_bt_ext"

for req in "$BT_DIR" "$FB_DIR"; do
  if [[ ! -d "$req" ]]; then
    echo "ERROR: Expected AOSP repository not found: $req" >&2
    exit 1
  fi
  if ! git -C "$req" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "ERROR: Not a git repository: $req" >&2
    exit 1
  fi
done

HAVE_ADEV=0
if [[ -d "$ADEV_DIR" ]] && git -C "$ADEV_DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  HAVE_ADEV=1
fi

for p in "$BT_PATCH" "$FB_PATCH" "$ADEV_PATCH"; do
  if [[ ! -f "$p" ]]; then
    echo "ERROR: Patch file not found: $p" >&2
    exit 1
  fi
done

if [[ ! -d "$DEV_CFG_SRC" ]]; then
  echo "ERROR: Device configuration directory not found: $DEV_CFG_SRC" >&2
  exit 1
fi

echo "[1/4] Checking patch against packages/modules/Bluetooth ..."
git -C "$BT_DIR" apply --check "$BT_PATCH"
echo "      OK: 0001-packages-modules-Bluetooth-carplay-watch-hci-mux.patch"

echo "[2/4] Checking patch against frameworks/base ..."
git -C "$FB_DIR" apply --check "$FB_PATCH"
echo "      OK: 0002-frameworks-base-catplay-bluetooth-address.patch"

if [[ "$HAVE_ADEV" -eq 1 ]]; then
  echo "[3/4] Checking patch against vendor/adevtool ..."
  git -C "$ADEV_DIR" apply --check "$ADEV_PATCH"
  echo "      OK: 0003-adevtool-tokay-carplay-hooks.patch"
else
  echo "[3/4] vendor/adevtool not found; skipping GrapheneOS adevtool integration patch."
fi

if [[ "$CHECK_ONLY" -eq 1 ]]; then
  echo "[4/4] Dry-run complete. No files were modified."
  exit 0
fi

echo "[4/4] Applying patches and installing vendor/pixel_bt_ext ..."
git -C "$BT_DIR" apply "$BT_PATCH"
git -C "$FB_DIR" apply "$FB_PATCH"
if [[ "$HAVE_ADEV" -eq 1 ]]; then
  git -C "$ADEV_DIR" apply "$ADEV_PATCH"
fi

rm -rf "$VENDOR_DST" && mkdir -p "$VENDOR_DST"
cp -R "$DEV_CFG_SRC/." "$VENDOR_DST/"

cat << INST_EOF

Done! Patches applied and device config installed to:
  $VENDOR_DST

Next steps:
  1. Wire the product and SELinux fragments into your Pixel device tree:
       - GrapheneOS: with patch 0003 applied, regenerate tokay with:
           source build/envsetup.sh && adevtool generate-all -d tokay
       - AOSP / LineageOS: add the include lines manually:
           \$(call inherit-product-if-exists, vendor/pixel_bt_ext/pixel_bt_ext.mk)
         in device/google/bluejay/aosp_bluejay.mk, device/google/tegu/aosp_tegu.mk,
         or device/google/caimito/aosp_tokay.mk, and:
           -include vendor/pixel_bt_ext/sepolicy_board.mk
         in the matching BoardConfig.mk (device/google/caimito/tokay/BoardConfig.mk
         for Pixel 9 tokay).

  2. Optionally run the host unit tests:

       m bluetooth_test_gd_unit bt_host_test_bta_scn
       out/host/linux-x86/nativetest64/bluetooth_test_gd_unit/bluetooth_test_gd_unit64 \\
         --gtest_filter="*HciBackendMux*"
       out/host/linux-x86/nativetest64/bt_host_test_bta_scn/bt_host_test_bta_scn64 \\
         --gtest_filter="BtaRfcommScnTest*"

  3. Build and flash as usual.
INST_EOF
