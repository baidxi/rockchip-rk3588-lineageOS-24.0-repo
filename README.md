# Rockchip RK3588S LineageOS 24.0 补丁仓库

本仓库用于把一份正常的 LineageOS 24.0 源码树变成可构建的
Rockchip RK3588S "Fily 8Pro" 平板环境（同时适用于本树的 Rockchip 主线启动链）。

仓库内容：

- `device/rockchip/`、`hardware/rockchip/`：按目录结构直接复制
- `device/common/kernel/patches/`：平台无关内核补丁；
- `RKTools/linux/Linux_Pack_Firmware/rockdev/`：`make updateimg` 使用的
  Rockchip 打包工具；
- `patches/`：对上游 LineageOS 项目的本地修改（扁平编号文件）；
- `patch.sh`、一键 `update.sh`。是维护工具，放在
  LineageOS 工程目录，不随本补丁仓库发布。

基线：LineageOS 24.0 manifest 提交
`8f999e214b9134cad51f34ff78ac62cb9c1db8a1`。

## 一键更新

在本仓库目录执行：

```bash
./update.sh ../lineageOS --sync --build
```

- `../lineageOS` 是 LineageOS 源码树（默认目标）。
- `--sync` 会先在目标树执行 `repo sync -j8`；已同步的树可省略。
- `--build` 会在应用补丁后执行 `source build/envsetup.sh`、`lunch` 和 `make`；
  不加该参数时只复制文件、下载依赖并应用补丁。
- `--lunch TARGET` 和 `--jobs N` 可指定 lunch 目标和并行任务数；
  默认是 `lineage_rk3588s_fily_8pro-cp2a-userdebug` 和 `-j8`。
- `--patch-args A` 可把额外参数传给 `patch.sh`，例如 `--patch-args --check`。

`update.sh` 只复制文件、克隆/下载依赖并在本地应用补丁，不会提交或推送任何内容。

## 手动使用

```bash
cd rockchip-rk35xx-lineageOS-24.0-repo
cp * ../lineageOS/ -rf
cd ../lineageOS
./patch.sh
source build/envsetup.sh
lunch    # 选择 lineage_rk3588s_fily_8pro-cp2a-userdebug
make
```

`patch.sh` 选项：

- `--deps-only`：只克隆/下载构建依赖；
- `--patches-only`：只应用 `patches/`；
- `--check`：只检查补丁能否应用，不修改任何文件；
- `--reverse`：反向应用补丁；
- `--force`：依赖目录的提交不匹配时重新克隆。

## 构建依赖

`patch.sh` 在依赖缺失时获取：

| 组件 | 来源 | 固定版本 |
|---|---|---|
| U-Boot | `https://github.com/baidxi/u-boot.git` | `10fa803f541bf709f3085caa61ea76eb1c1e5df2`（分支 `rockchip`） |
| ATF | `https://github.com/baidxi/arm-trusted-firmware.git` | `a69dfdc7067a77f65fe66a4911355dcec12185f3`（分支 `lineage-v2.16.0`） |
| OP-TEE | `https://github.com/baidxi/optee_os.git` | `a1d9beb179bdb329e4109010a2454ba72bce5590`（分支 `master`） |
| rkbin | `https://github.com/rockchip-linux/rkbin.git` | `--depth 1`（无固定提交） |
| Linux | `https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.67.tar.xz` | sha256 `5101aecb9198c8153f6915b5f5186333b8e5f01b7f19ae465f39c14dc3a0a54c` |

可用环境变量覆盖：`UBOOT_URL`、`UBOOT_COMMIT`、`ATF_URL`、`ATF_COMMIT`、
`OPTEE_URL`、`OPTEE_COMMIT`、`RKBIN_URL`、`RKBIN_COMMIT`、`KERNEL_URL`、
`KERNEL_SHA256`。

Rockchip 打包工具（`afptool`、`rkImageMaker`、`gen-package-file.sh`、
`package-file-spinor`、`parameter-spinor.txt`）已包含在
`RKTools/linux/Linux_Pack_Firmware/rockdev/`。

## 内核补丁

内核补丁是按目录结构直接复制的文件，不由 `patch.sh` 应用：

- `device/common/kernel/patches/`
- `device/rockchip/common/kernel/patches/`
- `device/rockchip/rk3588/rk3588s_fily_8pro/kernel/patches/`

`make` 时由 `device/rockchip/common/build/prepare_kernel.sh` 解压
`kernel/linux-6.18.67.tar.xz`，并按 `PRODUCT_KERNEL_PATCH_DIRS` 的顺序应用。

## 上游项目补丁

LineageOS 项目的补丁直接放在 `patches/` 根目录，命名规则为
`NNNN-<项目路径>.patch`；项目路径中的 `/` 写作 `__`，例如：

- `0001-build__soong.patch`
- `0005-external__mesa3d.patch`
- `0007-external__v4l2_codec2.patch`
- `0008-frameworks__av.patch`
- `0013-vendor__lineage.patch`

`NNNN` 是应用顺序。`patch.sh` 会在对应项目内用 `git apply` 应用补丁；
已应用的补丁会跳过，无法应用的补丁会汇总报错。

## 升级镜像

板型 `BoardConfig.mk` 通过下面的列表选择要生成的 Rockchip 升级包：

```make
RK_UPGRADE_IMAGE := update.img update_spi_nvme.img update_spi_sata.img
```

`make updateimg`（或 `m updateimg`）使用 Rockchip 工具在
`out/target/product/<device>/` 下生成这些镜像。由于
`PRODUCT_UPDATEIMG_IN_DROIDCORE` 默认为 `true`，普通 `make` 也会在最后生成它们。
源码树可写时，打包脚本会把生成的镜像软链接到 `rkdev/image/`；
在 soong 沙箱内该步骤会跳过，之后运行 `mk-rkdev.sh` 即可刷新链接。

更多平台说明见 `device/rockchip/README.md`。

## 注意事项

- `cp *` 不会复制隐藏文件；本仓库不依赖任何隐藏文件。
- 脚本不会提交或推送任何内容；`update.sh --sync` 只更新本地检出。
- 如果 `repo sync` 把某个项目更新到更新的版本，补丁可能无法应用；
  请同步到上面的基线 manifest 提交。
