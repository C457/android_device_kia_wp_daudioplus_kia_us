$(call inherit-product, device/telechips/wp_daudioplus_kia_us/full_wp_daudioplus_kia_us.mk)

# Inherit some common CM stuff.
$(call inherit-product, vendor/lineage/config/common_full_tablet_wifionly.mk)

PRODUCT_BUILD_PROP_OVERRIDES += \
    PRODUCT_NAME=wp_daudioplus_kia_us \
    TARGET_DEVICE=wp_daudioplus_kia_us \
    BUILD_FINGERPRINT="Android/aosp_arm/generic:8.1.0/OPM7.181205.001/1:userdebug/test-keys"

PRODUCT_NAME := lineage_wp_daudioplus_kia_us
PRODUCT_DEVICE := wp_daudioplus_kia_us

