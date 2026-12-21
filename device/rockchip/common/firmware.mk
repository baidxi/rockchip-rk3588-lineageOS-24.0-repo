#
# Rockchip firmware build glue (kati rules).
#
# Registered by device/rockchip/common/BoardConfigRockchip.mk, which each
# platform's BoardConfig.mk includes after setting the PRODUCT_* knobs.
#
# After lunch, a plain `make` builds this platform's firmware alongside the
# system.  Every artifact is a REAL FILE target (kati rejects phony prereqs
# on droidcore), built into $(PRODUCT_OUT)/obj/ROCKCHIP/<comp> and copied
# into $(PRODUCT_OUT); the copies are hooked into the install set via
# ALL_DEFAULT_INSTALLED_MODULES, so they run as part of droidcore:
#
#   droidcore -> (modules_to_install) -> bl31.elf -> tee.bin -> u-boot images
#                                                    `- kernel, dtbs (parallel)
#
# Standalone goals (phony aliases over the file targets):
#   m rockchip-atf rockchip-optee rockchip-uboot rockchip-kernel
#   m rockchip-firmware rockchip-clean
#
# The component builds happen ONCE (stamps); they are incremental inside the
# component make itself, so `m rockchip-clean` + `make` rebuilds after source
# changes, or pass --force to re-run the component steps without throwing away
# their out-of-tree build directories:
#   m rockchip-kernel --force      (kernel kbuild stays incremental)
#   m rockchip-firmware --force    (every component step re-runs)
#   m bootimage --force            (re-runs the kernel step + repacks boot.img)
# No parse-time $(shell)/$(info): kati restricts parse-time shell tools and
# the product config scanners require clean stdout.
#

ifeq ($(ROCKCHIP_FIRMWARE_MK_INCLUDED),)
ROCKCHIP_FIRMWARE_MK_INCLUDED := true

ROCKCHIP_COMMON_PATH := device/rockchip/common
ROCKCHIP_BUILD_SCRIPTS := $(ROCKCHIP_COMMON_PATH)/build

# ---- required per-platform knobs ------------------------------------------
ifeq ($(strip $(PRODUCT_ATF_PLAT)),)
  $(error [rockchip] PRODUCT_ATF_PLAT is not set (e.g. rk3588). Set it in the platform BoardConfig.)
endif
ifeq ($(strip $(PRODUCT_UBOOT_CONFIG)),)
  $(error [rockchip] PRODUCT_UBOOT_CONFIG is not set (u-boot defconfig, e.g. evb-rk3588).)
endif
ifeq ($(strip $(PRODUCT_KERNEL_PATH)),)
  $(error [rockchip] PRODUCT_KERNEL_PATH is not set (kernel source dir, e.g. kernel/linux-6.18.67).)
endif
ifeq ($(strip $(PRODUCT_KERNEL_DTS)),)
  $(error [rockchip] PRODUCT_KERNEL_DTS is not set (dts names, e.g. rk3588-evb1-v10).)
endif

# ---- sanity check the source trees exist -----------------------------------
ROCKCHIP_ATF_DIR    := $(abspath $(PRODUCT_ATF_PATH))
ROCKCHIP_UBOOT_DIR  := $(abspath $(PRODUCT_UBOOT_PATH))
ROCKCHIP_KERNEL_DIR := $(abspath $(PRODUCT_KERNEL_PATH))
ROCKCHIP_PREBUILT_CLANG_DIR := $(abspath prebuilts/clang/host/linux-x86)
ifeq ($(strip $(PRODUCT_UBOOT_TPL)),)
  ROCKCHIP_TPL :=
else
  # PRODUCT_UBOOT_TPL accepts either form:
  #   a) a bare rkbin blob name, resolved under $(PRODUCT_RKBIN_PATH)/bin/<soc>/
  #      (e.g. "rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.17.bin")
  #   b) a path relative to the tree root or absolute
  ifeq ($(findstring /,$(PRODUCT_UBOOT_TPL)),)
    ROCKCHIP_TPL := $(firstword $(wildcard $(PRODUCT_RKBIN_PATH)/bin/*/$(PRODUCT_UBOOT_TPL)))
    ifdef ROCKCHIP_TPL
      ROCKCHIP_TPL := $(abspath $(ROCKCHIP_TPL))
    endif
  else
    ROCKCHIP_TPL := $(abspath $(PRODUCT_UBOOT_TPL))
  endif
  ifeq ($(wildcard $(ROCKCHIP_TPL)),)
    $(error [rockchip] PRODUCT_UBOOT_TPL '$(PRODUCT_UBOOT_TPL)' not found. Bare names are \
      searched under $(PRODUCT_RKBIN_PATH)/bin/<soc>/; DDR blobs available for this SoC: \
      $(notdir $(wildcard $(PRODUCT_RKBIN_PATH)/bin/*/$(PRODUCT_ATF_PLAT)_ddr_*.bin)))
  endif
