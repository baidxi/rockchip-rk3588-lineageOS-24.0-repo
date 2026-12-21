#
# rk3588 family products (mainline boot chain: ATF + mainline U-Boot +
# mainline Linux from the top of this tree).
#
PRODUCT_MAKEFILES := \
    $(LOCAL_DIR)/lineage_rk3588.mk \
    $(LOCAL_DIR)/rk3588s_fily_8pro/lineage_rk3588s_fily_8pro.mk

COMMON_LUNCH_CHOICES := \
    lineage_rk3588-user \
    lineage_rk3588-userdebug \
    lineage_rk3588-eng \
    lineage_rk3588s_fily_8pro-user \
    lineage_rk3588s_fily_8pro-userdebug \
    lineage_rk3588s_fily_8pro-eng
