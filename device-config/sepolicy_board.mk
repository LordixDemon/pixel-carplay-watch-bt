#
# BoardConfig SELinux fragment for Native Wireless CarPlay (iAP2) + Apple Watch HCI Mux
#
# Include from your device BoardConfig.mk:
#   - AOSP / LineageOS: device/google/bluejay/BoardConfig.mk,
#                         device/google/tegu/BoardConfig.mk,
#                         device/google/caimito/tokay/BoardConfig.mk
#   - GrapheneOS:       vendor/google_devices/{bluejay,tegu,tokay}/BoardConfig.mk
#
# Usage:
#   -include vendor/pixel_bt_ext/sepolicy_board.mk
#
# Set PIXEL_BT_EXT=false to opt out.
#

PIXEL_BT_EXT ?= true

ifeq ($(PIXEL_BT_EXT),true)
ifeq ($(filter vendor/pixel_bt_ext/sepolicy/private,$(SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS)),)
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += vendor/pixel_bt_ext/sepolicy/private
endif
endif