endif
# ---- loader.bin (MiniLoaderAll for upgrade_tool ul / db) -----------------------
# Packed by gen-loader.sh from a rkbin MINIALL.ini template, with the board's
# DDR blob as the 471/FlashData entries so loader and idbloader share one
# DDR init blob.  Needs PRODUCT_UBOOT_TPL; skipped when the board has none.
ROCKCHIP_LOADER :=
ifneq ($(strip $(PRODUCT_LOADER_INI)),)
  ifneq ($(strip $(ROCKCHIP_TPL)),)
    ROCKCHIP_LOADER_INI := $(abspath $(PRODUCT_LOADER_INI))
    ifeq ($(wildcard $(ROCKCHIP_LOADER_INI)),)
      $(error [rockchip] PRODUCT_LOADER_INI '$(PRODUCT_LOADER_INI)' does not exist (e.g. rkbin/RKBOOT/<plat>MINIALL.ini).)
    endif
    ROCKCHIP_BOOT_MERGER := $(abspath $(PRODUCT_BOOT_MERGER))
    ifeq ($(wildcard $(ROCKCHIP_BOOT_MERGER)),)
      $(error [rockchip] boot_merger not found at $(ROCKCHIP_BOOT_MERGER).)
    endif
    ROCKCHIP_LOADER := $(PRODUCT_OUT)/loader.bin
  endif
endif
ifeq ($(wildcard $(ROCKCHIP_ATF_DIR)/Makefile),)
  $(error [rockchip] ATF source not found at $(ROCKCHIP_ATF_DIR).)
endif
ifeq ($(wildcard $(ROCKCHIP_UBOOT_DIR)/Makefile),)
  $(error [rockchip] U-Boot source not found at $(ROCKCHIP_UBOOT_DIR).)
endif
# The kernel source may not exist yet on the first build: prepare_kernel.sh
# extracts it from PRODUCT_KERNEL_ARCHIVE and applies the patch directories.
# Accept either the extracted tree or the tarball at parse time.
# wildcard: empty when the tarball does not exist (an already extracted tree
# without its archive keeps working, just without extraction/patching).
ROCKCHIP_KERNEL_ARCHIVE :=
ifneq ($(strip $(PRODUCT_KERNEL_ARCHIVE)),)
  ROCKCHIP_KERNEL_ARCHIVE := $(wildcard $(abspath $(PRODUCT_KERNEL_ARCHIVE)))
endif
ifeq ($(wildcard $(ROCKCHIP_KERNEL_DIR)/Makefile)$(ROCKCHIP_KERNEL_ARCHIVE),)
  $(error [rockchip] Kernel source not found at $(ROCKCHIP_KERNEL_DIR) and no archive at '$(PRODUCT_KERNEL_ARCHIVE)'.)
