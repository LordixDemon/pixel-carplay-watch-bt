#
# Native Wireless CarPlay (iAP2) + Apple Watch HCI Mux Coexistence
# Supported targets: Pixel 6a (bluejay), Pixel 9 (tokay) and Pixel 9a (tegu)
#
# Include from your device product makefile:
#   - AOSP / LineageOS: device/google/bluejay/aosp_bluejay.mk,
#                         device/google/tegu/aosp_tegu.mk,
#                         device/google/caimito/aosp_tokay.mk
#   - GrapheneOS:       vendor/google_devices/{bluejay,tegu,tokay}/{bluejay,tegu,tokay}.mk
#
#   $(call inherit-product-if-exists, vendor/pixel_bt_ext/pixel_bt_ext.mk)
#
# Include the companion SELinux board fragment from your device BoardConfig.mk:
#   - AOSP / LineageOS: device/google/bluejay/BoardConfig.mk,
#                         device/google/tegu/BoardConfig.mk,
#                         device/google/caimito/tokay/BoardConfig.mk
#   - GrapheneOS:       vendor/google_devices/{bluejay,tegu,tokay}/BoardConfig.mk
#
#   -include vendor/pixel_bt_ext/sepolicy_board.mk
#
# Opt-in build flag (default true for bluejay, tegu & tokay; strictly NO-OP on other targets;
# pass PIXEL_BT_EXT=false to build a stock Bluetooth image without these hooks):
#   PIXEL_BT_EXT := true|false
#
# Preserves 100% of standard Android Bluetooth profiles (LE Audio, BAP, CSIP, HFP SWB,
# PBAP, MAP, OPP, PAN, SAP, HFP AG, A2DP Source, AVRCP Target, GATT, HID, ASHA):
#   - Class of Device:
#       * bluejay (Pixel 6a): 0x7A020C (122,2,12)
#       * tegu    (Pixel 9a): 0x7A420C (122,66,12, preserving LE Audio bit)
#       * tokay   (Pixel 9):  0x7A420C (122,66,12, preserving LE Audio bit)
#   - System properties:
#       * ro.bluetooth.carplay_ext=true (iAP2 SCN 19, PBAP SCN 18, SDP priority, CatPlay MAC)
#       * ro.bluetooth.hci_mux=true     (in-ROM HCI connection-handle multiplexer)
#

PIXEL_BT_EXT ?= true

ifeq ($(PIXEL_BT_EXT),true)
ifneq ($(filter bluejay %_bluejay,$(TARGET_PRODUCT) $(PRODUCT_DEVICE) $(TARGET_DEVICE)),)

PRODUCT_PACKAGES += \
    init.bluejay.bt_cfg.rc

PRODUCT_SYSTEM_EXT_PROPERTIES += \
    ro.bluetooth.carplay_ext=true \
    ro.bluetooth.hci_mux=true

else ifneq ($(filter tegu %_tegu,$(TARGET_PRODUCT) $(PRODUCT_DEVICE) $(TARGET_DEVICE)),)

PRODUCT_PACKAGES += \
    init.tegu.bt_cfg.rc

PRODUCT_SYSTEM_EXT_PROPERTIES += \
    ro.bluetooth.carplay_ext=true \
    ro.bluetooth.hci_mux=true

else ifneq ($(filter tokay %_tokay,$(TARGET_PRODUCT) $(PRODUCT_DEVICE) $(TARGET_DEVICE)),)

PRODUCT_PACKAGES += \
    init.tokay.bt_cfg.rc

PRODUCT_SYSTEM_EXT_PROPERTIES += \
    ro.bluetooth.carplay_ext=true \
    ro.bluetooth.hci_mux=true

endif
endif