endif
ROCKCHIP_KERNEL_PATCH_DIRS := $(strip $(PRODUCT_KERNEL_PATCH_DIRS))
ROCKCHIP_KERNEL_PATCH_FILES := $(foreach d,$(ROCKCHIP_KERNEL_PATCH_DIRS),$(wildcard $(d)/*.patch))
ROCKCHIP_KERNEL_DTS_SRC_FILES := $(wildcard $(strip $(PRODUCT_KERNEL_DTS_SRC_DIR))/*.dts)

# ---- OP-TEE -----------------------------------------------------------------
# Enabled per platform by setting PRODUCT_OPTEE_FLAVOR (e.g. rk3588).  The
# staged tee.bin is passed to the U-Boot build (binman TEE=) so it lands in
# u-boot.itb next to BL31; the rockchip ATF picks the BL32 entry up from the
# bl31_params the SPL passes.
ROCKCHIP_TEE :=
ifneq ($(strip $(PRODUCT_OPTEE_FLAVOR)),)
  ROCKCHIP_OPTEE_DIR := $(abspath $(PRODUCT_OPTEE_PATH))
  ifeq ($(wildcard $(ROCKCHIP_OPTEE_DIR)/Makefile),)
    $(error [rockchip] PRODUCT_OPTEE_FLAVOR is set but optee_os source not found at $(ROCKCHIP_OPTEE_DIR).)
  endif
  ROCKCHIP_TEE := $(PRODUCT_OUT)/tee.bin
endif

# ---- paths -------------------------------------------------------------------
ROCKCHIP_OUT_ROOT     := $(PRODUCT_OUT)/obj/ROCKCHIP
ROCKCHIP_ATF_OUT      := $(ROCKCHIP_OUT_ROOT)/atf
ROCKCHIP_OPTEE_OUT    := $(ROCKCHIP_OUT_ROOT)/optee
ROCKCHIP_UBOOT_OUT    := $(ROCKCHIP_OUT_ROOT)/uboot
ROCKCHIP_KERNEL_OUT   := $(ROCKCHIP_OUT_ROOT)/kernel

# The build restricts $PATH tools (external `make` is rejected inside recipe
# execution), so the component builds must use the checked-in prebuilt make
# via absolute path (same scheme as vendor/lineage/config/BoardConfigKernel.mk).
ROCKCHIP_MAKE := $(abspath prebuilts/build-tools/linux-x86/bin/make)

# Staged artifacts (each is a declared file target below)
ROCKCHIP_STAGED_BL31   := $(PRODUCT_OUT)/bl31.elf
ROCKCHIP_STAGED_UBOOT  := $(PRODUCT_OUT)/idbloader.img \
                          $(PRODUCT_OUT)/u-boot.itb \
                          $(PRODUCT_OUT)/u-boot-rockchip.bin
ROCKCHIP_KERNEL_DTBS   := $(foreach d,$(PRODUCT_KERNEL_DTS),$(PRODUCT_OUT)/dtbs/$(d).dtb)

# `m <goal> --force` (see build/soong/bin/m) exports ROCKCHIP_FORCE_REBUILD=1 and
# bumps the timestamp of $(ROCKCHIP_OUT_ROOT)/.force.  Here the component stamps
# and the small derived files get that marker as an extra prerequisite, so ninja
# re-runs their recipes (kati rejects a real file depending on a phony target,
# hence a marker file instead of FORCE).  Nothing is deleted from the component
# out-of-tree build directories (O=), so the component makes - the kernel kbuild
# in particular - stay incremental.
ROCKCHIP_FORCE_PREREQ :=
ifneq ($(strip $(ROCKCHIP_FORCE_REBUILD)),)
ROCKCHIP_FORCE_PREREQ := $(ROCKCHIP_OUT_ROOT)/.force
$(ROCKCHIP_FORCE_PREREQ):
	@mkdir -p $(dir $@)
	@touch $@
endif

# ---- ATF ---------------------------------------------------------------------
$(ROCKCHIP_ATF_OUT)/.stamp: $(ROCKCHIP_BUILD_SCRIPTS)/build_atf.sh $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] building ATF PLAT=$(PRODUCT_ATF_PLAT) ($(PRODUCT_ATF_TARGETS))"
	$(hide)mkdir -p $(ROCKCHIP_ATF_OUT)
	$(hide)MAKE_BIN=$(ROCKCHIP_MAKE) $(ROCKCHIP_BUILD_SCRIPTS)/build_atf.sh \
	  --src $(ROCKCHIP_ATF_DIR) \
	  --out $(ROCKCHIP_ATF_OUT)/build \
	  --plat $(PRODUCT_ATF_PLAT) \
	  --build-type $(PRODUCT_ATF_BUILD_TYPE) \
	  --cross $(PRODUCT_ATF_CROSS_COMPILE) \
	  --install-dir $(ROCKCHIP_ATF_OUT) \
	  $(PRODUCT_ATF_TARGETS)
	$(hide)touch $@

$(ROCKCHIP_STAGED_BL31): $(ROCKCHIP_ATF_OUT)/.stamp
	$(hide)cp -f $(ROCKCHIP_ATF_OUT)/bl31.elf $@

# ---- OP-TEE -------------------------------------------------------------------
ifneq ($(strip $(ROCKCHIP_TEE)),)
$(ROCKCHIP_OPTEE_OUT)/.stamp: $(ROCKCHIP_BUILD_SCRIPTS)/build_optee.sh $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] building OP-TEE $(PRODUCT_OPTEE_PLATFORM)/$(PRODUCT_OPTEE_FLAVOR)"
	$(hide)mkdir -p $(ROCKCHIP_OPTEE_OUT)
	$(hide)MAKE_BIN=$(ROCKCHIP_MAKE) $(ROCKCHIP_BUILD_SCRIPTS)/build_optee.sh \
	  --src $(ROCKCHIP_OPTEE_DIR) \
	  --out $(ROCKCHIP_OPTEE_OUT)/build \
	  --platform $(PRODUCT_OPTEE_PLATFORM) \
	  --flavor $(PRODUCT_OPTEE_FLAVOR) \
	  --cross $(PRODUCT_OPTEE_CROSS_COMPILE) \
	  --install-dir $(ROCKCHIP_OPTEE_OUT) \
	  $(if $(strip $(PRODUCT_OPTEE_EXTRA_ARGS)),--extra "$(PRODUCT_OPTEE_EXTRA_ARGS)")
	$(hide)touch $@

$(ROCKCHIP_TEE): $(ROCKCHIP_OPTEE_OUT)/.stamp
	$(hide)cp -f $(ROCKCHIP_OPTEE_OUT)/tee.bin $@
endif

# ---- U-Boot ---------------------------------------------------------------------
$(ROCKCHIP_UBOOT_OUT)/.stamp: $(ROCKCHIP_BUILD_SCRIPTS)/build_uboot.sh \
                              $(PRODUCT_UBOOT_CONFIG_FRAGMENTS) \
                              $(ROCKCHIP_STAGED_BL31) $(ROCKCHIP_TEE) \
                              $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] building U-Boot $(PRODUCT_UBOOT_CONFIG)"
	$(hide)mkdir -p $(ROCKCHIP_UBOOT_OUT)
	$(hide)MAKE_BIN=$(ROCKCHIP_MAKE) $(ROCKCHIP_BUILD_SCRIPTS)/build_uboot.sh \
	  --src $(ROCKCHIP_UBOOT_DIR) \
	  --out $(ROCKCHIP_UBOOT_OUT)/build \
	  --defconfig $(PRODUCT_UBOOT_CONFIG) \
	  $(if $(strip $(PRODUCT_UBOOT_CONFIG_FRAGMENTS)),--fragments "$(PRODUCT_UBOOT_CONFIG_FRAGMENTS)") \
	  --cross $(PRODUCT_ATF_CROSS_COMPILE) \
	  --install-dir $(ROCKCHIP_UBOOT_OUT) \
	  $(if $(strip $(ROCKCHIP_TPL)),--tpl $(ROCKCHIP_TPL)) \
	  --bl31 $(ROCKCHIP_STAGED_BL31) \
	  $(if $(strip $(ROCKCHIP_TEE)),--tee $(ROCKCHIP_TEE)) \
	  $(if $(strip $(PRODUCT_UBOOT_EXTRA_ARGS)),--extra "$(PRODUCT_UBOOT_EXTRA_ARGS)")
	$(hide)touch $@

# Copy the boot images that exist for this board (idbloader/u-boot.itb are
# mandatory, the combined SPI/MMC images are board-dependent).
$(ROCKCHIP_STAGED_UBOOT): $(PRODUCT_OUT)/%: $(ROCKCHIP_UBOOT_OUT)/.stamp
	$(hide)if [ -f $(ROCKCHIP_UBOOT_OUT)/$* ]; then cp -f $(ROCKCHIP_UBOOT_OUT)/$* $@; fi
	$(hide)[ -f $@ ] || echo "[rockchip] note: $* not produced by this board's binman"

# ---- Kernel -----------------------------------------------------------------------
# The kernel source tree (kernel/linux-6.18.67) is a build artifact: on the
# first build prepare_kernel.sh extracts it from kernel/linux-6.18.67.tar.xz,
# applies the common + board patch directories (PRODUCT_KERNEL_PATCH_DIRS) and
# symlinks the board dts into it.  Re-extraction happens automatically when the
# patch set changes (see prepare_kernel.sh); local edits inside the extracted
# tree are not preserved, put kernel changes in a patch.
# The first PRODUCT_KERNEL_CONFIG entry is the base defconfig, the others are
# config fragments (defconfig names or files).  Force a rebuild of the kernel
# step (incremental kbuild in the same O= dir) with
#   m rockchip-kernel --force    (or `m bootimage --force` / `m rockchip-firmware --force`)
# To reset the source tree to tarball + patches: rm -rf $(PRODUCT_KERNEL_PATH).
ROCKCHIP_KERNEL_CONFIG_FILES := $(wildcard $(wordlist 2,$(words $(PRODUCT_KERNEL_CONFIG)),$(PRODUCT_KERNEL_CONFIG)))
# The symlinked dts does not exist before the first extraction, so wildcard it
# (an empty prerequisite just means the tree has not been extracted yet).
ROCKCHIP_KERNEL_DTS_FILE := $(wildcard $(ROCKCHIP_KERNEL_DIR)/arch/$(PRODUCT_KERNEL_ARCH)/boot/dts/$(PRODUCT_KERNEL_DTS_DIR)/$(firstword $(PRODUCT_KERNEL_DTS)).dts)

$(ROCKCHIP_KERNEL_OUT)/.stamp: $(ROCKCHIP_BUILD_SCRIPTS)/build_kernel.sh \
                              $(ROCKCHIP_BUILD_SCRIPTS)/prepare_kernel.sh \
                              $(ROCKCHIP_KERNEL_CONFIG_FILES) \
                              $(ROCKCHIP_KERNEL_PATCH_FILES) \
                              $(ROCKCHIP_KERNEL_DTS_SRC_FILES) \
                              $(ROCKCHIP_KERNEL_ARCHIVE) \
                              $(ROCKCHIP_KERNEL_DTS_FILE) \
                              $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] building kernel $(notdir $(ROCKCHIP_KERNEL_DIR)) ($(PRODUCT_KERNEL_CONFIG))"
	$(hide)mkdir -p $(ROCKCHIP_KERNEL_OUT)
	$(hide)MAKE_BIN=$(ROCKCHIP_MAKE) $(ROCKCHIP_BUILD_SCRIPTS)/build_kernel.sh \
	  --src $(ROCKCHIP_KERNEL_DIR) \
	  --out $(ROCKCHIP_KERNEL_OUT)/build \
	  --arch $(PRODUCT_KERNEL_ARCH) \
	  --dts-dir $(PRODUCT_KERNEL_DTS_DIR) \
	  --image $(PRODUCT_KERNEL_IMAGE) \
	  --defconfigs "$(PRODUCT_KERNEL_CONFIG)" \
	  --dts "$(PRODUCT_KERNEL_DTS)" \
	  --toolchain $(PRODUCT_KERNEL_TOOLCHAIN) \
	  --clang-dir $(ROCKCHIP_PREBUILT_CLANG_DIR) \
	  --install-dir $(ROCKCHIP_KERNEL_OUT) \
	  $(if $(strip $(ROCKCHIP_KERNEL_ARCHIVE)),--kernel-archive "$(ROCKCHIP_KERNEL_ARCHIVE)") \
	  $(if $(strip $(ROCKCHIP_KERNEL_PATCH_DIRS)),--patch-dirs "$(ROCKCHIP_KERNEL_PATCH_DIRS)") \
	  $(if $(strip $(PRODUCT_KERNEL_DTS_SRC_DIR)),--dts-src-dir "$(PRODUCT_KERNEL_DTS_SRC_DIR)") \
	  $(if $(strip $(PRODUCT_KERNEL_MODULES)),--modules "$(PRODUCT_KERNEL_MODULES)")
	$(hide)touch $@

$(PRODUCT_OUT)/kernel: $(ROCKCHIP_KERNEL_OUT)/.stamp
	$(hide)cp -f $(ROCKCHIP_KERNEL_OUT)/kernel $@

$(ROCKCHIP_KERNEL_DTBS): $(PRODUCT_OUT)/dtbs/%.dtb: $(ROCKCHIP_KERNEL_OUT)/.stamp
	$(hide)mkdir -p $(PRODUCT_OUT)/dtbs
	$(hide)cp -f $(ROCKCHIP_KERNEL_OUT)/dtbs/$*.dtb $@

# ---- Kernel modules on /vendor/lib/modules ---------------------------------------
# The modules PRODUCT_KERNEL_MODULES names (staged by the kernel rule above,
# build_kernel.sh --modules) are installed in the vendor image under
# /vendor/lib/modules by the platform's kernel module install
# (BOARD_VENDOR_KERNEL_MODULES): stripped, with modules.dep, modules.alias and
# modules.softdep from depmod, and modules.load in the order of
# PRODUCT_KERNEL_MODULES.  Nothing loads them by itself: the board's init rc
# insmods them at boot.  A module only loads into the kernel it was built with
# (CONFIG_MODVERSIONS): the boot image and the vendor image of one build belong
# together.
ifneq ($(strip $(PRODUCT_KERNEL_MODULES)),)
  ROCKCHIP_KERNEL_MODULE_FILES := $(addprefix $(ROCKCHIP_KERNEL_OUT)/modules/,$(addsuffix .ko,$(PRODUCT_KERNEL_MODULES)))
  BOARD_VENDOR_KERNEL_MODULES := $(ROCKCHIP_KERNEL_MODULE_FILES)
  # modules.load takes the file names (with .ko), as the platform's convention is.
  BOARD_VENDOR_KERNEL_MODULES_LOAD := $(notdir $(ROCKCHIP_KERNEL_MODULE_FILES))

  # The platform's install rules need a rule for each staged file, which the
  # kernel rule makes: one explicit rule per module of the list (kati has no
  # pattern rules).  Order-only: a staged module is not rebuilt, it is there
  # or the kernel rule has to run (m rockchip-kernel --force).
define rockchip-staged-kernel-module
$(ROCKCHIP_KERNEL_OUT)/modules/$(1).ko: | $(ROCKCHIP_KERNEL_OUT)/.stamp
	@test -f $$@ || { echo "[rockchip] $$@ was not staged by the kernel rule (PRODUCT_KERNEL_MODULES names a module the kernel config does not build as a module)" >&2; exit 1; }
endef
  $(foreach m,$(PRODUCT_KERNEL_MODULES),$(eval $(call rockchip-staged-kernel-module,$(m))))
endif

# ---- Primary DTB staged as dtb.img for AOSP BOARD_INCLUDE_DTB_IN_BOOTIMG -----
ROCKCHIP_PRIMARY_DTB := $(PRODUCT_OUT)/dtbs/$(firstword $(PRODUCT_KERNEL_DTS)).dtb
$(PRODUCT_OUT)/dtb.img: $(ROCKCHIP_PRIMARY_DTB)
	$(hide)cp -f $< $@

# ---- Standalone boot.img (header v2: kernel + primary dtb) -------------------
# Only defined when AOSP itself is NOT building boot.img (BOARD_BOOT_HEADER_VERSION
# unset), so `m bootimage` / `m` owns $(PRODUCT_OUT)/boot.img with ramdisk.
ifeq ($(strip $(BOARD_BOOT_HEADER_VERSION)),)
ROCKCHIP_BOOTIMG := $(PRODUCT_OUT)/boot.img
$(ROCKCHIP_BOOTIMG): $(ROCKCHIP_BUILD_SCRIPTS)/gen-bootimg.sh \
                     $(PRODUCT_OUT)/kernel $(ROCKCHIP_PRIMARY_DTB)
	@echo "[rockchip] packing boot.img (header v2)"
	$(hide)$(ROCKCHIP_BUILD_SCRIPTS)/gen-bootimg.sh \
	  --kernel $(PRODUCT_OUT)/kernel \
	  --dtb $(ROCKCHIP_PRIMARY_DTB) \
	  --cmdline "$(PRODUCT_BOOT_CMDLINE)" \
	  --mkbootimg $(PRODUCT_MKBOOTIMG) \
	  --out $@
else
ROCKCHIP_BOOTIMG :=
endif

# ---- resolved-knob env file (lets build-fw.sh rebuild outside soong) ----------
$(PRODUCT_OUT)/rockchip-env.sh: $(ROCKCHIP_BUILD_SCRIPTS)/gen-parameter.sh \
                                   $(ROCKCHIP_BUILD_SCRIPTS)/gen-loader.sh \
                                   $(ROCKCHIP_FORCE_PREREQ)
	$(hide)mkdir -p $(PRODUCT_OUT)
	$(hide){ \
	  echo 'export RKFWS_DEVICE="$(TARGET_DEVICE)"'; \
	  echo 'export RKFWS_PRODUCT_OUT="$(PRODUCT_OUT)"'; \
	  echo 'export RKFWS_TOP="$(abspath .)"'; \
	  echo 'export RKFWS_ATF_SRC="$(ROCKCHIP_ATF_DIR)"'; \
	  echo 'export RKFWS_ATF_PLAT="$(PRODUCT_ATF_PLAT)"'; \
	  echo 'export RKFWS_ATF_TYPE="$(PRODUCT_ATF_BUILD_TYPE)"'; \
	  echo 'export RKFWS_ATF_TARGETS="$(PRODUCT_ATF_TARGETS)"'; \
	  echo 'export RKFWS_ATF_CROSS="$(PRODUCT_ATF_CROSS_COMPILE)"'; \
	  echo 'export RKFWS_UBOOT_SRC="$(ROCKCHIP_UBOOT_DIR)"'; \
	  echo 'export RKFWS_UBOOT_CONFIG="$(PRODUCT_UBOOT_CONFIG)"'; \
	  echo 'export RKFWS_UBOOT_FRAGMENTS="$(PRODUCT_UBOOT_CONFIG_FRAGMENTS)"'; \
	  echo 'export RKFWS_UBOOT_TPL="$(ROCKCHIP_TPL)"'; \
	  echo 'export RKFWS_UBOOT_EXTRA="$(PRODUCT_UBOOT_EXTRA_ARGS)"'; \
	  echo 'export RKFWS_OPTEE_SRC="$(ROCKCHIP_OPTEE_DIR)"'; \
	  echo 'export RKFWS_OPTEE_PLATFORM="$(PRODUCT_OPTEE_PLATFORM)"'; \
	  echo 'export RKFWS_OPTEE_FLAVOR="$(PRODUCT_OPTEE_FLAVOR)"'; \
	  echo 'export RKFWS_OPTEE_CROSS="$(PRODUCT_OPTEE_CROSS_COMPILE)"'; \
	  echo 'export RKFWS_OPTEE_EXTRA="$(PRODUCT_OPTEE_EXTRA_ARGS)"'; \
	  echo 'export RKFWS_KERNEL_SRC="$(ROCKCHIP_KERNEL_DIR)"'; \
	  echo 'export RKFWS_KERNEL_CONFIG="$(PRODUCT_KERNEL_CONFIG)"'; \
	  echo 'export RKFWS_KERNEL_DTS="$(PRODUCT_KERNEL_DTS)"'; \
	  echo 'export RKFWS_KERNEL_DTS_DIR="$(PRODUCT_KERNEL_DTS_DIR)"'; \
	  echo 'export RKFWS_KERNEL_ARCH="$(PRODUCT_KERNEL_ARCH)"'; \
	  echo 'export RKFWS_KERNEL_IMAGE="$(PRODUCT_KERNEL_IMAGE)"'; \
	  echo 'export RKFWS_KERNEL_TOOLCHAIN="$(PRODUCT_KERNEL_TOOLCHAIN)"'; \
	  echo 'export RKFWS_KERNEL_ARCHIVE="$(ROCKCHIP_KERNEL_ARCHIVE)"'; \
	  echo 'export RKFWS_KERNEL_PATCH_DIRS="$(ROCKCHIP_KERNEL_PATCH_DIRS)"'; \
	  echo 'export RKFWS_KERNEL_DTS_SRC_DIR="$(PRODUCT_KERNEL_DTS_SRC_DIR)"'; \
	  echo 'export RKFWS_CLANG_DIR="$(ROCKCHIP_PREBUILT_CLANG_DIR)"'; \
	  echo 'export RKFWS_MACHINE="$(PRODUCT_PARAMETER_MACHINE)"'; \
	  echo 'export RKFWS_MTDPARTS="$(PRODUCT_PARAMETER_MTDPARTS)"'; \
	  echo 'export RKFWS_BOOT_CONF="$(PRODUCT_BOOT_CONF)"'; \
	  echo 'export RKFWS_LOADER_INI="$(ROCKCHIP_LOADER_INI)"'; \
	  echo 'export RKFWS_BOOT_MERGER="$(ROCKCHIP_BOOT_MERGER)"'; \
	  echo 'export RKFWS_BOOT_CMDLINE="$(PRODUCT_BOOT_CMDLINE)"'; \
	  echo 'export RKFWS_MKBOOTIMG="$(PRODUCT_MKBOOTIMG)"'; \
	} > $@

# ---- parameter.txt (upgrade_tool / rkdeveloptool partition table) --------------
$(PRODUCT_OUT)/parameter.txt: $(ROCKCHIP_BUILD_SCRIPTS)/gen-parameter.sh $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] generating parameter.txt"
	$(hide)$(ROCKCHIP_BUILD_SCRIPTS)/gen-parameter.sh \
	  --machine $(PRODUCT_PARAMETER_MACHINE) \
	  --mtdparts "$(PRODUCT_PARAMETER_MTDPARTS)" \
	  $(if $(strip $(PRODUCT_PARAMETER_CMDLINE_EXTRA)),--cmdline-extra "$(PRODUCT_PARAMETER_CMDLINE_EXTRA)") \
	  --out $@

ifneq ($(strip $(ROCKCHIP_LOADER)),)
$(ROCKCHIP_LOADER): $(ROCKCHIP_BUILD_SCRIPTS)/gen-loader.sh $(ROCKCHIP_LOADER_INI) \
                    $(ROCKCHIP_BOOT_MERGER) $(ROCKCHIP_TPL) $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] packing loader.bin (MiniLoaderAll for upgrade_tool ul / db)"
	$(hide)$(ROCKCHIP_BUILD_SCRIPTS)/gen-loader.sh \
	  --ini $(ROCKCHIP_LOADER_INI) \
	  --tpl $(ROCKCHIP_TPL) \
	  --boot-merger $(ROCKCHIP_BOOT_MERGER) \
	  --out $@
endif

# ---- Rockchip upgrade images (update.img / update_spi_*.img) -------------------
# RK_UPGRADE_IMAGE (set per board; default update.img) lists the upgrade images
# to produce.  The full package is always built because the SPI/NVMe/SATA
# variants are signed copies of it; only the listed files are copied to
# $(PRODUCT_OUT).  The pack tools come from PRODUCT_UPDATEIMG_TOOLS (the
# Rockchip RKTools rockdev directory); they are copied into the writable stage
# because the source tree is read-only inside the soong build.
ROCKCHIP_UPDATEIMG := $(PRODUCT_OUT)/update.img
ROCKCHIP_UPDATEIMG_STAGE := $(ROCKCHIP_OUT_ROOT)/updateimg
ROCKCHIP_UPDATEIMG_TOOLS := $(abspath $(PRODUCT_UPDATEIMG_TOOLS))
ROCKCHIP_UPDATEIMG_SPINOR_PARAMETER := $(if $(strip $(PRODUCT_UPDATEIMG_SPINOR_PARAMETER)),$(PRODUCT_UPDATEIMG_SPINOR_PARAMETER),$(ROCKCHIP_UPDATEIMG_TOOLS)/parameter-spinor.txt)
ROCKCHIP_UPDATEIMG_SPINOR_PACKAGE_FILE := $(if $(strip $(PRODUCT_UPDATEIMG_SPINOR_PACKAGE_FILE)),$(PRODUCT_UPDATEIMG_SPINOR_PACKAGE_FILE),$(ROCKCHIP_UPDATEIMG_TOOLS)/package-file-spinor)
ROCKCHIP_UPDATEIMG_TOOL_DEPS := $(ROCKCHIP_UPDATEIMG_TOOLS)/afptool \
  $(ROCKCHIP_UPDATEIMG_TOOLS)/rkImageMaker \
  $(ROCKCHIP_UPDATEIMG_TOOLS)/gen-package-file.sh
ifneq ($(strip $(PRODUCT_UPDATEIMG_PACKAGE_FILE)),)
ROCKCHIP_UPDATEIMG_TOOL_DEPS += $(PRODUCT_UPDATEIMG_PACKAGE_FILE)
endif
ifneq ($(filter update_spi_nvme.img update_spi_sata.img,$(RK_UPGRADE_IMAGE)),)
ROCKCHIP_UPDATEIMG_TOOL_DEPS += $(ROCKCHIP_UPDATEIMG_SPINOR_PARAMETER) \
  $(ROCKCHIP_UPDATEIMG_SPINOR_PACKAGE_FILE)
endif

ROCKCHIP_UPDATEIMG_IMAGE_DEPS := $(PRODUCT_OUT)/boot.img
ifeq ($(strip $(BOARD_USES_RECOVERY_AS_BOOT)),)
  ifeq ($(strip $(BOARD_MOVE_RECOVERY_RESOURCES_TO_VENDOR_BOOT)),)
    ifneq ($(strip $(TARGET_RECOVERY_FSTAB)),)
      ROCKCHIP_UPDATEIMG_IMAGE_DEPS += $(PRODUCT_OUT)/recovery.img
    endif
  endif
endif
ifneq ($(strip $(BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE)),)
  ROCKCHIP_UPDATEIMG_IMAGE_DEPS += $(PRODUCT_OUT)/cache.img
endif
ifneq ($(strip $(BOARD_SUPER_PARTITION_SIZE)),)
  ROCKCHIP_UPDATEIMG_IMAGE_DEPS += $(PRODUCT_OUT)/super.img
endif

$(ROCKCHIP_UPDATEIMG): $(ROCKCHIP_BUILD_SCRIPTS)/gen-updateimg.sh \
                        $(ROCKCHIP_UPDATEIMG_TOOL_DEPS) \
                        $(PRODUCT_OUT)/parameter.txt \
                        $(ROCKCHIP_LOADER) \
                        $(PRODUCT_UPDATEIMG_UBOOT) \
                        $(ROCKCHIP_UPDATEIMG_IMAGE_DEPS) \
                        $(ROCKCHIP_FORCE_PREREQ)
	@echo "[rockchip] packing upgrade image(s): $(strip $(RK_UPGRADE_IMAGE))"
	$(hide)$(ROCKCHIP_BUILD_SCRIPTS)/gen-updateimg.sh \
	  --out-dir $(PRODUCT_OUT) \
	  --stage-dir $(ROCKCHIP_UPDATEIMG_STAGE) \
	  --tools $(ROCKCHIP_UPDATEIMG_TOOLS) \
	  --platform $(TARGET_BOARD_PLATFORM) \
	  $(if $(strip $(PRODUCT_UPDATEIMG_CHIP)),--chip-id $(PRODUCT_UPDATEIMG_CHIP)) \
	  $(if $(strip $(PRODUCT_UPDATEIMG_PACKAGE_FILE)),--package-file $(PRODUCT_UPDATEIMG_PACKAGE_FILE)) \
	  $(if $(strip $(PRODUCT_UPDATEIMG_SPINOR_PARAMETER)),--spinor-parameter $(PRODUCT_UPDATEIMG_SPINOR_PARAMETER)) \
	  $(if $(strip $(PRODUCT_UPDATEIMG_SPINOR_PACKAGE_FILE)),--spinor-package-file $(PRODUCT_UPDATEIMG_SPINOR_PACKAGE_FILE)) \
	  --loader $(PRODUCT_UPDATEIMG_LOADER) \
	  --uboot $(PRODUCT_UPDATEIMG_UBOOT) \
	  --parameter $(PRODUCT_OUT)/parameter.txt \
	  --images "$(strip $(RK_UPGRADE_IMAGE))" \
	  --link-dir $(abspath rkdev/image)

.PHONY: updateimg
updateimg: rockchip-firmware $(ROCKCHIP_UPDATEIMG)
	@echo "[rockchip] upgrade images: $(strip $(RK_UPGRADE_IMAGE))"
	$(hide)ls -1 $(ROCKCHIP_UPDATEIMG) $(PRODUCT_OUT)/update_spi_nvme.img \
	  $(PRODUCT_OUT)/update_spi_sata.img 2>/dev/null || true

# ---- Hook into the normal platform build -------------------------------------------
# Real file targets in the install set become droidcore dependencies.
# NOTE: the rkdev/ link farm is NOT refreshed inside the build — the recipe
# sandbox mounts the source tree read-only and nsjail cannot overlay-mount a
# root-level allowlist path.  Refresh it after building:
#   device/rockchip/common/build/mk-rkdev.sh --top . --device <device> \
#       --product-out out/target/product/<device> \
#       --boot-conf <board>/boot/extlinux.conf
ALL_DEFAULT_INSTALLED_MODULES += \
  $(ROCKCHIP_STAGED_BL31) \
  $(ROCKCHIP_STAGED_UBOOT) \
  $(PRODUCT_OUT)/kernel \
  $(ROCKCHIP_KERNEL_DTBS) \
  $(PRODUCT_OUT)/dtb.img \
  $(ROCKCHIP_BOOTIMG) \
  $(ROCKCHIP_TEE) \
  $(PRODUCT_OUT)/rockchip-env.sh \
  $(PRODUCT_OUT)/parameter.txt \
  $(ROCKCHIP_LOADER)

# The normal update.img is part of the install set unless the board disables
# it; the SPI variants selected by RK_UPGRADE_IMAGE are side effects of the
# same recipe.
ifneq ($(filter true,$(PRODUCT_UPDATEIMG_IN_DROIDCORE)),)
ALL_DEFAULT_INSTALLED_MODULES += $(ROCKCHIP_UPDATEIMG)
endif

# ---- Phony aliases ------------------------------------------------------------------
.PHONY: rockchip-atf rockchip-optee rockchip-uboot rockchip-kernel rockchip-firmware rockchip-clean
rockchip-atf: $(ROCKCHIP_STAGED_BL31)
rockchip-optee: $(ROCKCHIP_TEE)
rockchip-uboot: $(ROCKCHIP_STAGED_UBOOT)
rockchip-kernel: $(PRODUCT_OUT)/kernel $(ROCKCHIP_KERNEL_DTBS) $(PRODUCT_OUT)/dtb.img $(ROCKCHIP_BOOTIMG)
rockchip-firmware: rockchip-atf rockchip-optee rockchip-uboot rockchip-kernel $(PRODUCT_OUT)/rockchip-env.sh \
                  $(PRODUCT_OUT)/parameter.txt $(ROCKCHIP_LOADER)
	@echo "[rockchip] firmware done, artifacts in $(PRODUCT_OUT):"
	$(hide)ls -1 $(PRODUCT_OUT)/bl31.elf $(PRODUCT_OUT)/tee.bin $(PRODUCT_OUT)/idbloader.img \
	  $(PRODUCT_OUT)/u-boot.itb $(PRODUCT_OUT)/u-boot-rockchip*.bin \
	  $(PRODUCT_OUT)/kernel $(PRODUCT_OUT)/dtbs $(PRODUCT_OUT)/boot.img \
	  $(PRODUCT_OUT)/parameter.txt $(PRODUCT_OUT)/loader.bin 2>/dev/null || true

.PHONY: rockchip-updateimg-clean
rockchip-updateimg-clean:
	rm -rf $(ROCKCHIP_UPDATEIMG) $(PRODUCT_OUT)/update_spi_nvme.img \
	  $(PRODUCT_OUT)/update_spi_sata.img $(ROCKCHIP_UPDATEIMG_STAGE)

rockchip-clean: rockchip-updateimg-clean

.PHONY: rockchip-clean
rockchip-clean:
	rm -rf $(ROCKCHIP_OUT_ROOT) $(ROCKCHIP_STAGED_BL31) $(ROCKCHIP_STAGED_UBOOT) \
	  $(PRODUCT_OUT)/kernel $(ROCKCHIP_KERNEL_DTBS) $(PRODUCT_OUT)/boot.img \
	  $(ROCKCHIP_TEE) $(PRODUCT_OUT)/parameter.txt $(ROCKCHIP_LOADER)

endif # ROCKCHIP_FIRMWARE_MK_INCLUDED
